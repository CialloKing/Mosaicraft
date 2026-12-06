#!/usr/bin/env python3
"""Compare smart-normalize devices, pipelines, and experimental inference routes."""

import argparse
from array import array
from contextlib import ExitStack
import csv
import hashlib
import json
from itertools import zip_longest
import math
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
from tempfile import TemporaryDirectory
import time

from benchmark import peak_rss
from benchmark_library_build import library_image_rows, logical_rows
from study_paths import readonly_database

IMAGE_EXTENSIONS = {".jpg", ".jpeg", ".png", ".webp", ".bmp", ".tif", ".tiff"}
SESSION_TUNERS = {"legacy", "progressive", "online"}
SESSION_VARIANTS = ("auto", "same-1", *sorted(SESSION_TUNERS), *(str(n) for n in range(2, 9)))
OPENCV_CPU_FALLBACK = (b"running the whole graph on CPU", b"fallback to the CPU implementation",
                       b"switching to CPU")


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def write_report(path, report):
    # Preserve the last complete checkpoint if a long benchmark is interrupted.
    temporary = path.with_suffix(".tmp")
    with temporary.open("w", encoding="utf-8") as stream:
        json.dump(report, stream, indent=2)
        stream.flush()
        os.fsync(stream.fileno())
    temporary.replace(path)


def nvidia_query(gpu, query):
    return ["nvidia-smi", "-i", gpu, f"--query-gpu={query}", "--format=csv,noheader,nounits"]


def stop(process, kill=False):
    if process.poll() is None:
        (process.kill if kill else process.terminate)()
    process.wait()


def keeps_source_names(executable, work):
    # Probe each executable outside the timed runs so older comparison builds still work.
    with TemporaryDirectory(dir=work) as temporary:
        source = Path(temporary) / "input"
        output = source.with_name("output")
        source.mkdir()
        # BMP header and one padded black RGB pixel.
        (source / "probe.bmp").write_bytes(bytes.fromhex(
            "424d 3a000000 00000000 36000000 28000000 01000000 01000000 0100 1800"
            " 00000000 04000000 00000000 00000000 00000000 00000000 00000000"))
        env = os.environ.copy()
        env.pop("MOSAICRAFT_SMART_CROP_EXPERIMENT", None)
        subprocess.run([str(executable), "library", "normalize", str(source), "-o", str(output),
                        "--size", "1x1", "--threads", "1", "--json"],
                       check=True, capture_output=True, env=env)
        names = {path.name for path in output.iterdir()}
        if names not in ({"probe.bmp"}, {"0.bmp"}):
            raise ValueError(f"unexpected normalization probe output from {executable}: {names}")
        return "probe.bmp" in names


def template_library_equivalent(reference, candidate):
    # The template CUDA kernel sums LAB floats with unordered atomic adds.
    # Keep filenames, order, deduplication, edge, tiny and LBP comparisons exact.
    tolerance = 0.001
    peak = 0.0
    with readonly_database(reference / "mosaicraft.db") as old, readonly_database(candidate / "mosaicraft.db") as new:
        for a, b in zip_longest(library_image_rows(old, reference), library_image_rows(new, candidate)):
            if a is None or b is None or a[:3] != b[:3] or a[6:9] != b[6:9] or a[10:] != b[10:]:
                return False, None
            if len(a[9]) != len(b[9]) or len(a[9]) % 4:
                return False, None
            x, y = array("f"), array("f")
            x.frombytes(a[9])
            y.frombytes(b[9])
            for first, second in zip((*a[3:6], *x), (*b[3:6], *y), strict=True):
                if not math.isfinite(first) or not math.isfinite(second):
                    return False, None
                peak = max(peak, abs(first - second))
    return peak <= tolerance, peak


def run(args, name, parts, *, reuse_weights=None, executable=None, dual_max_pixels=None,
        cuda_lanes=None, cuda_input=None, precision=None, precision_trace=False, session_variant=None):
    executable = executable or args.exe
    keep_names = args.keep_names[executable]
    samples_path = args.work / f"{name}-vram.csv"
    build = session_variant is not None and args.session_operation == "build"
    hetero = args.study in {"heterogeneous", "dual", "dual-dispatch"}
    trace = precision_trace or hetero or args.study in {"cutlass", "same-cuda", "cuda-input", "cuda-sessions"}
    has_cuda = any(device in {"cuda", "dual"} for device, *_ in parts)
    wddm_path = args.work / f"{name}-wddm.csv"
    baseline = None
    processes = []
    with ExitStack() as stack:
        samples = stack.enter_context(samples_path.open("w", encoding="utf-8"))
        if has_cuda:
            query = nvidia_query(args.gpu, "memory.used")
            baseline = int(subprocess.check_output(query, text=True).strip())
            monitor = subprocess.Popen(query + ["-lms", "250"], stdout=samples, stderr=subprocess.DEVNULL)
            stack.callback(stop, monitor)
        if hetero:
            counters = [r"\GPU Adapter Memory(*)\Dedicated Usage", r"\GPU Adapter Memory(*)\Shared Usage"]
            monitor = subprocess.Popen(["typeperf", *counters, "-si", "1", "-o", str(wddm_path)],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            stack.callback(stop, monitor)
        start = time.perf_counter()
        for device, pipeline, source, indices in parts:
            prefix = args.work / (name if len(parts) == 1 else f"{name}-{device}")
            stdout = stack.enter_context(prefix.with_suffix(".json").open("wb"))
            stderr = stack.enter_context(prefix.with_suffix(".log").open("wb"))
            env = {**os.environ, "CUDA_VISIBLE_DEVICES": args.gpu_uuid, "OPENCV_LOG_LEVEL": "WARNING",
                   "MOSAICRAFT_SMART_CROP_PIPELINE": str(int(pipeline))}
            env.pop("MOSAICRAFT_SMART_CROP_EXPERIMENT", None)
            env.pop("MOSAICRAFT_SMART_CROP_DUAL_MAX_PIXELS", None)
            env.pop("MOSAICRAFT_BENCH_CROP_PRECISION_TRACE", None)
            if precision:
                env["MOSAICRAFT_SMART_CROP_CUDA_PRECISION"] = precision
                env.pop("MOSAICRAFT_SMART_CROP_TRACE_ROI", None)
                env["MOSAICRAFT_SMART_CROP_CUDA_LANES"] = "1"
                if precision_trace:
                    env["MOSAICRAFT_BENCH_CROP_PRECISION_TRACE"] = "1"
            if session_variant is not None:
                for key in ("MOSAICRAFT_BENCH_CROP_TUNER", "MOSAICRAFT_BENCH_CROP_PIPELINE_SINGLE",
                            "MOSAICRAFT_SMART_CROP_CUDA_TIMING"):
                    env.pop(key, None)
                if session_variant in SESSION_TUNERS:
                    env["MOSAICRAFT_BENCH_CROP_TUNER"] = session_variant
                if session_variant in {"1", "same-1"}:
                    env["MOSAICRAFT_BENCH_CROP_PIPELINE_SINGLE"] = "1" if session_variant == "same-1" else "0"
                profile = args.work / f"{name}-profile"
                profile.mkdir()
                env["LOCALAPPDATA"] = str(profile)
            if dual_max_pixels is not None and device == "dual":
                env["MOSAICRAFT_SMART_CROP_DUAL_MAX_PIXELS"] = str(dual_max_pixels)
            policy = "auto" if cuda_lanes is not None else device
            if cuda_lanes is not None:
                env["MOSAICRAFT_SMART_CROP_CUDA_LANES"] = str(cuda_lanes)
                env["MOSAICRAFT_SMART_CROP_CUDA_INPUT"] = cuda_input or "legacy"
            if device in {"vulkan", "dual"}:
                env["MOSAICRAFT_SMART_CROP_EXPERIMENT"] = device
                env["MOSAICRAFT_SMART_CROP_VULKAN_DEVICE"] = str(args.vulkan_device)
                policy = "auto"
            if reuse_weights is not None:
                env["OPENCV_DNN_CUDA_REUSE_CONV2_WEIGHTS"] = str(int(reuse_weights))
            if device == "cpu" and args.study == "hybrid":
                env["OPENCV_FOR_THREADS_NUM"] = "2"
            if trace:
                env["MOSAICRAFT_SMART_CROP_TRACE_ROI"] = "1"
                # OpenCV graph fallback can happen below the app's CUDA session metrics.
                env["OPENCV_LOG_LEVEL"] = "INFO"
                if session_variant is not None:
                    env["MOSAICRAFT_BENCH_CROP_ROI_FILE"] = str(prefix.with_suffix(".roi"))
            threads = "1" if args.study == "devices" else "4" if hetero or cuda_lanes is not None else "3"
            if args.study == "cuda-sessions":
                threads = str(args.session_threads)
            command = [str(executable), "library", "build" if build else "normalize", str(source), "--recursive",
                       "-o", str(prefix), "--size", args.size, "--threads",
                       threads,
                       "--crop", args.mode, "--crop-device", policy, "--json"]
            if args.study == "cuda-sessions":
                command += ["--crop-cuda-sessions", str(cuda_lanes)]
                if cuda_lanes == "auto":
                    command.append("--crop-cuda-retune")
            if build:
                command += ["--backend", args.session_build_backend, "--jpg-quality", "100", "--png-compression", "9"]
            process = subprocess.Popen(command, cwd=args.work, stdout=stdout, stderr=stderr, env=env)
            stack.callback(stop, process, True)
            processes.append((process, device, pipeline, source, indices, prefix))
        peaks = [0] * len(processes)
        timed_out = False
        while True:
            running = False
            for i, (process, *_) in enumerate(processes):
                peaks[i] = max(peaks[i], peak_rss(process) or 0)
                running |= process.poll() is None
            elapsed = time.perf_counter() - start
            if not running:
                break
            if elapsed >= args.timeout:
                timed_out = True
                break
            time.sleep(0.025)

    memory = [int(s) for s in samples_path.read_text(encoding="utf-8").splitlines() if s.strip().isdigit()]
    children, outputs = [], {}
    for (process, device, pipeline, source, indices, prefix), peak in zip(processes, peaks):
        opencv_cpu_fallback = False
        payload = {}
        try:
            stdout = prefix.with_suffix(".json")
            raw = stdout.read_bytes()
            if trace:
                log = prefix.with_suffix(".log").read_bytes()
                opencv_cpu_fallback = device in {"cuda", "dual"} and any(
                    marker in raw or marker in log for marker in OPENCV_CPU_FALLBACK)
                lines = raw.splitlines()
                if lines and lines[-1].startswith(b"{"):
                    # OpenCV INFO goes to stdout before the CLI's single JSON response.
                    raw = lines[-1]
                    prefix.with_suffix(".opencv.log").write_bytes(b"\n".join(lines[:-1]) + b"\n")
                    stdout.write_bytes(raw + b"\n")
            payload = json.loads(raw)
            runtime = payload.get("runtime", {})
        except (ValueError, OSError):
            runtime = {}
        actual = runtime.get("device")
        device_matches = actual == device or (build and isinstance(actual, str) and actual.startswith(device + ":"))
        metrics = runtime.get("metrics", {})
        saved = {p.relative_to(prefix).as_posix(): p for p in prefix.rglob("*")
                 if p.is_file() and not p.name.endswith(".mask-f32")}
        if indices is None:
            indices = range(len(args.sources))
            run_inputs = args.sources
        else:
            run_inputs = sorted(source.iterdir())
        expected = len(indices)
        logical = None
        if build and (prefix / "mosaicraft.db").is_file() and payload.get("ok"):
            logical, _, _ = logical_rows(prefix)
            with readonly_database(prefix / "mosaicraft.db") as db:
                paths = [row[0] for row in db.execute("SELECT file_path FROM images ORDER BY id")]
            outputs = {path: sha256(prefix / path) for path in paths}
            # Deduplication may intentionally reduce saved rows.
            feature_backend = runtime.get("featureBackend", "")
            complete = (bool(paths) and payload.get("warningCount") == 0
                        and metrics.get("smartCropLibraryProcessedImages") == expected
                        and metrics.get("smartCropLibrarySavedImages") == expected
                        and ("cuda" in feature_backend if args.session_build_backend == "cuda" else feature_backend == "cpu"))
        else:
            before = len(outputs)
            # Key the report by input index so checksums compare across both naming schemes.
            for local, (original, input_path) in enumerate(zip(indices, run_inputs, strict=True)):
                output_name = input_path.relative_to(source).as_posix() if keep_names else f"{local}{input_path.suffix}"
                if (path := saved.get(output_name)) is not None:
                    outputs[f"{original}{input_path.suffix}"] = sha256(path)
            complete = len(saved) == len(outputs) - before == expected
        children.append({"device": device, "actualDevice": actual, "exit": "timeout" if timed_out else process.returncode,
                         "saved": len(outputs) if build else len(saved), "metrics": metrics,
                         "failed": max(0, expected - len(saved)) if not build else int(not complete),
                         "logicalSha256": logical, "featureBackend": runtime.get("featureBackend"),
                         "peakWorkingSetBytes": peak or None,
                         "passed": not timed_out and not opencv_cpu_fallback and process.returncode == 0 and device_matches
                         and complete and payload.get("ok") and all(metrics.get(k, 0) > 0 for k in
                                                           ("smartCropSaliencyMs", "smartCropFaceMs"))
                         and (build or args.study in {"devices", "cuda-precision"}
                              or metrics.get("smartCropPipeline") == int(pipeline))})
        if trace:
            children[-1]["opencvCpuFallback"] = opencv_cpu_fallback
    result = {"name": name, "wallSeconds": elapsed,
              "imagesPerSecond": (len(args.sources) if build else len(outputs)) / elapsed,
            "gpuBaselineMiB": baseline, "gpuSampledPeakMiB": max(memory, default=None),
            "peakWorkingSetBytes": sum(peaks) if all(peaks) else None, "children": children,
            "passed": all(child["passed"] for child in children) and (not has_cuda or bool(memory))
            and (build or len(outputs) == len(args.sources))}
    if args.study == "devices":
        # Keep the original CPU/CUDA report's per-run fields for existing consumers.
        result.update(children[0], passed=result["passed"])
    if trace:
        trace_path = args.work / f"{name}.roi"
        # Older comparison binaries still publish crop traces on stderr.
        trace_bytes = (trace_path if session_variant is not None and trace_path.is_file()
                       else args.work / f"{name}.log").read_bytes()
        result["cropRois"] = [box.decode("ascii") for box in re.findall(rb"smart-crop-roi(?: -?\d+){6}", trace_bytes)]
        if build:
            # The build consumer verifies association through ordered database rows and encoded hashes.
            result["cropRois"].sort()
        result["passed"] &= bool(result["cropRois"]) and all(
            child["metrics"].get(k) == 0 for child in children
            for k in ("smartCropCudaFallbacks", "smartCropCudaRecoveries"))
        result["passed"] &= all(child["device"] == "cpu" or child["metrics"].get("smartCropCpuImages") == 0 for child in children)
    if cuda_lanes is not None:
        metrics = children[0]["metrics"]
        actual_lanes = metrics.get("smartCropCudaLanes", 1 if session_variant and session_variant != "same-1" else 0)
        if session_variant is None:
            result["passed"] &= actual_lanes == cuda_lanes
        else:
            limit = metrics.get("smartCropCudaMaxSessions", 1)
            result["requestedSessions"] = cuda_lanes
            result["actualPeakSessions"] = actual_lanes
            result["sameCudaPipeline"] = "smartCropCudaMemoryAdmissions" in metrics
            result["feasible"] = (1 <= actual_lanes <= 8 if cuda_lanes == "auto"
                                  else limit == actual_lanes == cuda_lanes)
            if session_variant in {"1", "same-1"}:
                result["passed"] &= result["sameCudaPipeline"] == (session_variant == "same-1")
            if session_variant == "online":
                result["passed"] &= metrics.get("smartCropCudaOnlineTuning") == 1
        result["passed"] &= metrics.get("smartCropCudaImages") == len(result["cropRois"])
        if cuda_input is not None:
            result["passed"] &= (metrics.get("smartCropOptimizedCudaInputs", 0) > 0) == (cuda_input != "legacy")
    if precision_trace:
        model = "warmup"
        kernels, observations = {}, {}
        for line in (args.work / f"{name}.log").read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("smart-crop-model "):
                _, model = line.split()
            elif line.startswith("smart-crop-kernel "):
                _, actual, kind = line.split()
                counts = kernels.setdefault(model, {})
                key = f"{actual}/{kind}"
                counts[key] = counts.get(key, 0) + 1
            elif line.startswith("smart-crop-sample "):
                observation = json.loads(line.removeprefix("smart-crop-sample "))
                observations[observation["output"]] = observation
        result.update(kernels=kernels, observations=observations)
    if hetero:
        result["wddmSampledPeakBytes"] = wddm_peaks(wddm_path)
        metrics = children[0]["metrics"]
        expected = {"cpu": ("Cpu",), "cuda": ("Cuda",), "vulkan": ("Vulkan",), "dual": ("Cuda", "Vulkan")}
        counts = [metrics.get(f"smartCrop{key}Images", 0) for key in expected[children[0]["device"]]]
        result["passed"] &= all(counts) and sum(counts) == len(result["cropRois"])
    return result, outputs


def wddm_peaks(path):
    if not path.is_file():
        return {}
    with path.open(encoding="utf-8-sig", errors="replace", newline="") as file:
        rows = csv.reader(file)
        header = next(rows, [])
        peaks = {}
        for row in rows:
            for name, value in zip(header[1:], row[1:]):
                try:
                    peaks[name] = max(peaks.get(name, 0), int(float(value)))
                except ValueError:
                    pass
        return peaks


def staged_input(args, name, indices, *, renumber=False):
    folder = args.work / "inputs" / name
    folder.mkdir(parents=True)
    for slot, index in enumerate(indices):
        source = args.sources[index]
        number = slot if renumber else index
        target = folder / f"{number:08d}{source.suffix}"
        try:
            os.link(source, target)
        except OSError:
            shutil.copyfile(source, target)
    return folder


def compare_precision(args, labels, input_files):
    # Select sizes in alternating rank order to exercise shape rebuilds in one inference session.
    from PIL import Image, ImageChops

    def dimensions(index):
        with Image.open(args.sources[index]) as image:
            return image.size

    target_w, target_h = (int(side) for side in args.size.split("x"))
    shapes = [(w * h, index) for index in range(len(args.sources)) for w, h in [dimensions(index)]
              if w * target_h != h * target_w]
    if not shapes:
        raise ValueError("the precision study needs at least one input that requires cropping")
    shapes.sort()
    count = min(len(shapes), 8)
    indices = [shapes[slot // 2 if slot % 2 else -1 - slot // 2][1] for slot in range(count)]
    folder = staged_input(args, "precision", indices, renumber=True)
    annotation = None
    if args.precision_fixtures:
        manifest_path = Path(__file__).resolve().parents[1] / "cmake" / "smart-crop-models.json"
        lock = json.loads(manifest_path.read_bytes())
        annotation = next(entry for entry in lock["fixtures"] if entry["mode"] == args.mode)
        source = args.precision_fixtures / annotation["file"]
        if not source.is_file() or sha256(source) != annotation["sha256"]:
            raise ValueError(f"missing or changed annotated fixture: {source}")
        shutil.copyfile(source, folder / "annotated.png")
    sources = input_files(folder)
    annotated_output = None
    if annotation:
        annotated = folder / "annotated.png"
        annotated_output = annotated.name if args.keep_names[args.exe] else f"{sources.index(annotated)}.png"
    gpu, capability = subprocess.check_output(nvidia_query(args.gpu, "name,compute_cap"), text=True).strip().rsplit(",", 1)
    major, minor = map(int, capability.strip().split("."))
    detector = "YuNet" if args.mode == "smart-real" else "DeepGHS"
    observations, baseline = {}, None

    def read_mask(prefix, name, shape):
        mask = array("f")
        mask.frombytes((prefix / f"{name}.mask-f32").read_bytes())
        if len(mask) != shape[0] * shape[1]:
            raise ValueError(f"unexpected saliency mask size for {name}")
        return mask

    for label in labels:
        name = f"precision-{label}"
        # The untimed sample has its own output count and keeps the timed inputs intact.
        sample_args = argparse.Namespace(**vars(args))
        sample_args.sources = sources
        result, _ = run(sample_args, name, [("cuda", False, folder, None)], precision=label, precision_trace=True)
        prefix = args.work / name
        counts = result["kernels"]
        expected = label if major >= 8 or (label == "fp16" and (major, minor) == (7, 5) and "GeForce RTX 20" in gpu) else "fp32"
        reported = {key.split("/")[0] for model in counts.values() for key in model}
        matches = {"U2-NetP": "3x3", detector: "1x1" if detector == "YuNet" else "3x3"}
        result["expectedPrecision"] = expected
        result["kernelPassed"] = reported <= {"fp32", expected} and all(
            counts.get(model, {}).get(f"{expected}/{op}", 0) > 0 for model, op in matches.items())
        samples = result["observations"]
        result["passed"] &= result["kernelPassed"] and bool(samples)
        if baseline is None:
            baseline = samples
        result["passed"] &= samples.keys() == baseline.keys()
        for output in samples.keys() & baseline.keys():
            sample, reference = samples[output], baseline[output]
            if sample["mask"] != reference["mask"]:
                result["passed"] = False
                continue
            raw = read_mask(prefix, output, sample["mask"])
            original = read_mask(args.work / "precision-fp32", output, reference["mask"])
            sample["maxSaliencyDelta"] = max(abs(a - b) for a, b in zip(raw, original))
            sample["matchesFp32Faces"] = sample["faces"] == reference["faces"]
            sample["matchesFp32Roi"] = sample["roi"] == reference["roi"]
        result["annotatedFacePassed"] = None
        if annotation:
            sample = samples.get(annotated_output)
            face_passed = False
            if sample:
                sw, sh = sample["source"]
                left, top, right, bottom = annotation["mainFace"]
                x, y, w, h = sample["roi"]
                detected = any(left <= (a + c / 2) * sw < right and top <= (b + d / 2) * sh < bottom
                               for a, b, c, d in sample["faces"])
                with Image.open(folder / "annotated.png") as source, Image.open(prefix / annotated_output) as output:
                    pixels_match = output.size == (w, h) and ImageChops.difference(
                        source.convert("RGB").crop((x, y, x + w, y + h)), output.convert("RGB")).getbbox() is None
                face_passed = detected and sample["covered"] == [sw, sh] and pixels_match and (
                    x <= left < right <= x + w and y <= top < bottom <= y + h)
            result["annotatedFacePassed"] = face_passed
            result["passed"] &= face_passed
        observations[label] = result
    return observations


def hybrid_variants(args, report):
    # Pillow only reads dimensions; inference still uses the unmodified original bytes.
    from PIL import Image

    def pixels(path):
        with Image.open(path) as img:
            return img.width * img.height

    sizes = [pixels(source) for source in args.sources]
    ordered = sorted(range(len(sizes)), key=sizes.__getitem__)
    eligible = ordered[:len(sizes) * 9 // 10]
    all_indices = list(range(len(sizes)))
    total = sum(sizes)
    baseline = staged_input(args, "all", all_indices)
    variants = {"pipeline": [("cuda", True, baseline, all_indices)]}
    report["partitions"] = {}
    for share in (5, 10):
        cpu = []
        weight = 0
        for index in eligible:
            if (weight + sizes[index]) * 100 > total * share:
                break
            cpu.append(index)
            weight += sizes[index]
        cpu.sort()
        gpu = sorted(set(all_indices) - set(cpu))
        if not cpu or len(gpu) < 8:
            raise ValueError(f"input does not support the {share}% split with at least eight CUDA images")
        name = f"hybrid{share}"
        report["partitions"][name] = {"cpuPixelShare": weight / total, "cpuIndices": cpu}
        variants[name] = [("cuda", True, staged_input(args, f"{name}-cuda", gpu), gpu),
                          ("cpu", False, staged_input(args, f"{name}-cpu", cpu), cpu)]
    return variants


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("exe", "input", "work"):
        parser.add_argument(name, type=lambda path: Path(path).resolve())
    parser.add_argument("--mode", choices=("smart-real", "smart-anime"), required=True)
    parser.add_argument("--study", choices=("devices", "pipeline", "hybrid", "weights", "cutlass", "heterogeneous", "dual",
                                           "dual-dispatch", "same-cuda", "cuda-input", "cuda-sessions", "cuda-precision"),
                        default="devices")
    parser.add_argument("--candidate-exe", type=lambda path: Path(path).resolve(),
                        help="candidate CLI in a separate directory with its own runtime (cutlass or dual-dispatch)")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--cuda-input-variant", choices=("pinned", "fused"), help="compare one CUDA input candidate with legacy")
    parser.add_argument("--cuda-input-lanes", choices=(1, 2), type=int, default=2, help="fixed lane count for the CUDA input study")
    parser.add_argument("--session-count", choices=SESSION_VARIANTS, action="append",
                        help="CUDA session candidate (repeatable, compares with one session)")
    parser.add_argument("--session-reference", choices=("1", "same-1", "auto"), default="1",
                        help="first CUDA session variant and correctness reference")
    parser.add_argument("--session-threads", type=int, default=0, help="thread budget for the CUDA session study")
    parser.add_argument("--session-input", choices=("fused", "pinned", "legacy"), default="fused")
    parser.add_argument("--session-operation", choices=("normalize", "build"), default="normalize")
    parser.add_argument("--session-build-backend", choices=("cuda", "cpu"), default="cuda")
    parser.add_argument("--precision-fixtures", type=Path,
                        help="locked annotated fixture root, checked during the untimed CUDA precision comparison")
    parser.add_argument("--repeat-to", type=int, metavar="COUNT",
                        help="repeat the sorted source set to COUNT items for the dual-dispatch throughput study")
    parser.add_argument("--size", default="180x320")
    parser.add_argument("--gpu", default="0", help="nvidia-smi index/UUID of the only visible GPU")
    parser.add_argument("--vulkan-device", type=int, default=1, help="device index from the ncnn Vulkan probe")
    parser.add_argument("--with-dual", action="store_true", help="include the dual-GPU candidate after single-GPU correctness")
    parser.add_argument("--dual-max-pixels", action="append", type=int, default=[], metavar="PIXELS",
                        help="add a dual-GPU variant with this aligned Vulkan pixel limit (repeatable, dual study)")
    parser.add_argument("--timeout", type=int, default=3600, help="seconds per run")
    args = parser.parse_args()
    if not args.exe.is_file() or not args.input.is_dir() or shutil.which("nvidia-smi") is None:
        parser.error("CLI, input directory and nvidia-smi must exist")
    if args.study in {"cutlass", "dual-dispatch"} and (
            os.name != "nt" or not args.candidate_exe or args.exe.parent == args.candidate_exe.parent
            or any(not exe.is_file() or not exe.with_name("opencv_dnn5.dll").is_file()
                   for exe in (args.exe, args.candidate_exe))):
        parser.error(f"{args.study} requires two Windows CLI directories, each with its own opencv_dnn5.dll")
    dnn = args.exe.with_name("opencv_dnn5.dll")
    if args.study == "weights" and (os.name != "nt" or not dnn.is_file()):
        parser.error("the weights study requires a Windows CUDA CLI beside the experimental opencv_dnn5.dll")
    if args.work.is_relative_to(args.input) or args.input.is_relative_to(args.work):
        parser.error("work and input must not overlap")
    def input_files(root):
        return sorted((p for p in root.rglob("*") if p.is_file() and p.suffix.lower() in IMAGE_EXTENSIONS),
                      key=lambda p: p.relative_to(root).parts)

    def input_hashes(root):
        return {p.relative_to(root).as_posix(): sha256(p) for p in input_files(root)}

    if args.dual_max_pixels and (args.study != "dual" or
                                 any(not 1024 <= n <= 4 * 1024**2 for n in args.dual_max_pixels)):
        parser.error("--dual-max-pixels requires the dual study and values in [1024, 4194304]")
    if args.study == "dual-dispatch" and args.mode != "smart-real":
        parser.error("the dual-GPU experiment only supports smart-real")
    if args.study == "cuda-sessions" and os.name != "nt":
        parser.error("the cuda-sessions study requires Windows")
    if args.study in {"same-cuda", "cuda-input"} and (os.name != "nt" or args.mode != "smart-anime"):
        parser.error(f"the {args.study} study requires Windows and smart-anime")
    if args.study != "cuda-sessions" and (args.session_count or args.session_threads or args.session_input != "fused"
                                         or args.session_operation != "normalize" or args.session_build_backend != "cuda"
                                         or args.session_reference != "1"):
        parser.error("session options require the cuda-sessions study")
    if args.session_threads < 0:
        parser.error("--session-threads must be nonnegative")
    if args.precision_fixtures and (args.study != "cuda-precision" or args.size != "180x320"):
        parser.error("--precision-fixtures requires the cuda-precision study at 180x320")
    original_input = args.input
    args.sources = input_files(original_input)
    if args.repeat_to is not None and (
            args.study != "dual-dispatch" or args.repeat_to < max(len(args.sources), 8)):
        parser.error("--repeat-to requires dual-dispatch and a count at least as large as the source set and eight")
    if args.rounds < 1 or len(args.sources) < (1 if args.repeat_to is not None or args.study in {"devices", "cuda-precision"} else 8):
        parser.error("positive round count and enough supported images are required")
    if len(args.sources) < 32 and (args.study == "same-cuda" or (args.study == "cuda-input" and args.cuda_input_lanes == 2)):
        parser.error("the two-lane CUDA study requires at least 32 images")
    args.gpu_uuid = subprocess.check_output(nvidia_query(args.gpu, "uuid"), text=True).strip()
    args.work.mkdir(parents=True, exist_ok=False)
    executables = (args.exe, args.candidate_exe) if args.study in {"cutlass", "dual-dispatch"} else (args.exe,)
    args.keep_names = {exe: keeps_source_names(exe, args.work) for exe in executables}

    repeat_input = None
    if args.repeat_to is not None:
        original_hashes = input_hashes(original_input)
        count = len(args.sources)
        args.input = staged_input(args, "repeat", (i % count for i in range(args.repeat_to)), renumber=True)
        args.sources = input_files(args.input)
        repeat_input = {"sourceCount": count, "itemCount": len(args.sources), "sourceSha256": original_hashes}
    source_hashes = input_hashes(args.input)
    report = {"executableSha256": sha256(args.exe), "mode": args.mode, "size": args.size, "study": args.study,
              "gpu": subprocess.check_output(nvidia_query(args.gpu, "name,driver_version,memory.total"), text=True).strip(),
              "inputSha256": source_hashes, "runs": []}
    if repeat_input is not None:
        report["repeatInput"] = repeat_input
    dual_limits = {f"dual-{n}": n for n in args.dual_max_pixels}
    if args.study == "hybrid":
        variants = hybrid_variants(args, report)
    elif args.study == "pipeline":
        variants = {label: [("cuda", pipeline, args.input, None)]
                    for label, pipeline in (("serial", False), ("pipeline", True))}
    elif args.study == "weights":
        report["opencvDnnSha256"] = sha256(dnn)
        variants = {label: [("cuda", True, args.input, None)] for label in ("pipeline", "reuse-weights")}
    elif args.study == "same-cuda":
        variants = {label: [("cuda", True, args.input, None)] for label in ("single", "same-cuda")}
    elif args.study == "cuda-input":
        candidates = (args.cuda_input_variant,) if args.cuda_input_variant else ("pinned", "fused")
        variants = {label: [("cuda", True, args.input, None)] for label in ("legacy", *candidates)}
    elif args.study == "cuda-sessions":
        variants = {label: [("cuda", True, args.input, None)]
                    for label in (args.session_reference,
                                  *(args.session_count or ("1", "same-1", "2", "legacy", "progressive", "online", "auto")),
                                  *(() if args.session_count or len(args.sources) < 1024 else ("3",)))}
        report["sessions"] = {"operation": args.session_operation, "cudaInput": args.session_input,
                              "precision": "fp32", "threads": args.session_threads, "jpgQuality": 100,
                              "pngCompression": 9, "webp": "lossless", "buildBackend": args.session_build_backend}
    elif args.study == "cuda-precision":
        variants = {label: [("cuda", False, args.input, None)] for label in ("fp32", "fp16", "tf32")}
    elif args.study in {"cutlass", "dual-dispatch"}:
        report["candidateExecutableSha256"] = sha256(args.candidate_exe)
        report["opencvDnnSha256ByVariant"] = {
            label: sha256(exe.with_name("opencv_dnn5.dll"))
            for label, exe in (("baseline", args.exe), ("cutlass", args.candidate_exe))}
        if args.study == "cutlass":
            variants = {label: [("cuda", True, args.input, None)] for label in ("baseline", "cutlass")}
        else:
            if len(set(report["opencvDnnSha256ByVariant"].values())) != 1:
                parser.error("dual-dispatch requires the same OpenCV DNN build")
            variants = {label: [(device, True, args.input, None)]
                        for label, device in (("cuda", "cuda"), ("dual-ordered", "dual"), ("dual", "dual"))}
            report["vulkanDeviceIndex"] = args.vulkan_device
    elif args.study == "dual":
        if os.name != "nt":
            parser.error("the dual study requires Windows")
        variants = {label: [("cuda" if label == "cuda" else "dual", True, args.input, None)]
                    for label in ("cuda", "dual", *dual_limits)}
        report["vulkanDeviceIndex"] = args.vulkan_device
        report["dualPixelLimitOverrides"] = dual_limits
    elif args.study == "heterogeneous":
        if os.name != "nt":
            parser.error("the heterogeneous study requires Windows")
        variants = {label: [(label, label != "cpu", args.input, None)]
                    for label in ("cpu", "cuda", "vulkan", "dual")
                    if label != "dual" or args.with_dual}
        report["vulkanDeviceIndex"] = args.vulkan_device
    else:
        variants = {device: [(device, False, args.input, None)] for device in ("cpu", "cuda")}
    labels = list(variants)
    reference = None
    reference_rois = None
    reference_library = None
    report_path = args.work / "report.json"
    reference_by_device = {}
    order_span = min(args.rounds, len(labels))
    for cycle in range(args.rounds):
        offset = (cycle % order_span) * len(labels) // order_span if args.study == "cuda-sessions" else cycle % len(labels)
        for label in labels[offset:] + labels[:offset]:
            name = f"{cycle + 1}-{label}"
            reuse_weights = label == "reuse-weights" if args.study == "weights" else None
            use_candidate = label == "cutlass" or (args.study == "dual-dispatch" and label != "dual-ordered")
            cuda_lanes = {"single": 1, "same-cuda": 2}.get(label) if args.study == "same-cuda" else None
            if args.study == "cuda-input":
                cuda_lanes = args.cuda_input_lanes
            elif args.study == "cuda-sessions":
                cuda_lanes = "auto" if label == "auto" or label in SESSION_TUNERS else (1 if label == "same-1" else int(label))
            result, outputs = run(args, name, variants[label], reuse_weights=reuse_weights,
                                  executable=args.candidate_exe if use_candidate else None,
                                  dual_max_pixels=dual_limits.get(label), cuda_lanes=cuda_lanes,
                                  cuda_input=label if args.study == "cuda-input" else
                                  args.session_input if args.study == "cuda-sessions" and args.mode == "smart-anime" else None,
                                  precision=label if args.study == "cuda-precision" else
                                  "fp32" if args.study == "cuda-sessions" else None,
                                  session_variant=label if args.study == "cuda-sessions" else None)
            if args.study in {"dual", "dual-dispatch"}:
                startup = result["children"][0]["metrics"].get("smartCropStartupMs")
                if startup is not None and 0 <= startup <= result["wallSeconds"] * 1000:
                    result["modelPreflightSeconds"] = startup / 1000
                    result["wallMinusModelPreflightSeconds"] = result["wallSeconds"] - startup / 1000
            if reference is None:
                reference = outputs
                report["referenceOutputSha256"] = reference
                reference_rois = result.get("cropRois")
                reference_library = (args.work / name, result["children"][0])
            result.update(variant=label, round=cycle + 1, identical=outputs == reference,
                          differingOutputs=sorted(k for k in reference.keys() | outputs.keys()
                                                  if reference.get(k) != outputs.get(k)))
            if args.study in {"cutlass", "heterogeneous", "dual", "dual-dispatch", "same-cuda", "cuda-input", "cuda-sessions"}:
                result["identicalCropRois"] = result["cropRois"] == reference_rois
                result["identical"] &= result["identicalCropRois"]
                result["differingOutputSha256"] = {key: outputs.get(key) for key in result["differingOutputs"]}
            if args.study == "cuda-sessions" and args.session_operation == "build":
                reference_path, reference_child = reference_library
                child = result["children"][0]
                exact = bool(reference_child["logicalSha256"]) and child["logicalSha256"] == reference_child["logicalSha256"]
                matching = exact
                if not exact and child["logicalSha256"] and reference_child["logicalSha256"] and (
                        child["featureBackend"] == reference_child["featureBackend"] == "template_cuda"):
                    matching, delta = template_library_equivalent(reference_path, args.work / name)
                    result["maxLibraryLabAbsDelta"] = delta
                result["identicalLibrary"] = exact
                result["equivalentLibrary"] = matching
                result["identical"] &= matching
            if args.study == "heterogeneous":
                if cycle == 0 and label in {"cpu", "cuda"}:
                    reference_by_device[label] = outputs, result["cropRois"]
                basis = "cuda" if label in {"cuda", "dual"} else "cpu"
                expected_outputs, expected_rois = reference_by_device[basis]
                different = sorted(k for k in expected_outputs.keys() | outputs.keys()
                                   if expected_outputs.get(k) != outputs.get(k))
                result.update(referenceVariant=basis, identical=not different and result["cropRois"] == expected_rois,
                              identicalCropRois=result["cropRois"] == expected_rois, differingOutputs=different,
                              differingOutputSha256={key: outputs.get(key) for key in different})
            report["runs"].append(result)
            print(f"{name}: {result['wallSeconds']:.2f}s, run OK={result['passed']}, identical={result['identical']}", flush=True)
            write_report(report_path, report)
    report["inputUnchanged"] = input_hashes(args.input) == source_hashes
    if repeat_input is not None:
        repeat_input["sourceUnchanged"] = input_hashes(original_input) == repeat_input["sourceSha256"]
        report["inputUnchanged"] &= repeat_input["sourceUnchanged"]
    grouped = {label: sorted((r for r in report["runs"] if r["variant"] == label), key=lambda r: r["round"])
               for label in labels}
    medians = {label: statistics.median(r["wallSeconds"] for r in runs) for label, runs in grouped.items()}
    report["medianWallSeconds"] = medians
    report["medianImagesPerSecond"] = {label: statistics.median(r["imagesPerSecond"] for r in runs)
                                       for label, runs in grouped.items()}
    report["wallSavings"] = {label: 1 - medians[label] / medians[labels[0]] for label in labels[1:]}
    report["speedup"] = medians[labels[0]] / medians[labels[1]]
    if args.study == "cuda-precision":
        report["precisionDiagnostics"] = compare_precision(args, labels, input_files)
        gates = all(result["passed"] for result in report["precisionDiagnostics"].values())
    elif args.study == "cuda-sessions":
        gates = all(run["passed"] and run["identical"] for run in report["runs"])
        fixed = [label for label in labels if label in {"1", "same-1"} or label.isdigit()
                 if all(run["feasible"] for run in grouped[label])]
        if "online" in grouped and fixed:
            best = min(fixed, key=medians.get)
            old = "auto" if "auto" in grouped else "legacy" if "legacy" in grouped else None
            report["sessionGate"] = {"bestFeasibleFixed": best, "vsBestFixed": medians["online"] / medians[best],
                                     "vsPreviousDefault": medians["online"] / medians[old] if old else None}
            parallel = len(args.sources) >= 1024 and "2" in fixed and all(
                run["children"][0]["metrics"].get("smartCropCudaLane2Images", 0) >= 16 for run in grouped["2"])
            valid_trials = all(run["children"][0]["metrics"].get("smartCropCudaTuningTrials", 0) > 0
                               for run in grouped["online"])
            report["sessionGate"]["validTrials"] = valid_trials
            report["sessionGate"]["passed"] = (gates and report["inputUnchanged"] and all(run["feasible"] for run in grouped["online"])
                and (not parallel or valid_trials) and report["sessionGate"]["vsBestFixed"] <= 1.03
                and (old is None or report["sessionGate"]["vsPreviousDefault"] <= 1.03))
    elif args.study in {"same-cuda", "cuda-input"}:
        vram = {label: [((b["gpuSampledPeakMiB"] - b["gpuBaselineMiB"]) -
                         (a["gpuSampledPeakMiB"] - a["gpuBaselineMiB"]))
                        if a["gpuSampledPeakMiB"] is not None and b["gpuSampledPeakMiB"] is not None else None
                        for a, b in zip(grouped[labels[0]], grouped[label])] for label in labels[1:]}
        report["sampledVramIncreaseMiBByVariant"] = vram
        minimum_savings = .10 if args.study == "same-cuda" else .03
        gates = any(report["wallSavings"][label] >= minimum_savings and all(d is not None and d <= 512 for d in vram[label])
                    for label in labels[1:])
    elif args.study in {"pipeline", "hybrid", "weights", "cutlass", "heterogeneous", "dual", "dual-dispatch"}:
        def working_set_deltas(label, base=labels[0]):
            pairs = zip(grouped[base], grouped[label])
            return [b["peakWorkingSetBytes"] - a["peakWorkingSetBytes"] if a["peakWorkingSetBytes"] and
                    b["peakWorkingSetBytes"] else None for a, b in pairs]

        deltas = {label: working_set_deltas(label) for label in labels[1:]}
        report["workingSetIncreaseBytesByVariant"] = deltas
        acceptable = [label for label in labels[1:]
                      if all(r["passed"] and r["identical"] for r in grouped[label])
                      and all(d is not None and d <= 512 * 1024**2 for d in deltas[label])]
        if args.study == "pipeline":
            gates = "pipeline" in acceptable and report["wallSavings"]["pipeline"] >= .10
        elif args.study == "weights":
            gates = "reuse-weights" in acceptable and report["wallSavings"]["reuse-weights"] >= .05
        elif args.study == "cutlass":
            vram = [((b["gpuSampledPeakMiB"] - b["gpuBaselineMiB"]) -
                     (a["gpuSampledPeakMiB"] - a["gpuBaselineMiB"]))
                    if a["gpuSampledPeakMiB"] is not None and b["gpuSampledPeakMiB"] is not None else None
                    for a, b in zip(grouped["baseline"], grouped["cutlass"])]
            report["sampledVramIncreaseMiB"] = vram
            gates = ("cutlass" in acceptable and medians["cutlass"] <= medians["baseline"] * 1.10
                     and all(delta is not None and delta <= 512 for delta in vram))
        elif args.study in {"dual", "dual-dispatch"}:
            def overlap(label):
                return [run["children"][0]["metrics"].get("smartCropDualOverlapMs", 0) for run in grouped[label]]

            report["dualOverlapMs"] = overlap("dual")
            for field, key in (("modelPreflightSeconds", "medianModelPreflightSeconds"),
                               ("wallMinusModelPreflightSeconds", "medianWallMinusModelPreflightSeconds")):
                report[key] = {label: statistics.median(r[field] for r in runs)
                               if all(field in r for r in runs) else None for label, runs in grouped.items()}
            if args.study == "dual-dispatch":
                report["gainVsOrderedDual"] = 1 - medians["dual"] / medians["dual-ordered"]
            candidates = [label for label in ("dual", *dual_limits) if label in acceptable
                          and all(value > 0 for value in overlap(label)) and report["wallSavings"][label] >= .05]
            report["dualCandidates"] = candidates
            gates = bool(candidates) and all(r["passed"] and r["identical"] for r in grouped["cuda"])
        elif args.study == "heterogeneous":
            correct = {label: all(r["passed"] and r["identical"] for r in runs) for label, runs in grouped.items()}
            vulkan_gain = report["wallSavings"]["vulkan"]
            vulkan_pass = correct["cpu"] and "vulkan" in acceptable and vulkan_gain >= .10
            report["vulkanCorrect"] = correct["cpu"] and correct["vulkan"]
            report["vulkanCandidate"] = vulkan_pass
            gates = vulkan_pass
            if "dual" in grouped:
                eligible = [label for label in ("cpu", "cuda", "vulkan") if correct[label] and (label != "vulkan" or vulkan_pass)]
                fastest = min(eligible, key=medians.get, default="cuda")
                growth = working_set_deltas("dual", fastest)
                gain = 1 - medians["dual"] / medians[fastest]
                report["dualReference"] = fastest
                report["dualWallSavings"] = gain
                report["dualWorkingSetIncreaseBytes"] = growth
                report["dualCandidate"] = (report["vulkanCorrect"] and correct["cuda"] and correct["dual"] and gain >= .05
                                           and all(d is not None and d <= 512 * 1024**2 for d in growth))
                gates = gates or report["dualCandidate"]
        else:
            # For multi-process runs, the sum of both individual peaks is a conservative ceiling.
            report["hybridCandidates"] = [label for label in acceptable if report["wallSavings"][label] >= .05]
            gates = bool(report["hybridCandidates"]) and all(r["passed"] and r["identical"] for r in grouped["pipeline"])
    else:
        gates = report["speedup"] >= 1.5
    if args.study not in {"hybrid", "heterogeneous", "dual"}:
        gates &= all(r["passed"] and (args.study in {"devices", "cuda-precision"} or r["identical"])
                     for r in report["runs"])
    report["passed"] = report["inputUnchanged"] and gates
    write_report(report_path, report)
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
