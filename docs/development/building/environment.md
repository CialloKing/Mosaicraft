# 1. 开发环境搭建

本文带你完成本地开发环境的配置，并生成可直接编译的 CMake 构建目录。配置完成后，直接进入 [2. 构建、打包和安装流程](packaging.md) 编译与运行测试。

根据本机情况选择一条搭建路线：

- **路线 A：[自行安装编译器、Qt 和 CUDA](#route-a-manual-install)** — 适合已安装或希望自行管理 IDE、Qt 与 CUDA 的开发者。
- **路线 B：[从零开始自动搭建](#route-b-auto-setup)** — 适合干净机器。只安装最小系统工具链，由 `cmake/PrepareDevelopment.cmake` 自动下载并校验仓库锁定的 vcpkg、Qt、CUDA、Vulkan、ncnn 与智能裁剪模型。

**附录**：[后端参数组合与选项速查](#backend-options) 、[进阶配置](#advanced-config)

## 准备工作：平台要求与获取源码

| 平台 | 编译器与构建工具 | 最低 CMake 版本 | 自动环境支持 |
| --- | --- | --- | --- |
| Windows x64 / ARM64 | Visual Studio 2026（MSVC + Windows SDK） | 4.2+ | 自动脚本仅支持 Windows x64。arm仅能下载安装vcpkg |
| Linux x64 | GCC 或 Clang + Ninja | 3.21+ | vcpkg、Qt、CUDA、Vulkan、GPU 智能裁剪 |
| macOS ARM64 | Apple Clang + macOS SDK + Ninja | 3.21+ | vcpkg、Qt、CPU 智能裁剪（Metal 需完整 Xcode 及 Metal Toolchain） |

所有平台要求 **C++17** 与 **Git**。默认配置仅构建 CPU 版 CLI 和 Web UI；构建桌面端需 Qt，运行 GPU 功能还需对应显卡驱动。`CMakePresets.json` 另提供 `linux-arm64` 和 `macos-x64` 预设，需直接调用 CMake 并自备目标架构依赖。

**克隆源码命令：**

```sh
git clone https://github.com/CialloKing/Mosaicraft.git
cd Mosaicraft
```

---

<a id="route-a-manual-install"></a>

## 路线 A：自行安装编译器、Qt 和 CUDA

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
    libgl-dev libegl-dev libopengl-dev libxkbcommon-x11-0 libxcb-cursor0 libxcb-icccm4 \
    libxcb-image0 libxcb-keysyms1 libxcb-render-util0 libxcb-xkb1 libxcb-xinerama0 \
    libxcb-xinput0 libx11-xcb1 libxcb-randr0 libxcb-shape0 libxcb-shm0 libxcb-sync1 \
    libxcb-xfixes0 libwayland-client0 libwayland-cursor0 libwayland-egl1
  ```
- **macOS（Apple Silicon）**：执行 `xcode-select --install`（需 Metal 时安装完整 Xcode 及 Metal Toolchain），安装 [Homebrew](https://brew.sh/) 后运行 `brew install cmake ninja`。

### 第 2 步：按需安装 Qt（用于构建桌面端）

打开 [Qt 安装程序](https://doc.qt.io/qt-6/get-and-install-qt.html)，选择与目标架构和编译器匹配的套件（Windows x64 选 MSVC 64-bit，ARM64 选 MSVC ARM64，Linux 选 Desktop gcc 64-bit，macOS 选桌面套件），按需勾选以下组件：
- **基础开发（Qt 6.5+）**：**Qt Base**、**Qt Tools（Linguist Tools）**；
- **部署或本地安装（Qt 6.10+）**：加选 **Qt Image Formats**（WebP、TIFF）；
- **Windows 离线安装器**：加选 **Qt SVG** 及 Tools 下的 **[Qt Installer Framework](https://doc.qt.io/qtinstallerframework/) 4.11+**。

### 第 3 步：按需安装 CUDA（仅构建 NVIDIA GPU）

安装 [CUDA Toolkit 13.5.0](https://developer.nvidia.com/cuda-13-5-0-download-archive)。项目校验 `nvcc` **13.5.37** 且要求位于所指定的 SDK 目录内；发布打包同时需要自带的 `cuobjdump`（架构与驱动说明见 [CUDA 配置与验收](cuda.md)）。

### 第 4 步：生成构建目录

在仓库根目录执行配置命令，将 SDK 路径替换为本机路径。计算后端（`CUDA`、`VULKAN`）与智能裁剪后端（`SMART_CROP`（仅CPU）、`SMART_CROP_CUDA`、`SMART_CROP_VULKAN`）可按需自由组合，注意启用对应组件后需要填写组件的路径依赖：

```powershell
# Windows（PowerShell）：桌面端 + CUDA + Vulkan + 双后端 GPU 智能裁剪
# 如需构建本地离线安装器，将 -DDESKTOP=ON 换为 -DINSTALLER=ON（详见下方「Windows 离线安装器配置」）
cmake -DDESKTOP=ON -DCUDA=ON -DVULKAN=ON `
  -DSMART_CROP_CUDA=ON -DSMART_CROP_VULKAN=ON `
  "-DQT_ROOT=C:/Qt/6.12.0/msvc2022_64" `
  "-DCUDAToolkit_ROOT=C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.5" `
  "-DBUILD_DIR=build/dev-desktop" -P cmake/PrepareDevelopment.cmake
```

```sh
# Linux（POSIX Shell）：桌面端 + CUDA + Vulkan + 双后端 GPU 智能裁剪
cmake -DDESKTOP=ON -DCUDA=ON -DVULKAN=ON \
  -DSMART_CROP_CUDA=ON -DSMART_CROP_VULKAN=ON \
  -DQT_ROOT="$HOME/Qt/6.12.0/gcc_64" \
  -DCUDAToolkit_ROOT=/usr/local/cuda-13.5 \
  -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake

# macOS（Apple Silicon 本机 ARM64 终端）：桌面端（加 -DSMART_CROP=ON 可启用 CPU 智能裁剪；仅 CPU CLI / Web UI 可省略 -DDESKTOP 与 -DQT_ROOT）
cmake -DDESKTOP=ON -DQT_ROOT="$HOME/Qt/6.12.0/macos" \
  -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake
```

> **Windows vcpkg 与 ARM64**：脚本按 `-DVCPKG_ROOT` → `VCPKG_ROOT` 环境变量 → Visual Studio 2026 集成的 `VC/vcpkg` → 自动在 `build/tools/vcpkg` 准备锁定版本的顺序解析 vcpkg；同一构建目录切换 vcpkg 来源时自动刷新缓存。构建 ARM64 时追加 `-DTARGET_ARCH=arm64` 并将 `-DQT_ROOT` 指向 ARM64 套件。

GitHub Actions 的 **Dependency updates** 每周一北京时间 09:17 比对 vcpkg 依赖、仓库内第三方库和 Vulkan 工具版本。Qt 和 CUDA 相关依赖不参加周检。结果在运行摘要中，也可手动运行该工作流。

---

<a id="route-b-auto-setup"></a>

## 路线 B：从零开始自动搭建

仅需安装操作系统最小编译工具链，其余锁定 SDK（Qt 6.12.0、Qt IFW 4.11.1、CUDA 13.5.0、Vulkan、ncnn、模型）与 vcpkg 依赖（OpenCV 5.1.0 等）均由 `PrepareDevelopment.cmake` 自动下载校验。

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

Ubuntu 22.04 可用于原生 CLI / Web UI，锁定 Qt 桌面包的 CI 基线为 Ubuntu 24.04。先按路线 A 第 1 步的 `apt-get` 命令装齐基础工具与按需依赖，再在仓库根目录配置：

```sh
# 仅 CPU 版 CLI + Web UI
cmake -DBUILD_DIR=build/dev-cpu -P cmake/PrepareDevelopment.cmake

# 桌面端 + CUDA/Vulkan + 双后端 GPU 智能裁剪（按需删减任意 GPU / 智能裁剪开关）
cmake -DDESKTOP=ON -DCUDA=ON -DVULKAN=ON \
  -DSMART_CROP_CUDA=ON -DSMART_CROP_VULKAN=ON \
  -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake
```

### macOS

执行 `xcode-select --install`（需 Metal 时装完整 Xcode 与 Metal Toolchain）和 `brew install cmake ninja`，再在 Apple Silicon ARM64 终端的仓库根目录配置：

```sh
cmake -DBUILD_DIR=build/dev-cpu -P cmake/PrepareDevelopment.cmake
cmake -DDESKTOP=ON -DBUILD_DIR=build/dev-desktop -P cmake/PrepareDevelopment.cmake
```

---

<a id="windows-installer-config"></a>

## Windows 离线安装器配置

如需本地构建 Windows 离线安装器（`.exe`），构建目录需满足以下配置条件：

- 仅支持原生 **Windows x64**；
- Qt 套件须包含 **Qt Image Formats** 与 **Qt SVG**（自装 Qt 缺少这两个模块时，可省略 `-DQT_ROOT` 由脚本自动下载锁定 Qt）；
- 需要 **Qt Installer Framework 4.11+**。默认使用自动下载组件，如果需要使用自行安装的Qt套件，添加Qt IFW目录 `-DQT_IFW_BIN_DIR="C:/Qt/Tools/QtInstallerFramework/4.11/bin"`，将跳过下载ifw组件。
- 配置时传 `-DINSTALLER=ON`（自动启用 `DESKTOP` 与 `DEPLOY_QT`，无需重复传入）；开启 `-DDESKTOP_WEBUI=ON` 或智能裁剪开关后，安装向导会提供对应可选组件。

```powershell
cmake -DINSTALLER=ON -DDESKTOP_WEBUI=ON -DCUDA=ON -DVULKAN=ON `
  -DSMART_CROP_CUDA=ON -DSMART_CROP_VULKAN=ON `
  "-DQT_ROOT=C:/Qt/6.12.0/msvc2022_64" `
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
| Qt 桌面端 | `-DDESKTOP=ON`（自装加 `-DQT_ROOT=...`） | 对应 `MOSAICRAFT_BUILD_DESKTOP=ON` |
| 桌面端附带 Web UI / 部署 Qt | `-DDESKTOP_WEBUI=ON` / `-DDEPLOY_QT=ON` | 需同时启用 `DESKTOP` |
| Windows 离线安装器 | `-DINSTALLER=ON`（自装加 `-DQT_IFW_BIN_DIR=...`） | 启用后会自动启用 `DESKTOP` 与 `DEPLOY_QT` |
| NVIDIA CUDA 计算 | `-DCUDA=ON`（自装加 `-DCUDAToolkit_ROOT=...`） | 对应 `MOSAICRAFT_CUDA=ON` |
| Vulkan 计算 | `-DVULKAN=ON`（Linux 需 `glslang-tools`） | 对应 `MOSAICRAFT_VULKAN=ON` |
| Metal 计算 | 需完整 Xcode + Metal Toolchain | 直接配置时传 `-DMOSAICRAFT_METAL=ON` |
| CPU 智能裁剪 | `-DSMART_CROP=ON` | 准备 ONNX 模型与 `smart-crop` 依赖树 |
| CUDA 智能裁剪 | `-DSMART_CROP_CUDA=ON` | 自动启用 `SMART_CROP`、`CUDA` 与免 cuDNN 的 `SMART_CROP_CUTLASS`（使用 `smart-crop-cutlass` 依赖树） |
| Vulkan 智能裁剪 | `-DSMART_CROP_VULKAN=ON` | 自动启用 `SMART_CROP`，准备锁定 ncnn SDK 与 Vulkan `.param`/`.bin` 模型；可独立开启或与 `SMART_CROP_CUDA` 并存 |
| 复用已有 vcpkg 依赖树 | `-DVCPKG_INSTALLED_DIR=<目录>` | 跳过 `vcpkg install`，直接复用匹配的 triplet |

- **缓存与目录**：锁定 SDK 解包在 `build/tools/`，vcpkg 安装树位于 `third_party/vcpkg_installed/`（普通、`/smart-crop`、`/smart-crop-cutlass` 相互隔离）。未指定 `-DBUILD_DIR` 时默认输出至 `build/development/<平台预设>-<启用特性>`。切换编译器、架构或后端组合时请使用独立构建目录。
- **并发与日志**：本地和 GitHub Actions 默认由 vcpkg 和构建工具自动选择并发数。需要限制资源时，安装依赖可设置 `VCPKG_MAX_CONCURRENCY`，构建项目可指定 `cmake --build … --parallel N`。详细依赖构建日志位于 `build/vcpkg-buildtrees/`。

---

<a id="advanced-config"></a>

## 进阶配置（按需查阅）

- **直接使用 CMake 预设**：运行 `cmake --list-presets` 查看可用预设，可复制 `CMakeUserPresets.example.json` 为 `CMakeUserPresets.json` 定制路径。自备依赖时需提供 **OpenCV 5.1.0**（`core`、`imgproc`、`imgcodecs`；智能裁剪另需 `dnn`、`objdetect`）以及 SQLite、TIFF、PNG、JPEG、Zlib 开发库，并用 `OpenCV_DIR` 指向 `OpenCVConfig.cmake` 目录；使用 Windows 预设需显式提供 `CMAKE_TOOLCHAIN_FILE` 或沿用预设的 vcpkg 布局。
- **Release 链接时优化（LTO）实验**：直接配置时可加 `-DMOSAICRAFT_LTO=ON`（默认关闭，例如 `cmake --preset linux-x64 -B build/linux-x64-lto -DMOSAICRAFT_LTO=ON`）。通过 IPO 检查后仅对 `mosaicraft_core` 与 `mosaicraft_archive` 启用 LTO，AVX2/AVX-512 对象保持独立编译以维持运行时指令集分派边界；MSVC 因 DLL 导出扫描不兼容 `/GL` 会自动告警并回退常规 Release 优化。

---

**下一步**：环境配置完成后，继续阅读 [2. 构建、打包和安装流程](packaging.md)。
