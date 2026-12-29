"""Select CI jobs from NUL-delimited Git paths (including both sides of renames)."""
import sys
from fnmatch import fnmatchcase


manual = "--all" in sys.argv[1:]
paths = set() if manual else set(sys.stdin.buffer.read().decode("utf-8", "surrogateescape").split("\0"))
documents = {path for path in paths if path.startswith("docs/") or path.endswith(".md")}
paths -= documents


def changed(*patterns):
    return any(fnmatchcase(path, pattern) for path in paths for pattern in patterns)


all_jobs = manual or changed(".github/workflows/ci.yml", ".github/ci_paths.py")
shared = all_jobs or changed(
    "CMakeLists.txt", "CMakePresets.json", "src/CMakeLists.txt", "scripts/benchmarks/native/CMakeLists.txt",
    "src/core/*", "src/compute/*", "src/windows/*", "third_party/*",
    "tests/CMakeLists.txt", "tests/cmake/*", "tests/unit/*", "tests/regression/*", "tests/support/*",
    "contracts.json", "cli-options.json", "vcpkg*.json", ".github/actions/native-dependencies/*",
    "src/webui/frontend/viewer/viewer-core.js", "src/webui/frontend/viewer/portable-viewer.js",
    "cmake/cuda/*", "cmake/dependencies/*", "cmake/generate/*", "cmake/ports/*", "cmake/triplets/*",
    "cmake/Prepare*.cmake", "cmake/release/ReleaseChecks.cmake", "cmake/release/SmartCropRelease.cmake",
    "cmake/packaging/Packaging.cmake", "cmake/packaging/DeployRuntime.cmake.in",
    "cmake/manifests/cuda*.json", "cmake/manifests/cudnn*.json", "cmake/manifests/smart-crop-*.json",
    "cmake/manifests/vcpkg-tool.json", "cmake/manifests/vulkan-tools.json",
)
desktop_files = [p for p in paths if p.startswith("src/desktop/") and not p.startswith("src/desktop/installer/")]
desktop = shared or bool(desktop_files) or changed("tests/desktop/*")
installer = all_jobs or changed(
    "src/desktop/installer/*", "tests/installer/*", "src/desktop/resources/mosaicraft-icon.*",
    "cmake/manifests/qt-ifw.json", "vcpkg.json", "cmake/PrepareRelease.cmake",
    "cmake/dependencies/ManifestPaths.cmake", "cmake/release/ReleaseChecks.cmake", "cmake/packaging/MakeDesktopInstaller.cmake",
    "contracts.json", "LICENSE", "third_party/miniz/*",
)
cpu = shared or changed("src/cli/*", "src/webui/*", "tests/webui/*", "tests/integration/*",
                        "cmake/CleanDependencies.cmake", "cmake/DeduplicateDependencies.cmake")
docs = all_jobs or bool(documents) or changed("tools/release-check/*")
shell = all_jobs or changed("tests/webui/test_command_shell.js", "src/webui/frontend/app/command-shell.js")

groups = ("workspace", "canvas", "library", "preview", "export", "codecs")
suites = set()
if (all_jobs or changed("tests/desktop/Main.cpp", "tests/desktop/DesktopSmokeWindow.*", "tests/support/*")
        or any(path.endswith("/CMakeLists.txt") for path in desktop_files)):
    suites.update(groups)
else:
    if shared:
        suites.update(("workspace", "codecs"))
    if changed("tests/desktop/Export.cpp"):
        suites.add("codecs")
    for group in groups:
        if changed(f"tests/desktop/{group.capitalize()}.cpp"):
            suites.add(group)
    if changed("tests/desktop/Backend.cpp"):
        suites.add("preview")
    for path in desktop_files:
        if path.startswith(("src/desktop/ui/", "src/desktop/resources/", "src/desktop/i18n/")):
            continue  # Let uic, rcc and the translation compiler validate presentation changes.
        if "Library" in path or path.startswith("src/desktop/pages/library/"):
            suites.add("library")
        elif path.startswith("src/desktop/canvas/ImagePreviewView."):
            suites.update(("canvas", "library", "export", "codecs"))
        elif "CanvasImageItem" in path or path.startswith("src/desktop/canvas/Preview"):
            suites.update(("canvas", "preview"))
        elif path == "src/desktop/pages/edit/DimensionEdit.h":
            suites.add("workspace")
        elif "pages/edit/" in path:
            suites.update(("canvas", "preview", "export"))
        elif "pages/export/" in path or "TaskHistory" in path:
            suites.update(("export", "codecs"))
        elif path.startswith(("src/desktop/project/", "src/desktop/window/MainWindowDocument")):
            suites.update(("workspace", "preview", "export"))
        elif "DesktopTasks" in path or "MainWindowJobs" in path:
            suites.update(("library", "export"))
        else:
            suites.add("workspace")

for name, enabled in dict(docs=docs, shell=shell, cpu=cpu, desktop=desktop, installer=installer).items():
    print(f"{name}={str(enabled).lower()}")
print("suites=" + "|".join(group for group in groups if group in suites))
