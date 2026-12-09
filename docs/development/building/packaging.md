# 2. 构建、打包和安装流程

完成 [1. 开发环境搭建](environment.md) 后，你已拥有配置好的构建目录（下文沿用 `build/dev-cpu` 和 `build/dev-desktop`）。本文前半部分覆盖**日常开发构建、测试与本地安装**，后半部分覆盖**正式发布级归档与安装包制作**。所有命令均在仓库根目录执行。

## 构建和测试

```sh
# 1. 编译产品目标
cmake --build build/dev-cpu --config Release --parallel 4

# 2. 编译当前配置对应的测试及产品目标
cmake --build build/dev-cpu --config Release --target mosaicraft_test_targets --parallel 4

# 3. 运行单元测试
ctest --test-dir build/dev-cpu -C Release --no-tests=error --output-on-failure
```

- **默认产物**：普通配置生成 `mosaicraft`（CLI）与 `MosaicraftWebUI`；桌面配置（`-DDESKTOP=ON`）生成进程内调用核心库的 `MosaicraftDesktop` 与独立 `mosaicraft` CLI（加 `-DDESKTOP_WEBUI=ON` 可同时构建 Web UI）。产物位于 `<构建目录>/Release/bin`（macOS 桌面端为 `MosaicraftDesktop.app`）。
- **构建类型与测试开关**：配置时加 `-DTESTS=ON` 可让普通 `cmake --build` 自动编测试。切换到 `RelWithDebInfo` 时，Windows 在构建/测试传 `--config RelWithDebInfo` / `-C RelWithDebInfo`，Linux/macOS（Ninja）在配置时传 `-DCMAKE_BUILD_TYPE=RelWithDebInfo`。
- **Windows 桌面端冒烟测试**：覆盖真实建库、预览、换图、保存、重开与导出：
  ```powershell
  ctest --test-dir build/dev-desktop -C Release -R '^desktop_smoke$' --no-tests=error --output-on-failure
  ```
  桌面归档验收时会先独立检查 CLI，再隐藏 CLI 路径以验证 Qt 进程内执行；历史归档沿用对应版本的 worker 流程。

## 本地源码安装

### CLI / Web UI 本地安装

```sh
cmake --install build/dev-cpu --config Release --prefix build/install-cpu
```

程序与 Web UI 资源安装到 `--prefix` 根目录；开启 `MOSAICRAFT_BUNDLE_RUNTIME` 时一并部署依赖运行库（Linux 需 `patchelf`）。运行 `./mosaicraft.exe --version`（Windows）或 `./mosaicraft --version`（Linux/macOS）即可验证。

### Windows 桌面端本地安装与离线安装器

Windows 桌面版需在配置时开启 `DEPLOY_QT` 或 `INSTALLER`（Qt 须含 **Qt Image Formats**），也可对已有构建目录追加 `MOSAICRAFT_DEPLOY_QT=ON`。以下命令将 Qt 运行库、插件、CLI 与桌面程序安装到用户目录并注册 `.mscproj` 文件关联：

```powershell
cmake -S . -B build/dev-desktop -DMOSAICRAFT_DEPLOY_QT=ON
cmake --build build/dev-desktop --config Release --parallel 4
$installDir = "$env:LOCALAPPDATA/Programs/Mosaicraft"
cmake --install build/dev-desktop --config Release --prefix "$installDir"
& "$installDir/MosaicraftDesktop.exe"
```

- 手动删除安装目录前，先执行 `"$installDir/MosaicraftDesktop.exe" --unregister-project-file` 清理关联；仅临时检查安装树时可设 `MOSAICRAFT_STAGE_INSTALL=1` 跳过关联注册。Linux / macOS 的可搬移桌面目录按下方[Qt 桌面发布包](#qt-桌面发布包)生成。
- **Windows 本地离线安装器**：配置时传 `-DINSTALLER=ON`（自装工具时加 `-DQT_IFW_BIN_DIR="C:/Qt/Tools/QtInstallerFramework/4.11/bin"`）后执行：
  ```powershell
  cmake --build build/dev-desktop --config Release --target mosaicraft_desktop_installer --parallel 4
  ```
  产物为 `build/dev-desktop/Mosaicraft_v<版本>_desktop_setup.exe` 及同名 `.sha256`。开启 `-DDESKTOP_WEBUI=ON` 或 `-DSMART_CROP=ON` 后安装向导提供对应可选组件，支持离线安装、覆盖升级与卸载。[Qt 离线安装器说明](https://www.google.com/search?q=https%3A%2F%2Fdoc.qt.io%2Fqtinstallerframework%2Fifw-offline-installers.html)

## 清理依赖构建中间文件

```sh
cmake -P cmake/CleanDependencies.cmake
```

清理 `build/` 下的 vcpkg 编译树、包暂存、下载目录、二进制缓存与构建状态；保留 `third_party/vcpkg_installed/` 中的已安装库、`build/tools/` 中的工具链与 SDK 及项目构建产物。

---

## CMake 发布入口

> 面向**正式归档制作与发版验证**。`cmake/Release.cmake`（CLI / Web UI）与 `cmake/ReleaseDesktop.cmake`（Qt 桌面端）要求在干净的 Git 检出上运行，自动完成构建、运行库部署、归档打包、`.sha256` 生成与解包验收。可用 `-DBUILD_DIR` 和 `-DOUTPUT_DIR` 隔离目录。

- **自由组合能力**：`RUNTIME` 支持 `cpu-only`、`cuda`、`vulkan`、`cuda-vulkan`（CLI/Web UI 在 macOS 另支持候选 `metal`），智能裁剪开关（`-DSMART_CROP=ON`、`-DSMART_CROP_CUDA=ON`、`-DSMART_CROP_CUTLASS=ON`、`-DSMART_CROP_VULKAN=ON`）可按平台能力独立组合；未显式传入 `VCPKG_INSTALLED_DIR` 时，脚本自动匹配 `smart-crop-cutlass`、`smart-crop` 或基础依赖树。
- **归档布局**：Windows 生成 `.zip`，Linux/macOS 生成保留权限与符号链接的 `.tar.gz`，均附带 `.sha256`、`BUILD_INFO.txt`、契约、许可证与 `cmake/ReleaseDocumentation.cmake` 列出的用户文档。

### CLI / Web UI 归档

#### 1. 基础 CPU 归档（全平台）

```sh
cmake -DMODE=Prepare -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cpu-only -P cmake/Release.cmake
```

#### 2. macOS ARM64 正式归档（CPU + 智能裁剪）

```sh
cmake -DMODE=Models -P cmake/PrepareRelease.cmake
cmake -DMODE=Prepare -DSMART_CROP=ON -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -DSMART_CROP=ON -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cpu-only -DSMART_CROP=ON -P cmake/Release.cmake
```

#### 3. Windows x64 / Linux x64 GPU 归档（以 CUDA + Vulkan + 双后端智能裁剪为例）

如需只打单后端（例如 `-DRUNTIME=vulkan -DSMART_CROP_VULKAN=ON` 或 `-DRUNTIME=cuda -DSMART_CROP_CUTLASS=ON`），只需省略不需要的准备模式与开关即可。

**Windows x64（PowerShell，实机验收）**：

```powershell
foreach ($mode in 'CUDA', 'Vulkan', 'SmartCropVulkan', 'Models', 'SmartCropVulkanModels') {
    cmake "-DMODE=$mode" -P cmake/PrepareRelease.cmake
    if ($LASTEXITCODE -ne 0) { throw "Preparation failed: $mode" }
}
$env:MOSAICRAFT_CUDA_SDK = (Resolve-Path build/tools/cuda-13.5).Path
$env:CUDAToolkit_ROOT = $env:MOSAICRAFT_CUDA_SDK
$env:MOSAICRAFT_VULKAN_INCLUDE = (Resolve-Path build/tools/vulkan/Vulkan-Headers/include).Path
$env:MOSAICRAFT_GLSLANG = (Resolve-Path build/tools/vulkan/glslang/bin/glslang.exe).Path
$ncnnConfig = Get-ChildItem build/tools/smart-crop-vulkan/sdk-windows -Recurse -Filter ncnnConfig.cmake |
    Where-Object { $_.DirectoryName -like '*\x64\*' }
$env:MOSAICRAFT_NCNN_DIR = $ncnnConfig.DirectoryName
$env:MOSAICRAFT_NCNN_LICENSE = (Resolve-Path build/tools/smart-crop-vulkan/ncnn-LICENSE.txt).Path

cmake -DMODE=Prepare -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cuda-vulkan -DSMART_CROP=ON -DSMART_CROP_CUDA=ON `
  -DSMART_CROP_CUTLASS=ON -DSMART_CROP_VULKAN=ON -DCUDA_VALIDATION=Required `
  -P cmake/Release.cmake
```

**Linux x64（POSIX Shell）**：

```sh
set -e
for mode in CUDA Vulkan SmartCropVulkan Models SmartCropVulkanModels; do
  cmake "-DMODE=$mode" -P cmake/PrepareRelease.cmake
done
export MOSAICRAFT_CUDA_SDK="$(pwd)/build/tools/cuda-13.5"
export CUDAToolkit_ROOT="$MOSAICRAFT_CUDA_SDK"
export MOSAICRAFT_VULKAN_INCLUDE="$(pwd)/build/tools/vulkan/Vulkan-Headers/include"
export MOSAICRAFT_GLSLANG="$(command -v glslangValidator)"
export MOSAICRAFT_NCNN_DIR="$(dirname "$(find build/tools/smart-crop-vulkan/sdk-linux -name ncnnConfig.cmake | head -n 1)")"
export MOSAICRAFT_NCNN_LICENSE="$(pwd)/build/tools/smart-crop-vulkan/ncnn-LICENSE.txt"

cmake -DMODE=Prepare -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
# 无 GPU 机器追加 -DCUDA_VALIDATION=BuildOnly -DALLOW_UNVALIDATED_LINUX_CUDA=ON
cmake -DRUNTIME=cuda-vulkan -DSMART_CROP=ON -DSMART_CROP_CUDA=ON \
  -DSMART_CROP_CUTLASS=ON -DSMART_CROP_VULKAN=ON -DCUDA_VALIDATION=Required \
  -P cmake/Release.cmake
```

产物默认输出至 `build/archives/`。CUDA 打包会核对七架构及七种 PTX 并执行 CTest、Web UI/API 与解包验收；传入 `-DSMART_CROP_FIXTURE_ROOT=<目录>` 可额外用锁定标注正例验收主脸覆盖。[CUDA 配置与验收](https://www.google.com/search?q=cuda.md) · [发布附件](https://www.google.com/search?q=releasing.md%23%E5%8F%91%E5%B8%83%E9%99%84%E4%BB%B6) · [标注验收](https://www.google.com/search?q=releasing.md%23%E4%BD%BF%E7%94%A8%E5%8E%9F%E7%94%9F%E9%AA%8C%E5%8C%85%E5%99%A8)

### Qt 桌面发布包

| 平台 | 正式归档后缀 | 解压后启动路径 |
| --- | --- | --- |
| Windows x64 | `_windows-x64_qt_cuda-vulkan.zip` | `bin/MosaicraftDesktop.exe`（同前缀离线安装器 `_setup.exe`） |
| Linux x64 | `_linux-x64_qt_cuda-vulkan.tar.gz` | `./bin/MosaicraftDesktop` |
| macOS ARM64 | `_macos-arm64_qt.tar.gz` | `MosaicraftDesktop.app` |

- **运行基线与便携模式**：归档含锁定 Qt 运行库、插件、Qt Image Formats 与配套 CLI。Windows/Linux GPU 包还内置真人和动漫智能裁剪模型，建库的推理设备按构建能力提供自动、CPU、CUDA、Vulkan 或 CUDA + Vulkan。Windows 基线为 Windows 10 22H2；Linux 在 Ubuntu 24.04 构建；macOS `.app` 使用 ad-hoc 签名。Windows 便携 ZIP 中的 `bin/mosaicraft-portable.flag` 会启用本地配置，首次启动复制用户目录已有配置至 `bin/mosaicraft.ini` 与 `bin/libraries.json`，升级时保留这两个文件并确保 `bin/` 可写。
- **后端组合**：正式桌面 GPU 包默认 `-DRUNTIME=cuda-vulkan`。如需定制单后端或双后端智能裁剪桌面包，可传入 `-DRUNTIME=cuda|vulkan|cuda-vulkan` 与 `-DSMART_CROP_VULKAN=ON`，并按准备步骤提供 `MOSAICRAFT_NCNN_DIR` / `MOSAICRAFT_NCNN_LICENSE`。特征提取和匹配的自动模式使用可用的 GPU 后端并回退到 CPU。

使用已准备的 vcpkg 依赖，按 Qt 锁下载 SDK，再运行桌面打包。macOS ARM64 Qt 默认启用 CPU 智能裁剪。为 macOS 归档准备依赖时，给 `Prepare` 和 `Install` 传 `-DSMART_CROP=ON`，并运行 `cmake -DMODE=Models -P cmake/PrepareRelease.cmake`。模型随 `.app` 一起签名，macOS 归档校验会用真人和动漫模型各执行一次 Qt 建库。

#### 1. CPU 桌面归档（如 macOS ARM64）

```sh
cmake -DMODE=Qt -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cpu-only -P cmake/ReleaseDesktop.cmake
```

#### 2. Windows x64 GPU 桌面归档与正式离线安装器

Windows/Linux GPU 归档先准备 `MODE=CUDA`、`MODE=Vulkan`、`MODE=Models`、`MODE=SmartCropVulkan` 和 `MODE=SmartCropVulkanModels`。按上节设置 SDK 路径，为 `Prepare` 和 `Install` 传 `-DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON`，再使用 `-DRUNTIME=cuda-vulkan -DGPU_VALIDATION=Required` 打包。需要单后端时改用 `-DRUNTIME=cuda` 或 `-DRUNTIME=vulkan`，并省略不需要的准备步骤。Linux 还需图形库、`xvfb` 与 `xauth`。无 GPU 环境用 `-DGPU_VALIDATION=BuildOnly`，Windows 产物带 `_candidate`，Linux 记录设备实测 `not-run`。

```powershell
foreach ($mode in 'CUDA', 'Vulkan', 'Models', 'Qt', 'QtIfw') {
    cmake "-DMODE=$mode" -P cmake/PrepareRelease.cmake
    if ($LASTEXITCODE -ne 0) { throw "Preparation failed: $mode" }
}
$env:MOSAICRAFT_CUDA_SDK = (Resolve-Path build/tools/cuda-13.5).Path
$env:CUDAToolkit_ROOT = $env:MOSAICRAFT_CUDA_SDK
$env:MOSAICRAFT_VULKAN_INCLUDE = (Resolve-Path build/tools/vulkan/Vulkan-Headers/include).Path
$env:MOSAICRAFT_GLSLANG = (Resolve-Path build/tools/vulkan/glslang/bin/glslang.exe).Path
$qtIfwBin = (Get-ChildItem build/tools -Recurse -Filter binarycreator.exe | Select-Object -First 1).DirectoryName

cmake -DMODE=Prepare -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cuda-vulkan -DGPU_VALIDATION=Required `
  "-DQT_IFW_BIN_DIR=$qtIfwBin" -P cmake/ReleaseDesktop.cmake
```

生成正式 Windows GPU 安装器时，`MODE=QtIfw` 会启用离线安装器，Web UI 和智能裁剪模型作为可选组件。归档和安装器默认输出到 `build/archives-qt/`，均生成 `.sha256`。

- **Linux x64**：在装齐图形库、`xvfb` 与 `xauth` 的 Ubuntu 24.04 环境执行相同步骤（不含 `QtIfw`）。
- **无 GPU 环境**：改用 `-DGPU_VALIDATION=BuildOnly`（Windows 产物带 `_candidate`，Linux 记录 `not-run`）。归档与安装器默认输出至 `build/archives-qt/`。
- **复查桌面归档**：
  ```sh
  cmake -DARCHIVE=<桌面归档路径> -DEXPECTED_SHA256=<摘要> -DEXPECTED_COMMIT=<提交哈希> \
    -DRUN_SMOKE=ON -DREQUIRE_GPU=ON -P cmake/VerifyDesktopPackage.cmake
  ```
  分发时保留包内 Qt 许可证及源码来源说明。

---

**下一步**：本地复现 CI 回归见 [3. CLI 与 CI 自动化](automation.md)，正式发版见 [4. 发布流程](releasing.md)。
