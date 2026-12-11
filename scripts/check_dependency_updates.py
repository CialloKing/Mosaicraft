"""Report dependency updates without changing the checked-out versions."""
import json
import os
import re
from collections import deque
from functools import cache
from pathlib import Path
from urllib.request import Request, urlopen
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parents[1]
REGISTRY = "microsoft/vcpkg"
SEMVER_TAG = re.compile(r"v?\d+\.\d+\.\d+")
EXCLUDED = ("qt", "cuda", "cudnn", "cutlass", "cublas", "nvcc")


@cache
def read_url(url):
    headers = {"User-Agent": "Mosaicraft-dependency-updates"}
    if url.startswith("https://api.github.com/") and (token := os.environ.get("GH_TOKEN")):
        headers["Authorization"] = f"Bearer {token}"
    with urlopen(Request(url, headers=headers), timeout=35) as response:
        return response.read()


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


def main():
    manifest = read_json("vcpkg.json")
    locked = manifest["builtin-baseline"]
    latest = github(f"repos/{REGISTRY}/commits/master")["sha"]
    old = registry_file(locked, "versions/baseline.json")["default"]
    new = registry_file(latest, "versions/baseline.json")["default"]
    overlays = {
        port.parent.name: read_json(port.relative_to(ROOT))
        for port in (ROOT / "cmake" / "ports").glob("*/vcpkg.json")
    }
    current_ports = native_dependencies(manifest, overlays, locked)
    latest_ports = native_dependencies(manifest, overlays, latest)
    checked = []
    overrides = {"aom": latest_aom(), "opencv5": latest_release("opencv/opencv").lstrip("v")}
    for port in sorted(current_ports.keys() | latest_ports.keys()):
        current = installed_version(port, overlays.get(port), old) if port in current_ports else "—"
        if port in overrides:
            candidate = overrides[port]
        elif port in new and port in latest_ports:
            candidate = installed_version(port, None, new)
        else:
            candidate = "—"
        checked.append((port, current, candidate))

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
    vulkan = read_json("cmake/vulkan-tools.json")
    ncnn = read_json("cmake/smart-crop-vulkan.json")["version"]
    upstream = [
        ("vcpkg registry", locked, latest),
        ("vcpkg tool", read_json("cmake/vcpkg-tool.json")["version"], latest_release("microsoft/vcpkg-tool")),
        ("opencv_contrib", versions["opencv_contrib"], latest_semver_tag("opencv/opencv_contrib")),
        ("Vulkan-Headers", vulkan["headers"]["version"], latest_semver_tag("KhronosGroup/Vulkan-Headers")),
        ("glslang", vulkan["glslang"]["version"], latest_release("KhronosGroup/glslang")),
        ("ncnn", ncnn, latest_release("Tencent/ncnn")),
        ("pnnx", ncnn, latest_release("pnnx/pnnx")),
    ]
    upstream.extend((package, versions[package], latest_release(repository)) for package, repository in vendored.items())

    summary = ["## 依赖更新检查", "", "| 依赖 | 当前锁定 | 最新可用 | 状态 |", "| --- | --- | --- | --- |"]
    for package, current, candidate in upstream + checked:
        status = "相同" if current.lstrip("v") == candidate.lstrip("v") else "有变化"
        summary.append(f"| {package} | `{current}` | `{candidate}` | {status} |")
    report = "\n".join(summary) + "\n"
    print(report, end="")
    if output := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(output, "a", encoding="utf-8") as file:
            file.write(report)


if __name__ == "__main__":
    main()
