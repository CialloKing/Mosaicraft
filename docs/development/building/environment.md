# 1. 开发环境搭建

本文带你完成本地开发环境的配置，并生成可直接编译的 CMake 构建目录。配置完成后，直接进入 [2. 构建、打包和安装流程](packaging.md) 编译与运行测试。

根据本机情况选择一条搭建路线：

- **路线 A：[自行安装编译器和 CUDA](#route-a-manual-install)** — 适合已安装或希望自行管理 IDE 与 CUDA 的开发者。
- **路线 B：[从零开始自动搭建](#route-b-auto-setup)** — 适合干净机器。只安装最小系统工具链，由 `cmake/PrepareDevelopment.cmake` 按仓库清单准备并校验默认的 vcpkg、Qt、CUDA、Vulkan、ncnn 与智能裁剪模型。

**附录**：[后端参数组合与选项速查](#backend-options) 、[进阶配置](#advanced-config)

## 准备工作：平台要求与获取源码

| 平台 | 编译器与构建工具 | 最低 CMake 版本 | 自动环境支持 |
| --- | --- | --- | --- |
| Windows x64 / ARM64 | Visual Studio 2026（MSVC + Windows SDK） | 4.2+ | 桌面端通过 vcpkg 编译，安装器仅支持 x64 |
| Linux x64 | GCC 或 Clang + Ninja | 3.21+ | vcpkg、Qt、CUDA、Vulkan、GPU 智能裁剪 |
| macOS ARM64 | Apple Clang + macOS SDK + Ninja | 3.21+ | vcpkg、Qt、CPU 智能裁剪（Metal 需完整 Xcode 及 Metal Toolchain） |

所有平台要求 **C++17** 与 **Git**。默认配置仅构建 CPU 版 CLI 和 Web UI；构建桌面端需 Qt，运行 GPU 功能还需对应显卡驱动。`CMakePresets.json` 另提供 `linux-arm64` 和 `macos-x64` 预设，需直接调用 CMake 并自备目标架构依赖。

<a id="get-source"></a>

**克隆源码命令：**

```sh
git clone https://github.com/CialloKing/Mosaicraft.git
cd Mosaicraft
```

---

<a id="route-a-manual-install"></a>

## 路线 A：自行安装编译器和 CUDA

### 第 1 步：安装系统编译器与构建组件

- **Windows（[Visual Studio 2026](https://learn.microsoft.com/en-us/visualstudio/releases/2026/release-history)）**：在安装程序中一次性勾选：
  - 工作负载：**使用 C++ 的桌面开发**（MSVC 编译器 + Windows SDK）；
  - 单个组件：**vcpkg 包管理器**（`Microsoft.VisualStudio.Component.Vcpkg`），勾选后构建脚本会自动通过 `VSINSTALLDIR` 或 `vswhere` 发现并复用 VS 自带的 vcpkg；**用于Windows的C++ Cmake工具**（`Microsoft.VisualStudio.Component.VC.CMake.Project`）。
  - 按需勾选：**MSVC ARM64 生成工具**（仅构建 Windows ARM64 时）。
  - 如本机未装 Git 或 `cmake --version` 低于 4.2，请单独安装 Git 与 CMake 4.2+。
- **Linux（Ubuntu / Debian）**：一次装齐基础工具及按需的 Vulkan / Qt 图形库（如需指定编译器，配置前设置 `CC`、`CXX`）：
  ```sh
  sudo apt-get update
  sudo apt-get install -y --no-install-recommends \
    build-essential cmake ninja-build git ca-certificates curl zip unzip tar pkg-config patchelf

  # 可选：启用 Vulkan 计算后端时
  sudo apt-get install -y --no-install-recommends glslang-tools

  # 可选：构建或运行 Qt 桌面端时
  sudo apt-get install -y --no-install-recommends \
    libgl-dev libegl-dev libopengl-dev libglu1-mesa-dev libx11-xcb-dev \
    libxrender-dev libxi-dev libxkbcommon-dev libxkbcommon-x11-dev libxcb-cursor-dev \
    libxcb-icccm4-dev libxcb-keysyms1-dev libxcb-shape0-dev libxcb-randr0-dev libxcb-xkb-dev \
    libxcb-image0-dev libxcb-render-util0-dev libxcb-xinerama0-dev libxcb-xinput-dev libxcb-sync-dev \
    libxcb-xfixes0-dev libxcb-glx0-dev libxcb-util-dev libsm-dev libwayland-dev wayland-protocols \
    libfontconfig1-dev libxext-dev libxfixes-dev libxrandr-dev libxcursor-dev \
    autoconf autoconf-archive automake libtool nasm \
    gperf
  ```
- **macOS（Apple Silicon）**：执行 `xcode-select --install`（需 Metal 时安装完整 Xcode 及 Metal Toolchain），安装 [Homebrew](https://brew.sh/) 后运行 `brew install cmake ninja autoconf autoconf-archive automake libtool`。

### 第 2 步：选择 Qt 来源（自装 Qt 或 vcpkg 源码构建）

- **路线 A（推荐本地开发）：自行安装 Qt**，可自由选择满足最低版本要求的任意 Qt 版本，跳过 vcpkg 从源码编译 Qt：
  - **桌面端开发**：**Qt 6.5+**，需包含 `Widgets`、`Network` 与翻译工具（`LinguistTools`）。
  - **Qt 运行库部署 / Windows 离线安装器 / 安装向导**：**Qt 6.10+**，另需 `Qt Image Formats`（WebP、TIFF）与 `Qt SVG`（向导使用）。
  - 在第 4 步传入 `-DQT_PREFIX=<Qt 安装目录>`（或直接传 `-DQt6_DIR=<含 Qt6Config.cmake 的目录>`），脚本会自动关闭 `MOSAICRAFT_USE_VCPKG_QT` 并复用非 Qt 的 vcpkg 依赖树。
- **路线 B / 省略 `-DQT_PREFIX` 与 `-DQt6_DIR`**：传入 `-DDESKTOP=ON` 时，默认由 vcpkg 的 `desktop` 特性从源码构建 Qt 6（默认基线为 6.12.1）（含 Widgets、Network、SVG、WebP、TIFF、翻译工具和语言包），适合干净机器与 CI 打包。首次构建耗时较长，相同编译器、triplet 和依赖配置可复用本机 vcpkg 二进制缓存。仅构建 CLI 和 Web UI 时省略 `-DDESKTOP=ON`。

### 第 3 步：按需安装 CUDA（仅构建 NVIDIA GPU）

可安装 [CUDA Toolkit 13.5.0](https://developer.nvidia.com/cuda-13-5-0-download-archive) 或兼容的新版 CUDA 13。项目要求 `nvcc` **至少为 13.5.37**，编译器、头文件与运行库必须来自同一 SDK。发布打包还需要该 SDK 的 `cuobjdump`（架构与驱动说明见 [CUDA 配置与验收](cuda.md)）。

### 第 4 步：生成构建目录

在仓库根目录执行配置命令，将 SDK 路径替换为本机路径。计算后端（`CUDA`、`VULKAN`）与智能裁剪后端（`SMART_CROP`（仅CPU）、`SMART_CROP_CUDA`、`SMART_CROP_VULKAN`）可按需自由组合，注意启用对应组件后需要填写组件的路径依赖：

```powershell
# Windows（PowerShell）：桌面端（使用自装 Qt 6.x）+ CUDA + Vulkan + 双后端 GPU 智能裁剪
# 如需构建本地离线安装器，将 -DDESKTOP=ON 换为 -DINSTALLER=ON（详见下方「Windows 离线安装器配置」）
# 省略 -DQT_PREFIX 则改为由 vcpkg 从源码构建 Qt 6
cmake -DDESKTOP=ON -DQT_PREFIX="C:/Qt/6.12.0/msvc2022_64" `
  -DCUDA=ON -DVULKAN=ON `
  -DSMART_CROP_CUDA=ON -DSMART_CROP_VULKAN=ON `
  "-DCUDAToolkit_ROOT=C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.5" `
  "-DBUILD_DIR=build/dev-desktop" -P cmake/PrepareDevelopment.cmake
```

```sh
# Linux（POSIX Shell）：桌面端（自装 Qt 6.x 时追加 -DQT_PREFIX=/path/to/qt/6.x.y/gcc_64）+ CUDA + Vulkan + 双后端 GPU 智能裁剪
cmake -DDESKTOP=ON -DQT_PREFIX=/path/to/qt/6.12.0/gcc_64 \
  -DCUDA=ON -DVULKAN=ON \
  -DSMART_CROP_CUDA=ON -DSMART_CROP_VULKAN=ON \
  -DCUDAToolkit_ROOT=/usr/local/cuda-13.5 \
  -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake

# macOS（Apple Silicon 本机 ARM64 终端）：桌面端（Homebrew Qt 示例；加 -DSMART_CROP=ON 可启用 CPU 智能裁剪；仅 CPU CLI / Web UI 可省略 -DDESKTOP）
cmake -DDESKTOP=ON -DQT_PREFIX="$(brew --prefix qt)" \
  -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake
```

> **Windows vcpkg 与 ARM64**：脚本按 `-DVCPKG_ROOT` → `VCPKG_ROOT` 环境变量 → Visual Studio 2026 集成的 `VC/vcpkg` → 自动在 `build/tools/vcpkg` 准备默认基线的顺序解析 vcpkg。若环境变量中的 Git 仓库缺少基线，脚本会尝试使用 VS 集成版。显式指定的路径始终优先。构建 ARM64 时追加 `-DTARGET_ARCH=arm64`。

### 使用兼容的新版依赖

- `cmake/PrepareDevelopment.cmake` 和 `cmake/PrepareRelease.cmake` 支持 `-DVCPKG_ROOT=<本地仓库>`。Git 仓库的 HEAD 必须等于或包含 `vcpkg.json` 的最低基线。浅克隆需补齐到基线的提交历史。安装时使用实际 HEAD 生成临时清单和缓存键，仓库中的清单保持不变。VS 集成版仍用项目基线解析依赖。
- 独立 vcpkg 工具最低为 `2026-11-30`，还需满足所选仓库的工具版本。若 Windows 新仓库要求更新的工具，可提前安装，或给准备命令加 `-DVCPKG_TOOL_SHA256=<该版本的 SHA-256>`。自动下载仍验证哈希。
- 自备的 OpenCV 支持 5.1.0 起的 5.x。默认源码包继续按 `cmake/ports/` 中的补丁和校验值构建。可用 `-DVCPKG_INSTALLED_DIR=<已有安装树>` 复用兼容的新版库。切换 SDK 后使用独立构建目录，并确保 OpenCV 的 CUDA 主次版本与所选 SDK 一致。
- 自备 Vulkan 工具时同时指定 `-DMOSAICRAFT_VULKAN_INCLUDE=<头文件目录>` 和 `-DMOSAICRAFT_GLSLANG=<编译器>`。自备 ncnn 时传入 `-Dncnn_DIR=<配置目录>` 和 `-DMOSAICRAFT_NCNN_LICENSE=<许可证文件>`，要求启用 Vulkan 的静态 SDK，版本至少为 `20261020`。模型与发布许可证仍按清单校验。

GitHub Actions 的 **Dependency updates** 每周一北京时间 09:17 比对 vcpkg 依赖、仓库内第三方库和 Vulkan 工具版本。Qt 和 CUDA 相关依赖不参加周检。结果在运行摘要中，也可手动运行该工作流。

---

<a id="route-b-auto-setup"></a>

## 路线 B：从零开始自动搭建

仅需安装操作系统最小编译工具链，其余默认 SDK（Qt IFW 4.11.1、CUDA 13.5.0、Vulkan、ncnn、模型）与 vcpkg 依赖（Qt 6.12.1、OpenCV 5.1.0 等）均由 `PrepareDevelopment.cmake` 自动下载校验。

### Windows

1. 在 PowerShell 安装 Git、CMake 与 Visual Studio 2026 Build Tools（顺带勾选 vcpkg 组件），完成后**打开新终端**确认 `git --version` 与 `cmake --version`（4.2+）。[命令行安装参数](https://learn.microsoft.com/en-us/visualstudio/install/use-command-line-parameters-to-install-visual-studio?view=visualstudio) · [工作负载组件 ID](https://learn.microsoft.com/en-us/visualstudio/install/workload-component-id-vs-build-tools?view=visualstudio)

   ```powershell
   winget install --exact --id Git.Git --source winget
   winget install --exact --id Kitware.CMake --source winget
   winget install --exact --id Microsoft.VisualStudio.BuildTools --source winget `
     --override "--passive --wait --norestart --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.Vcpkg --includeRecommended"
   ```

2. 在仓库根目录按目标任选一条配置（可自由增减开关）：

   ```powershell
   # 仅 CPU 版 CLI + Web UI
   cmake "-DBUILD_DIR=build/dev-cpu" -P cmake/PrepareDevelopment.cmake

   # 桌面端 + Web UI + 离线安装器 + CUDA/Vulkan 计算 + 双后端 GPU 智能裁剪
   cmake -DINSTALLER=ON -DDESKTOP_WEBUI=ON -DCUDA=ON -DVULKAN=ON `
     -DSMART_CROP_CUDA=ON -DSMART_CROP_VULKAN=ON `
     "-DBUILD_DIR=build/dev-desktop" -P cmake/PrepareDevelopment.cmake
   ```

<a id="route-b-linux"></a>

### Linux

Ubuntu 22.04 可用于原生 CLI / Web UI，Qt 桌面包的 CI 基线为 Ubuntu 24.04。先按路线 A 第 1 步的 `apt-get` 命令装齐基础工具与按需依赖，再在仓库根目录配置：

```sh
# 仅 CPU 版 CLI + Web UI
cmake -DBUILD_DIR=build/dev-cpu -P cmake/PrepareDevelopment.cmake

# 桌面端 + CUDA/Vulkan + 双后端 GPU 智能裁剪（按需删减任意 GPU / 智能裁剪开关）
cmake -DDESKTOP=ON -DCUDA=ON -DVULKAN=ON \
  -DSMART_CROP_CUDA=ON -DSMART_CROP_VULKAN=ON \
  -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake
```

<a id="route-b-macos"></a>

### macOS

GitHub Actions 的 macOS ARM64 运行器容量不足，项目暂时停用 macOS 自动 CI 和自动打包。[克隆仓库](#get-source)即可获取主分支的最新源码。要与某次 Release 一致，克隆后运行 `git switch --detach vX.Y.Z`，将 `vX.Y.Z` 换成该版本的标签。

在 Apple Silicon 的 ARM64 终端执行 `xcode-select --install`，安装完成后用 [Homebrew](https://brew.sh/) 执行 `brew install cmake ninja autoconf autoconf-archive automake libtool`。以下两种 CPU 构建任选其一，在仓库根目录执行。

**Qt 桌面客户端**（首次构建会编译 Qt，耗时较长）

```sh
cmake -DDESKTOP=ON -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake
cmake --build build/dev-desktop --config Release --parallel
open build/dev-desktop/Release/bin/MosaicraftDesktop.app
```

**命令行和 Web UI**

```sh
cmake -DBUILD_DIR=build/dev-cpu -P cmake/PrepareDevelopment.cmake
cmake --build build/dev-cpu --config Release --parallel
./build/dev-cpu/Release/bin/mosaicraft --version
./build/dev-cpu/Release/bin/MosaicraftWebUI
```

以上命令不包含智能裁剪模型。需要与发布包相同的 CPU 智能裁剪功能时，按[打包说明](packaging.md#cmake-release-entry)中的 macOS ARM64 步骤生成 [CLI / Web UI 归档](packaging.md#macos-native-package)或 [Qt 桌面归档](packaging.md#macos-desktop-package)。启用 Metal 还需完整 Xcode 和 Metal Toolchain。

---

<a id="windows-installer-config"></a>

## Windows 离线安装器配置

如需本地构建 Windows 离线安装器（`.exe`），构建目录需满足以下配置条件：

- 仅支持原生 **Windows x64**；
- 需要 **Qt Installer Framework 4.11+**。默认使用自动下载组件，已有安装器工具时可指定目录 `-DQT_IFW_BIN_DIR="C:/Qt/Tools/QtInstallerFramework/4.11/bin"`，跳过下载 IFW 组件。
- 配置时传 `-DINSTALLER=ON`（自动启用 `DESKTOP` 与 `DEPLOY_QT`，无需重复传入）；可同时传入 `-DQT_PREFIX="C:/Qt/6.x.y/msvc2022_64"` 使用自装 Qt（需 **6.10+** 及 `Qt Image Formats`、`Qt SVG`）。开启 `-DDESKTOP_WEBUI=ON` 或智能裁剪开关后，安装向导会提供对应可选组件。

```powershell
cmake -DINSTALLER=ON -DQT_PREFIX="C:/Qt/6.12.0/msvc2022_64" `
  -DDESKTOP_WEBUI=ON -DCUDA=ON -DVULKAN=ON `
  -DSMART_CROP_CUDA=ON -DSMART_CROP_VULKAN=ON `
  "-DCUDAToolkit_ROOT=C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.5" `
  "-DBUILD_DIR=build/dev-desktop" -P cmake/PrepareDevelopment.cmake
```

配置完成后，按 [2. 构建、打包和安装流程](packaging.md#local-windows-installer) 中的构建命令生成安装器。

--- 

<a id="backend-options"></a>

## 后端参数组合与选项速查

`cmake/PrepareDevelopment.cmake` 支持自由组合计算后端与智能裁剪后端，自动匹配独立的 vcpkg 依赖树与默认构建目录：

| 需求 | `PrepareDevelopment.cmake` 参数 | 自动联动与说明 |
| --- | --- | --- |
| Qt 桌面端 | `-DDESKTOP=ON` | 对应 `MOSAICRAFT_BUILD_DESKTOP=ON`；未传 `QT_PREFIX` / `Qt6_DIR` 时启用 `MOSAICRAFT_USE_VCPKG_QT=ON` |
| 使用自装 Qt（跳过 vcpkg 编译 Qt） | `-DQT_PREFIX=<目录>` 或 `-DQt6_DIR=<目录>` | 需搭配 `-DDESKTOP=ON` / `-DINSTALLER=ON`；开发需 Qt 6.5+，部署与安装器需 Qt 6.10+ |
| 桌面端附带 Web UI / 部署 Qt | `-DDESKTOP_WEBUI=ON` / `-DDEPLOY_QT=ON` | 需同时启用 `DESKTOP` |
| Windows 离线安装器 | `-DINSTALLER=ON`（自装加 `-DQT_IFW_BIN_DIR=...`） | 启用后会自动启用 `DESKTOP` 与 `DEPLOY_QT` |
| NVIDIA CUDA 计算 | `-DCUDA=ON`（自装加 `-DCUDAToolkit_ROOT=...`） | 对应 `MOSAICRAFT_CUDA=ON` |
| Vulkan 计算 | `-DVULKAN=ON`（Linux 需 `glslang-tools`） | 对应 `MOSAICRAFT_VULKAN=ON` |
| Metal 计算 | 需完整 Xcode + Metal Toolchain | 直接配置时传 `-DMOSAICRAFT_METAL=ON` |
| CPU 智能裁剪 | `-DSMART_CROP=ON` | 准备 ONNX 模型与 `smart-crop` 依赖树 |
| CUDA 智能裁剪 | `-DSMART_CROP_CUDA=ON` | 自动启用 `SMART_CROP`、`CUDA` 与免 cuDNN 的 `SMART_CROP_CUTLASS`（使用 `smart-crop-cutlass` 依赖树） |
| Vulkan 智能裁剪 | `-DSMART_CROP_VULKAN=ON` | 自动启用 `SMART_CROP`，准备 ncnn SDK 与 Vulkan `.param`/`.bin` 模型；可独立开启或与 `SMART_CROP_CUDA` 并存 |
| 复用已有 vcpkg 依赖树 | `-DVCPKG_INSTALLED_DIR=<目录>` | 跳过 `vcpkg install`，直接复用匹配的 triplet |
| 关闭自动去重 | `-DDEDUPLICATE_DEPENDENCIES=OFF` | 保留本次安装的包暂存目录，跳过硬链接去重。已有硬链接不变 |

- **缓存与目录**：默认 SDK 解包在 `build/tools/`，vcpkg 安装树位于 `third_party/vcpkg_installed/`。各后端的桌面依赖使用独立的 `desktop/` 子目录，避免 CLI 构建切换特性时移除 Qt。未指定 `-DBUILD_DIR` 时默认输出至 `build/development/<平台预设>-<启用特性>`。切换编译器、架构或后端组合时请使用独立构建目录。
- 本地安装或升级包后，vcpkg 会清理本次包暂存文件，项目再用硬链接**共享内容相同的依赖文件**。去重需要 Python 3.8+ 和支持硬链接的文件系统。缺少 Python 或其他依赖准备任务仍在运行时会跳过这一步。已有安装可[手动预览和去重](packaging.md#deduplicate-dependencies)。
- **并发与日志**由构建工具管理。需要限制资源时，安装依赖可设置 `VCPKG_MAX_CONCURRENCY`，构建项目可指定 `cmake --build … --parallel N`。常规依赖构建日志位于 `build/vcpkg-buildtrees/`。
- 本地 Windows 桌面构建使用 vcpkg 编译 Qt 时，优先读取 `build/dependency-cache/`，再使用 vcpkg 默认的读写缓存。显式设置的 `VCPKG_BINARY_SOURCES` 仍然优先。
- **Windows 下从源码编译 Qt** 时，vcpkg、临时文件和进度监控共用同一真实目录，无需映射盘符。控制台会打印 `Qt dependency build directory` 和实际路径。本地优先使用仓库内的 `.q/<配置代号>/`，例如普通桌面版使用 `.q/d/`，CUTLASS 版使用 `.q/k/`。GitHub Actions 优先使用 `RUNNER_TEMP` 下的短目录。
- 如果路径包含 `+` 或超过 30 个字符，脚本可回退到项目所在盘的 `mcf-build/qt-<标识>/`。也可以设置环境变量 `MOSAICRAFT_QT_BUILD_ROOT` 指向可写的绝对路径，例如 `D:\qt-build`。根目录加上自动生成的 `/qt-<10 位标识>` 后须满足上述长度限制。

---

<a id="advanced-config"></a>

## 进阶配置（按需查阅）

- **直接使用 CMake 预设**：运行 `cmake --list-presets` 查看可用预设，可复制 `CMakeUserPresets.example.json` 为 `CMakeUserPresets.json` 定制路径。自备依赖时需提供 **OpenCV 5.x，至少 5.1.0**（`core`、`imgproc`、`imgcodecs`；智能裁剪另需 `dnn`、`objdetect`）以及 SQLite、TIFF、PNG、JPEG、Zlib 开发库，并用 `OpenCV_DIR` 指向 `OpenCVConfig.cmake` 目录；使用 Windows 预设需显式提供 `CMAKE_TOOLCHAIN_FILE` 或沿用预设的 vcpkg 布局。
- **Release 链接时优化（LTO）实验**：直接配置时可加 `-DMOSAICRAFT_LTO=ON`（默认关闭，例如 `cmake --preset linux-x64 -B build/linux-x64-lto -DMOSAICRAFT_LTO=ON`）。通过 IPO 检查后仅对 `mosaicraft_core` 与 `mosaicraft_archive` 启用 LTO，AVX2/AVX-512 对象保持独立编译以维持运行时指令集分派边界；MSVC 因 DLL 导出扫描不兼容 `/GL` 会自动告警并回退常规 Release 优化。

---

**下一步**：环境配置完成后，继续阅读 [2. 构建、打包和安装流程](packaging.md)。
