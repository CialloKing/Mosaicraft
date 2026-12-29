"""Report dependency updates without changing the checked-out versions."""
import json
import os
import re
import sys
import time
from collections import deque
from concurrent.futures import ThreadPoolExecutor
from functools import cache
from http.client import IncompleteRead
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parents[2]
REGISTRY = "microsoft/vcpkg"
SEMVER_TAG = re.compile(r"v?\d+\.\d+\.\d+")
EXCLUDED = ("qt", "cuda", "cudnn", "cutlass", "cublas", "nvcc")


@cache
def read_url(url):
    headers = {"User-Agent": "Mosaicraft-dependency-updates"}
    if url.startswith("https://api.github.com/") and (token := os.environ.get("GH_TOKEN")):
        headers["Authorization"] = f"Bearer {token}"
    for attempt in range(3):
        try:
            with urlopen(Request(url, headers=headers), timeout=20) as response:
                return response.read()
        except (OSError, IncompleteRead) as error:
            if attempt == 2 or (isinstance(error, HTTPError) and error.code not in (408, 429) and error.code < 500):
                raise
            time.sleep(2 ** attempt)


def github(path):
    return json.loads(read_url(f"https://api.github.com/{path}"))


def registry_file(revision, path):
    url = f"https://raw.githubusercontent.com/{REGISTRY}/{revision}/{path}"
    return json.loads(read_url(url))


def read_json(path):
    return json.loads((ROOT / path).read_text(encoding="utf-8"))


def name(dependency):
    return dependency if isinstance(dependency, str) else dependency["name"]


def feature_names(dependencies):
    return {name(dependency) for dependency in dependencies}


def native_dependencies(manifest, overlays, revision):
    # The union covers CPU and smart-crop profiles across supported platforms.
    pending = deque(manifest["dependencies"])
    for feature in manifest.get("features", {}).values():
        pending.extend(feature.get("dependencies", []))
    ports, enabled = {}, {}
    while pending:
        item = pending.popleft()
        port = name(item)
        if port.startswith(EXCLUDED):
            continue
        if port not in ports:
            ports[port] = overlays[port] if port in overlays else registry_file(revision, f"ports/{port}/vcpkg.json")
            enabled[port] = set()
            pending.extend(ports[port].get("dependencies", []))
        metadata = ports[port]
        features = feature_names(item.get("features", [])) if isinstance(item, dict) else set()
        if isinstance(item, str) or item.get("default-features", True):
            features |= feature_names(metadata.get("default-features", []))
        for feature in features - enabled[port]:
            pending.extend(metadata.get("features", {}).get(feature, {}).get("dependencies", []))
        enabled[port].update(features)
    return ports


def format_port_version(version, port_version):
    return f"{version}#{port_version}" if port_version else version


def installed_version(port, overlay, baseline):
    if overlay:
        key = next(key for key in ("version", "version-semver", "version-string", "version-date") if key in overlay)
        return format_port_version(overlay[key], overlay.get("port-version", 0))
    entry = baseline[port]
    return format_port_version(entry["baseline"], entry["port-version"])


def latest_release(repository):
    return github(f"repos/{repository}/releases/latest")["tag_name"]


def latest_semver_tag(repository):
    tags = github(f"repos/{repository}/tags?per_page=100")
    versions = (tag["name"] for tag in tags if SEMVER_TAG.fullmatch(tag["name"]))
    return max(versions, key=lambda tag: tuple(map(int, tag.lstrip("v").split("."))))


def latest_aom():
    tree = ElementTree.fromstring(read_url("https://storage.googleapis.com/aom-releases?prefix=libaom-"))
    versions = []
    for key in tree.findall(".//{*}Key"):
        match = re.fullmatch(r"libaom-(\d+)\.(\d+)\.(\d+)\.tar\.gz", key.text or "")
        if match:
            versions.append(tuple(map(int, match.groups())))
    return ".".join(map(str, max(versions)))


def registry_updates(manifest, latest):
    locked = manifest["builtin-baseline"]
    old = registry_file(locked, "versions/baseline.json")["default"]
    new = registry_file(latest, "versions/baseline.json")["default"]
    overlays = {
        port.parent.name: read_json(port.relative_to(ROOT))
        for port in (ROOT / "cmake" / "ports").glob("*/vcpkg.json")
    }
    current_ports = native_dependencies(manifest, overlays, locked)
    latest_ports = native_dependencies(manifest, overlays, latest)
    checked = []
    for port in sorted(current_ports.keys() | latest_ports.keys()):
        current = installed_version(port, overlays.get(port), old) if port in current_ports else "—"
        if port in new and port in latest_ports:
            candidate = installed_version(port, None, new)
        else:
            candidate = "—"
        checked.append((port, current, candidate))
    return checked


def lookup(label, fetch, *args):
    # Keep independent checks and the Actions summary available during an upstream outage.
    try:
        return fetch(*args)
    except (OSError, IncompleteRead, ValueError, KeyError, ElementTree.ParseError) as error:
        print(f"{label}: {error}", file=sys.stderr)
        return None


def main():
    manifest = read_json("vcpkg.json")
    versions = dict(
        line.split()[:2] for line in (ROOT / "third_party_versions.txt").read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.lstrip().startswith("#") and not line[0].isspace()
    )
    vendored = {
        "cpp-httplib": "yhirose/cpp-httplib",
        "doctest": "doctest/doctest",
        "hnswlib": "nmslib/hnswlib",
        "miniz": "richgel999/miniz",
        "nlohmann-json": "nlohmann/json",
        "PicoSHA2": "okdshin/PicoSHA2",
        "OpenSeadragon": "openseadragon/openseadragon",
    }
    vulkan = read_json("cmake/manifests/vulkan-tools.json")
    ncnn = read_json("cmake/manifests/smart-crop-vulkan.json")["version"]
    sources = [
        ("vcpkg tool", read_json("cmake/manifests/vcpkg-tool.json")["version"], latest_release, "microsoft/vcpkg-tool"),
        ("opencv_contrib", versions["opencv_contrib"], latest_semver_tag, "opencv/opencv_contrib"),
        ("Vulkan-Headers", vulkan["headers"]["version"], latest_semver_tag, "KhronosGroup/Vulkan-Headers"),
        ("glslang", vulkan["glslang"]["version"], latest_release, "KhronosGroup/glslang"),
        ("ncnn", ncnn, latest_release, "Tencent/ncnn"),
        ("pnnx", ncnn, latest_release, "pnnx/pnnx"),
    ]
    sources.extend((key, versions[key], latest_release, repo) for key, repo in vendored.items())
    with ThreadPoolExecutor() as pool:
        pending = [(key, current, pool.submit(lookup, key, fetch, repo)) for key, current, fetch, repo in sources]
        overrides = {
            "aom": pool.submit(lookup, "aom", latest_aom),
            "opencv5": pool.submit(lookup, "opencv5", latest_release, "opencv/opencv"),
        }
        latest = lookup(REGISTRY, lambda: github(f"repos/{REGISTRY}/commits/master")["sha"])
        ports = lookup(REGISTRY, registry_updates, manifest, latest) if latest else None
    rows = [("vcpkg registry", manifest["builtin-baseline"], latest)]
    rows.extend((key, current, future.result()) for key, current, future in pending)
    if ports is None:
        rows.append(("vcpkg 依赖树", "—", None))
        rows.extend((key, None, future.result()) for key, future in overrides.items())
    else:
        for key, current, candidate in ports:
            if key in overrides:
                candidate = overrides[key].result()
            rows.append((key, current, candidate))

    summary = ["## 依赖更新检查", "", "| 依赖 | 当前锁定 | 最新可用 | 状态 |", "| --- | --- | --- | --- |"]
    for package, current, candidate in rows:
        if candidate is None or current is None:
            status = "检查失败"
        else:
            status = "相同" if current.lstrip("v") == candidate.lstrip("v") else "有变化"
        summary.append(f"| {package} | `{current or '—'}` | `{candidate or '—'}` | {status} |")
    report = "\n".join(summary) + "\n"
    print(report, end="")
    if output := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(output, "a", encoding="utf-8") as file:
            file.write(report)
    if any(candidate is None for _, _, candidate in rows):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
