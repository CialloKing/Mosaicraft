# 1. 开发环境搭建

开工时任选一种方式。[自行安装编译器和 SDK](#自行安装编译器qt-和-cuda) 使用指定的 Qt 和 CUDA 路径。[从零搭建](#从零搭建) 先安装系统工具链，再让 CMake 下载锁定的 SDK 和项目依赖。两种方式都通过 `cmake/PrepareDevelopment.cmake` 生成构建目录，接着按[构建、打包和安装](packaging.md)操作。

Windows x64 自定义预设如果启用了 Vulkan 智能裁剪，先准备对应的 SDK 和模型。[预设准备步骤](#windows-x64-预设与-vulkan-智能裁剪)

## 平台和工具链

| 平台 | 构建工具套件 | CMake | 锁定环境支持 |
| --- | --- | --- | --- |
| Windows x64 / ARM64 | Visual Studio 2026 的 MSVC、Windows SDK | 4.2+ | 两种架构均支持 vcpkg。自动下载 Qt、CUDA 和离线安装器工具用 Windows x64 |
| Linux x64 | GCC 或 Clang，Ninja | 3.21+ | vcpkg、Qt、CUDA、Vulkan |
| macOS ARM64 | Apple Clang、macOS SDK，Ninja | 3.21+ | vcpkg、Qt。Metal 需要完整 Xcode 和 Metal Toolchain |

所有构建要求 C++17 和 Git。默认生成 CPU 版 CLI 和 Web UI。Qt 用于桌面客户端，CUDA 用于 NVIDIA GPU 计算，运行 GPU 功能还需要对应驱动。

`CMakePresets.json` 也提供 `linux-arm64` 和 `macos-x64`，这两种预设直接使用 CMake，并为目标架构提供自己的依赖。Windows 的常用预设为 `windows-x64`、`windows-arm64`，Linux 和 macOS 的锁定环境对应 `linux-x64`、`macos-arm64`。

首次检出后，在仓库根目录执行以下各节的 CMake 命令。

```sh
git clone https://github.com/CialloKing/Mosaicraft.git
cd Mosaicraft
```

## 自行安装编译器、Qt 和 CUDA

1. 安装上表的编译器和工具。Windows 在 Visual Studio Installer 选「使用 C++ 的桌面开发」，构建 ARM64 时再加 MSVC ARM64 工具。Linux 可用 `CC` 和 `CXX` 为新构建目录选择编译器。 [Visual Studio 2026 下载](https://learn.microsoft.com/en-us/visualstudio/releases/2026/release-history)
2. 构建桌面端时，安装与目标架构和编译器匹配的 Qt 6.5+，包含 Qt Base 和 Qt Tools（Linguist Tools）。Windows x64 在 Qt 安装器里选 MSVC 64-bit 套件。需要部署 Qt 或生成安装器时用 Qt 6.10+，Windows 还需 Qt Image Formats（WebP、TIFF）。Windows 离线安装器额外需要 Qt SVG 和 Qt Installer Framework。 [Qt 安装说明](https://doc.qt.io/qt-6/get-and-install-qt.html) · [Qt Installer Framework](https://doc.qt.io/qtinstallerframework/)
3. 构建 CUDA 时，安装 CUDA Toolkit 13.5.0。项目校验 `nvcc` 13.5.37，目录应包含 `bin/nvcc`（Windows 是 `nvcc.exe`）。发布打包还需要 SDK 中的 `cuobjdump`。 [NVIDIA Toolkit 下载](https://developer.nvidia.com/cuda-13-5-0-download-archive) · [CUDA 编译目标](cuda.md)

下面以自装 Qt/CUDA 的 Windows x64 为例。把 SDK 路径替换为本机路径。依赖准备脚本优先采用显式传入的 `-DVCPKG_ROOT` 或终端的 `VCPKG_ROOT`。Visual Studio 开发者终端在安装了 vcpkg 组件时会提供这个路径。普通终端也可通过 `VSINSTALLDIR` 或 `vswhere` 找到 Visual Studio 2026 自带的 vcpkg。集成版通过微软的 Git 注册表按 `vcpkg.json` 的基线解析依赖。自动发现失败时，脚本在 `build/tools/vcpkg` 准备锁定版本。

```powershell
cmake -DDESKTOP=ON -DCUDA=ON `
  "-DQT_ROOT=C:/Qt/6.12.0/msvc2022_64" `
  "-DCUDAToolkit_ROOT=C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.5" `
  "-DBUILD_DIR=build/dev-desktop" -P cmake/PrepareDevelopment.cmake
```

Linux 示例中的 SDK 路径通常为 `"$HOME/Qt/6.12.0/gcc_64"` 和 `/usr/local/cuda-13.5`。macOS 桌面构建传 `-DDESKTOP=ON` 和 `-DQT_ROOT=…`，CPU CLI / Web UI 构建直接运行 `cmake -P cmake/PrepareDevelopment.cmake`。

`-DVCPKG_ROOT` 可以指定 Visual Studio 的 `VC/vcpkg` 目录或已锁定提交的 Git 检出。重新使用同一 Windows 构建目录时，切换 vcpkg 会刷新该目录的 CMake 缓存。传 `-DVCPKG_INSTALLED_DIR=<已安装依赖的根目录>` 可直接复用其中与目标 triplet 和功能匹配的依赖。用 `-DTARGET_ARCH=arm64` 在 Windows 选择 ARM64 目标，Qt 路径应指向 ARM64 套件，vcpkg 主机工具仍按实际主机架构选择。

本地安装依赖时，vcpkg 按机器可用的逻辑处理器数自动选择编译并发。终端中已设置的 `VCPKG_MAX_CONCURRENCY` 会指定并发上限。GitHub Actions 的依赖构建在 Windows 和 Linux 使用 4 路并发，在 macOS 使用 2 路。

Windows 本地终端会显示依赖包的 CMake 探测和 Ninja 构建进度。详细输出可在 `build/vcpkg-buildtrees/` 对应包的日志中查看。

## 从零搭建

### Windows

用 PowerShell 安装 Git、CMake 和 Visual Studio 2026 Build Tools。安装程序可能请求管理员权限，结束后打开新的终端确认 `git --version` 和 `cmake --version`。 [Visual Studio 命令行安装参数](https://learn.microsoft.com/en-us/visualstudio/install/use-command-line-parameters-to-install-visual-studio?view=visualstudio) · [C++ 工作负载](https://learn.microsoft.com/en-us/visualstudio/install/workload-component-id-vs-build-tools?view=visualstudio)

```powershell
winget install --exact --id Git.Git --source winget
winget install --exact --id Kitware.CMake --source winget
winget install --exact --id Microsoft.VisualStudio.BuildTools --source winget `
  --override "--passive --wait --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
```

检出源码后，在仓库根目录运行。第一条配置 CPU 版 CLI 和 Web UI，第二条配置 Qt + CUDA + Vulkan 并准备离线安装器工具。可以按开发目标任选一条。

```powershell
cmake "-DBUILD_DIR=build/dev-cpu" -P cmake/PrepareDevelopment.cmake

cmake -DINSTALLER=ON -DCUDA=ON -DVULKAN=ON -DDESKTOP_WEBUI=ON `
  "-DBUILD_DIR=build/dev-desktop" -P cmake/PrepareDevelopment.cmake
```

### Linux

Ubuntu 22.04 可用于原生 CLI / Web UI，锁定 Qt 桌面包的 CI 使用 Ubuntu 24.04。按所需功能安装以下组件。`patchelf` 用于部署 vcpkg 共享库，`glslang-tools` 用于 Vulkan，桌面打包的 X11 / Wayland 依赖可按[运行环境](automation.md#运行环境)安装。

```sh
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  build-essential cmake ninja-build git ca-certificates curl zip unzip tar pkg-config patchelf
# 需要 Vulkan 时
sudo apt-get install -y --no-install-recommends glslang-tools
```

在仓库根目录配置 CPU 或桌面变体。需要 CUDA 或 Vulkan 时在配置命令中加 `-DCUDA=ON` 或 `-DVULKAN=ON`，使用独立目录。Qt 桌面构建需要安装相应的图形系统库。

```sh
cmake -DBUILD_DIR=build/dev-cpu -P cmake/PrepareDevelopment.cmake
cmake -DDESKTOP=ON -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake
```

### macOS

先执行 `xcode-select --install` 并完成弹出的安装。安装 Homebrew 后运行 `brew install cmake ninja`。需要 Metal 时还要在完整 Xcode 中安装 Metal Toolchain 并选择该 Xcode 的开发目录。在 Apple Silicon 上使用本机 ARM64 终端配置。 [Homebrew](https://brew.sh/)

```sh
cmake -DBUILD_DIR=build/dev-cpu -P cmake/PrepareDevelopment.cmake
cmake -DDESKTOP=ON -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake
```

### 下载与缓存

脚本按选项准备 Qt、CUDA、Vulkan 和安装器，复用已校验的下载文件。首次运行需要网络。它使用仓库锁定的 Qt 6.12.0、Qt Installer Framework 4.11.0、CUDA 13.5.0 和 vcpkg 依赖 OpenCV 5.1.0。SDK 解包到 `build/tools/`，vcpkg 的安装树位于 `third_party/vcpkg_installed/`。

未传 `BUILD_DIR` 时，脚本输出 `build/development/<平台预设>`，并按启用项附加 `-desktop`、`-cuda`、`-vulkan`、`-smart-crop`。切换编译器、架构、依赖变体或 SDK 时使用新的构建目录。用 `cmake --build` 继续构建即可复用已经生成的配置。

## GPU 后端与编译配置

| 需求 | 环境准备选项 | 直接配置用的项目选项 |
| --- | --- | --- |
| NVIDIA CUDA | `-DCUDA=ON`，自装时加 `-DCUDAToolkit_ROOT=…` | `-DMOSAICRAFT_CUDA=ON`，指定 `CUDAToolkit_ROOT` |
| Vulkan | `-DVULKAN=ON`，Linux 需系统 `glslangValidator` | `-DMOSAICRAFT_VULKAN=ON`，可指定 `MOSAICRAFT_VULKAN_INCLUDE`、`MOSAICRAFT_GLSLANG` |
| Metal | 在完整 Xcode 中安装 Metal Toolchain | `-DMOSAICRAFT_METAL=ON` |
| CPU 智能裁剪 | `-DSMART_CROP=ON`，安装 OpenCV DNN 和锁定模型 | `-DMOSAICRAFT_SMART_CROP=ON`，指定 DNN 依赖和模型目录 |

CUDA/Vulkan 计算后端和智能裁剪推理使用各自的选项。双后端智能裁剪需要 CUTLASS、ncnn 和已校验的转换模型。 [智能裁剪本地构建](smart-crop.md#本地构建) · [打包命令](packaging.md#cmake-发布入口)

如需直接配置预设，运行 `cmake --list-presets` 查看本机可用项。可将 `CMakeUserPresets.example.json` 复制为本地 `CMakeUserPresets.json` 并修改路径。自备依赖时准备 OpenCV **5.1.0** 的 `core`、`imgproc`、`imgcodecs` 和 SQLite、TIFF、PNG、JPEG、Zlib 开发库，可用 `OpenCV_DIR` 指向包含 `OpenCVConfig.cmake` 的目录。使用 Windows 预设时，显式提供自用的 `CMAKE_TOOLCHAIN_FILE` 或使用该预设预期的 vcpkg 布局。Linux 交叉编译需要目标工具链和目标库。macOS 的库必须包含目标架构。

### Release 链接时优化实验

直接配置时可加 `-DMOSAICRAFT_LTO=ON`，例如 `cmake --preset linux-x64 -B build/linux-x64-lto -DMOSAICRAFT_LTO=ON`。该选项默认关闭。通过 CMake 的 IPO 检查后，Release 的 `mosaicraft_core` 和 `mosaicraft_archive` 共享库启用链接时优化。AVX2、AVX-512 专用对象独立编译，以保持运行时指令集分派的边界。

MSVC 构建依赖 CMake 扫描对象文件生成 DLL 导出表，该扫描无法识别 `/GL` 对象。MSVC 或 IPO 检查失败时，配置会给出警告并使用常规 Release 优化。

### Windows x64 预设与 Vulkan 智能裁剪

`-DVULKAN=ON` 准备 Vulkan 计算后端。自定义预设启用 `MOSAICRAFT_SMART_CROP_VULKAN` 时，另需锁定的 ncnn SDK 和 Vulkan 推理模型。运行预设前，在仓库根目录用 PowerShell 准备所需文件。

```powershell
foreach ($mode in 'Vulkan', 'Models', 'SmartCropVulkan', 'SmartCropVulkanModels') {
    cmake "-DMODE=$mode" -P cmake/PrepareRelease.cmake
    if ($LASTEXITCODE -ne 0) { throw "Preparation failed for $mode" }
}
```

在 `CMakeUserPresets.json` 的 `cacheVariables` 中设置以下选项。`${sourceDir}` 指向仓库根目录。

| 配置项 | 默认路径或取值 |
| --- | --- |
| `MOSAICRAFT_SMART_CROP`、`MOSAICRAFT_SMART_CROP_VULKAN` | 均设为 `true` |
| `ncnn_DIR` | `SmartCropVulkan` 输出的 x64 配置目录，位于 `build/tools/smart-crop-vulkan/sdk-windows/` 下，内含 `ncnnConfig.cmake` |
| `MOSAICRAFT_NCNN_LICENSE` | `${sourceDir}/build/tools/smart-crop-vulkan/ncnn-LICENSE.txt` |
| `MOSAICRAFT_SMART_CROP_MODELS_DIR` | `${sourceDir}/build/smart-crop-models/prepared`，存放 ONNX 模型 |
| `MOSAICRAFT_SMART_CROP_VULKAN_MODELS_DIR` | `${sourceDir}/build/smart-crop-models/prepared/vulkan`，存放三个模型的 `.param` 和 `.bin` 文件 |
| `MOSAICRAFT_VULKAN_INCLUDE`、`MOSAICRAFT_GLSLANG` | 启用 `MOSAICRAFT_VULKAN` 时分别指向 `${sourceDir}/build/tools/vulkan/Vulkan-Headers/include` 和 `${sourceDir}/build/tools/vulkan/glslang/bin/glslang.exe` |

预设还需要匹配的 OpenCV DNN 安装树。用 `-DSMART_CROP=ON` 运行 `PrepareDevelopment.cmake` 后，将 `VCPKG_INSTALLED_DIR` 指向 `${sourceDir}/third_party/vcpkg_installed/smart-crop`。同时启用 CUDA CUTLASS 智能裁剪时，按双后端流程准备依赖，并选择 `${sourceDir}/third_party/vcpkg_installed/smart-crop-cutlass`。[双后端依赖准备](packaging.md#cmake-发布入口)

如果配置时找不到 ncnn，运行 `MODE=SmartCropVulkan` 后核对 `ncnn_DIR` 是否指向实际包含 `ncnnConfig.cmake` 的目录，再重新运行预设。
