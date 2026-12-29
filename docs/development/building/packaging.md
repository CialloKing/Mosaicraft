# 2. 构建、打包和安装流程

完成 [1. 开发环境搭建](environment.md) 后，你已拥有配置好的构建目录（下文沿用 `build/dev-cpu` 和 `build/dev-desktop`）。本文前半部分覆盖**日常开发构建、测试与本地安装**，后半部分覆盖**正式发布级归档与安装包制作**。所有命令均在仓库根目录执行。

<a id="build-and-test"></a>

## 构建和测试

```sh
# 1. 编译产品目标
cmake --build build/dev-cpu --config Release --parallel

# 2. 编译当前配置对应的全部测试及产品目标（或按需只编指定测试目标）
cmake --build build/dev-cpu --config Release --target mosaicraft_test_targets --parallel

# 3. 运行单元测试
ctest --test-dir build/dev-cpu -C Release --no-tests=error --output-on-failure
```

- **默认产物**：普通配置生成 `mosaicraft`（CLI）与 `MosaicraftWebUI`；桌面配置（`-DDESKTOP=ON`）生成进程内调用核心库的 `MosaicraftDesktop` 与独立 `mosaicraft` CLI（加 `-DDESKTOP_WEBUI=ON` 可同时构建 Web UI）。产物位于 `<构建目录>/Release/bin`（macOS 桌面端为 `MosaicraftDesktop.app`）。
- **按需筛选测试与构建类型**：日常开发不必每次全编 `mosaicraft_test_targets`，可按改动范围只构建并运行对应目标（详见 [按改动范围检查](automation.md#scoped-checks)）。核心测试 `mosaicraft_tests`（单项规则）与 `mosaicraft_regression_tests`（跨步骤回归）支持直接执行 `--list-test-cases` 查看名称，并用 `--test-case='<用例名>'` 筛选运行；配置时加 `-DTESTS=ON` 可让普通 `cmake --build` 自动编测试。切换到 `RelWithDebInfo` 时，Windows 传 `--config RelWithDebInfo` / `-C RelWithDebInfo`，Linux/macOS（Ninja）在配置时传 `-DCMAKE_BUILD_TYPE=RelWithDebInfo`。
- **Qt 桌面端冒烟测试**：测试代码已拆分至独立目标 `MosaicraftDesktopSmoke`（不随客户端发布），按功能分为 5 个 CTest 组（`desktop_workspace`、`desktop_canvas`、`desktop_library`、`desktop_preview`、`desktop_export`，均带 `desktop` 标签）：
  ```powershell
  # 1. 显式构建桌面冒烟测试目标
  cmake --build build/dev-desktop --config Release --target MosaicraftDesktopSmoke --parallel

  # 2. 运行全部 6 组桌面测试（或改为 -R '^desktop_workspace$' 等只跑受影响的分组）
  ctest --test-dir build/dev-desktop -C Release -L '^desktop$' --no-tests=error --output-on-failure
  ```
  仅调整文案、图标或布局时只需增量构建 `MosaicraftDesktop`。桌面归档交互验收会先验证发布客户端启动，再由包外 `MosaicraftDesktopSmoke` 执行 `--smoke-test` 覆盖六组交互（历史归档沿用对应版本的 worker 流程）。

<a id="local-windows-installer"></a>

## 构建 Windows 本地离线安装器

面向本地开发打包 `.exe` 安装向导（不要求干净的 Git 工作区；正式发布级安装包见下方 [Qt 桌面发布包](#qt-desktop-packages)）。

配置时须启用 `-DINSTALLER=ON`（会自动启用 `DESKTOP` 与 `DEPLOY_QT`，无需重复传入）；开启 `-DDESKTOP_WEBUI=ON` 或智能裁剪开关后，安装向导会提供对应可选组件。[Windows 离线安装器配置](environment.md#windows-installer-config)

构建命令
```powershell
cmake --build build/dev-desktop --config Release --target mosaicraft_desktop_installer --parallel
```

产物为 `build/dev-desktop/Mosaicraft_v<版本>_desktop_setup.exe` 及同名 `.sha256`，支持离线安装、覆盖升级与卸载。[Qt 离线安装器说明](https://doc.qt.io/qtinstallerframework/ifw-offline-installers.html)

## 本地源码安装

### CLI / Web UI 本地安装

```sh
cmake --install build/dev-cpu --config Release --prefix build/install-cpu
```

程序与 Web UI 资源安装到 `--prefix` 根目录；开启 `MOSAICRAFT_BUNDLE_RUNTIME` 时一并部署依赖运行库（Linux 需 `patchelf`）。运行 `./mosaicraft.exe --version`（Windows）或 `./mosaicraft --version`（Linux/macOS）即可验证。

### Windows 桌面端本地安装

Windows 桌面版需在配置时开启 `DEPLOY_QT` 或 `INSTALLER`（Qt 须含 **Qt Image Formats**），也可对已有构建目录追加 `MOSAICRAFT_DEPLOY_QT=ON`。以下命令将 Qt 运行库、插件、CLI 与桌面程序安装到用户目录并注册 `.mscproj` 文件关联：

```powershell
cmake -S . -B build/dev-desktop -DMOSAICRAFT_DEPLOY_QT=ON
cmake --build build/dev-desktop --config Release --parallel
$installDir = "$env:LOCALAPPDATA/Programs/Mosaicraft"
cmake --install build/dev-desktop --config Release --prefix "$installDir"
& "$installDir/MosaicraftDesktop.exe"
```

- 手动删除安装目录前，先执行 `"$installDir/MosaicraftDesktop.exe" --unregister-project-file` 清理关联；仅临时检查安装树时可设 `MOSAICRAFT_STAGE_INSTALL=1` 跳过关联注册。Linux / macOS 的可搬移桌面目录按下方[Qt 桌面发布包](#qt-desktop-packages)生成。

<a id="deduplicate-dependencies"></a>

## 共享重复的依赖文件

本地新增或升级 vcpkg 包后会自动去重。已有安装可在构建结束后手动执行，需要 Python 3.8+ 和支持硬链接的文件系统。

```sh
# 预览可共享的文件数量和字节数
cmake -DDRY_RUN=ON -P cmake/DeduplicateDependencies.cmake
# 共享相同内容，保留原路径
cmake -P cmake/DeduplicateDependencies.cmake
```

工具只处理 `third_party/vcpkg_installed/` 中安装清单列出的普通文件，先比对 SHA-256，再逐字节确认。各配置保留独立的安装记录和不同版本的文件。符号链接、目录联接及已有外部硬链接的文件会跳过。按路径累加文件大小仍会重复计数。

**不要直接编辑已安装的依赖文件**，原地写入会影响所有共享该文件的路径。需要修改时请更新对应的 vcpkg port 并重新安装。传入 `-DDEDUPLICATE_DEPENDENCIES=OFF` 可以关闭本次依赖准备的自动去重。

## 清理依赖构建中间文件

```sh
cmake -P cmake/CleanDependencies.cmake
```

脚本清理 `build/` 下的 vcpkg 编译树、包暂存、下载目录、二进制缓存与构建状态，以及仓库内 `.q/` 下带有项目标记的 Qt 编译目录。它会保留仓库外的临时目录、`third_party/vcpkg_installed/` 中的已安装库、`build/tools/` 中的工具链与 SDK 及项目构建产物。

---

<a id="cmake-release-entry"></a>

## CMake 发布入口

> 面向**正式归档制作与发版验证**。`cmake/Release.cmake`（CLI / Web UI）与 `cmake/ReleaseDesktop.cmake`（Qt 桌面端）要求在干净的 Git 检出上运行，自动完成构建、运行库部署、归档打包、`.sha256` 生成与解包验收。可用 `-DBUILD_DIR` 和 `-DOUTPUT_DIR` 隔离目录。

- **自由组合能力**：`RUNTIME` 支持 `cpu-only`、`cuda`、`vulkan`、`cuda-vulkan`（CLI/Web UI 在 macOS 另支持候选 `metal`），智能裁剪开关（`-DSMART_CROP=ON`、`-DSMART_CROP_CPU=ON/OFF`、`-DSMART_CROP_CUDA=ON/OFF`、`-DSMART_CROP_CUTLASS=ON`、`-DSMART_CROP_VULKAN=ON/OFF`）可按平台能力组合；未显式传入 `VCPKG_INSTALLED_DIR` 时，脚本自动匹配 `smart-crop-cutlass`、`smart-crop` 或基础依赖树。
- **归档布局**：Windows 生成 `.zip`，Linux/macOS 生成保留权限与符号链接的 `.tar.gz`，均附带 `.sha256`、`BUILD_INFO.txt`、契约、许可证以及 `cmake/release/ReleaseDocumentation.cmake` 列出的用户文档与中英文 `README`。

### CLI / Web UI 归档

#### 1. 基础 CPU 归档（全平台）

```sh
cmake -DMODE=Prepare -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cpu-only -P cmake/Release.cmake
```

<a id="macos-native-package"></a>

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

产物默认输出至 `build/archives/`。CUDA 打包会核对七架构及七种 PTX 并执行 CTest、Web UI/API 与解包验收；传入 `-DSMART_CROP_FIXTURE_ROOT=<目录>` 可额外用锁定标注正例验收主脸覆盖。[CUDA 配置与验收](cuda.md) · [发布附件](releasing.md#release-assets) · [标注验收](releasing.md#native-package-verifier)

<a id="qt-desktop-packages"></a>

### Qt 桌面发布包

准备和安装依赖时都要加 `-DDESKTOP=ON`。正式桌面包支持 Qt 6.12.1 及以上的 Qt 6。构建时选用的 Qt、归档中的 `QtVersion` 和各 Qt 模块的 SPDX 版本必须一致。仅 Windows 离线安装器需要单独准备 Qt Installer Framework。

| 平台 | 正式归档后缀 | 解压后启动路径 |
| --- | --- | --- |
| Windows x64 | `_windows-x64_qt_cuda-vulkan.zip` | `bin/MosaicraftDesktop.exe`（同前缀离线安装器 `_setup.exe`） |
| Linux x64 | `_linux-x64_qt_cuda-vulkan.tar.gz` | `./bin/MosaicraftDesktop` |
| macOS ARM64（按需提供） | `_macos-arm64_qt.tar.gz` | `MosaicraftDesktop.app` |

- **运行基线与便携模式**：归档含配套 Qt 运行库、插件、Qt Image Formats 与配套 CLI。Windows/Linux GPU 桌面包默认内置真人和动漫智能裁剪模型（ONNX + Vulkan 转换模型），建库推理设备按构建能力提供自动、CPU、CUDA、Vulkan 或 CUDA + Vulkan；特征提取与匹配的自动模式使用可用 GPU 后端并回退到 CPU。macOS ARM64 桌面包默认启用 CPU 智能裁剪，模型随 `MosaicraftDesktop.app/Contents/Resources/models/` 一起 ad-hoc 签名。Windows 基线为 Windows 10 22H2，便携 ZIP 中的 `bin/mosaicraft-portable.flag` 启用本地配置（首次启动复制用户目录已有配置至 `bin/mosaicraft.ini` 与 `bin/libraries.json`，升级时保留这两个文件并确保 `bin/` 可写）；Linux 在 Ubuntu 24.04 构建。
- **默认开关与后端组合**：`ReleaseDesktop.cmake` 在 Windows/Linux x64 传入 `-DRUNTIME=cuda-vulkan` 时默认同时启用 `SMART_CROP_CUDA=ON`（CUTLASS）与 `SMART_CROP_VULKAN=ON`（ncnn），写入 `SmartCropCuda`、`SmartCropVulkan`、`SmartCropCudaVulkan` 元数据；在 macOS ARM64 默认启用 `SMART_CROP_CPU=ON` 并写入 `SmartCropCpu`。定制单后端时可传 `-DRUNTIME=cuda` 或 `-DRUNTIME=vulkan`（分别默认联动对应智能裁剪，其中 `SMART_CROP_VULKAN=ON` 要求 `RUNTIME` 含 `vulkan`），显式关闭某项智能裁剪可传 `-DSMART_CROP_CUDA=OFF` / `-DSMART_CROP_VULKAN=OFF` / `-DSMART_CROP_CPU=OFF`（注：启用智能裁剪的正式桌面包受 `cmake/manifests/smart-crop-models.json` 的 `releaseApproval` 范围校验）。

<a id="macos-desktop-package"></a>

#### 1. CPU 桌面归档（macOS ARM64，默认启用 CPU 智能裁剪）

```sh
cmake -DMODE=Models -P cmake/PrepareRelease.cmake
cmake -DMODE=Prepare -DDESKTOP=ON -DSMART_CROP=ON -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -DDESKTOP=ON -DSMART_CROP=ON -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cpu-only -P cmake/ReleaseDesktop.cmake
```

模型随 `.app` 一起签名，macOS 归档校验会使用真人和动漫模型各执行一次 Qt 建库。如仅需不含智能裁剪的纯 CPU 桌面归档（或在 Windows/Linux 打包纯 CPU 桌面端），可省略 `MODE=Models` 与 `-DSMART_CROP=ON`，macOS 上追加 `-DSMART_CROP_CPU=OFF`。

#### 2. Windows x64 / Linux x64 GPU 桌面归档与正式离线安装器

Windows/Linux GPU 桌面归档默认同时启用 CUDA（CUTLASS）与 Vulkan（ncnn）智能裁剪，需先准备 `CUDA`、`Vulkan`、`SmartCropVulkan`、`Models` 与 `SmartCropVulkanModels`（Windows 生成正式离线安装器另加 `QtIfw`，Web UI 与智能裁剪模型作为安装向导可选组件）。定制单后端（`-DRUNTIME=cuda` 或 `-DRUNTIME=vulkan`）或显式关闭某项智能裁剪时，省略不需要的准备步骤与环境变量即可。

**Windows x64（PowerShell，实机验收）**：

```powershell
foreach ($mode in 'CUDA', 'Vulkan', 'SmartCropVulkan', 'Models', 'SmartCropVulkanModels', 'QtIfw') {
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
$qtIfwBin = (Get-ChildItem build/tools -Recurse -Filter binarycreator.exe | Select-Object -First 1).DirectoryName

cmake -DMODE=Prepare -DDESKTOP=ON -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -DDESKTOP=ON -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cuda-vulkan -DGPU_VALIDATION=Required `
  "-DQT_IFW_BIN_DIR=$qtIfwBin" -P cmake/ReleaseDesktop.cmake
```

**Linux x64（Ubuntu 24.04，需已装图形库、`glslang-tools`、`xvfb` 与 `xauth`）**：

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

cmake -DMODE=Prepare -DDESKTOP=ON -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -DDESKTOP=ON -DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON -P cmake/PrepareRelease.cmake
# 无 GPU 环境改为 -DGPU_VALIDATION=BuildOnly
cmake -DRUNTIME=cuda-vulkan -DGPU_VALIDATION=Required -P cmake/ReleaseDesktop.cmake
```

- **无 GPU 环境与输出位置**：改用 `-DGPU_VALIDATION=BuildOnly`（Windows 产物带 `_candidate`，Linux 记录设备实测 `not-run`）。归档和离线安装器默认输出至 `build/archives-qt/`，均生成 `.sha256`。
- **复查桌面归档**：
  ```sh
  cmake -DARCHIVE=<桌面归档路径> -DEXPECTED_SHA256=<摘要> -DEXPECTED_COMMIT=<提交哈希> \
    "-DSMOKE_EXECUTABLE=$smoke_executable" \
    -DRUN_SMOKE=ON -DREQUIRE_GPU=ON -P cmake/VerifyDesktopPackage.cmake
  ```
  其中 `smoke_executable` 取自同次打包的 `<构建目录>/native/Release/bin/MosaicraftDesktopSmoke`（Windows 加 `.exe`；新版 `DesktopSmoke: external` 归档在 `-DRUN_SMOKE=ON` 时必须提供）。验收覆盖目录布局、Qt 库与插件、模型与许可证锁（含 Windows `vcomp140.dll`），以及按 `BUILD_INFO.txt` 启用的智能裁剪后端冒烟；macOS 打包时校验签名并用包外测试程序执行真/动漫建库，单独复查下载包（未传 `SMOKE_EXECUTABLE`）时通过包内 CLI 验证两个模型。分发时保留包内 Qt 许可证及源码来源说明。

---

**下一步**：本地复现 CI 回归见 [3. CLI 与 CI 自动化](automation.md)，正式发版见 [4. 发布流程](releasing.md)。
