# 2. 构建、打包和安装流程

先完成[开发环境搭建](environment.md)。下面的本地命令沿用示例目录 `build/dev-cpu` 和 `build/dev-desktop`。所有命令从仓库根目录运行。

## 构建和测试

```sh
cmake --build build/dev-cpu --config Release --parallel 4
cmake --build build/dev-cpu --config Release --target mosaicraft_test_targets --parallel 4
ctest --test-dir build/dev-cpu -C Release --no-tests=error --output-on-failure
```

普通配置默认构建 `mosaicraft` 和 `MosaicraftWebUI`。Qt 配置默认构建 `MosaicraftDesktop` 和可独立运行的 `mosaicraft` CLI。桌面端在进程内调用核心库。需同时构建 Web UI 时加 `-DDESKTOP_WEBUI=ON` 运行环境脚本，或直接配置项目选项 `MOSAICRAFT_DESKTOP_WEBUI`。产物位于 `<构建目录>/Release/bin`。macOS 桌面产物为 `MosaicraftDesktop.app`。

`mosaicraft_test_targets` 编译当前配置的测试及产品目标。也可配置 `-DTESTS=ON`，让普通构建同时编译测试。Windows 切换配置用 `--config RelWithDebInfo`，Linux/macOS 的 Ninja 在配置时设 `-DCMAKE_BUILD_TYPE=RelWithDebInfo`。运行 CTest 时传对应的 `-C`。Windows 可用桌面构建目录执行 `ctest --test-dir build/dev-desktop -C Release -R '^desktop_smoke$' --no-tests=error --output-on-failure`，覆盖真实建库、预览、换图、保存、重开和导出。当前 Windows 和 Linux 桌面归档会先单独检查 CLI，再从可执行路径隐藏它并运行 Qt 冒烟。历史归档沿用该版本的 worker 验证流程。

### 清理依赖构建中间文件

构建完成后，可在仓库根目录运行清理脚本。

```sh
cmake -P cmake/CleanDependencies.cmake
```

脚本清理 `build/` 下的 vcpkg 编译树、包暂存、默认下载目录、二进制缓存和依赖构建状态。已安装的库、头文件和 CMake 包配置保留在 `third_party/vcpkg_installed/`，项目产物与 `build/tools/` 中的工具链和 SDK 也会保留。以后安装新依赖时，vcpkg 会重新下载或构建所需文件。

## 源码安装

先构建，再用 `--prefix` 指定安装目录。下面生成一份用于本地验证的 CLI / Web UI 安装树。

```sh
cmake --install build/dev-cpu --config Release --prefix build/install-cpu
```

程序和 Web UI 资源安装到前缀根目录。开启 `MOSAICRAFT_BUNDLE_RUNTIME` 时会一并部署依赖运行库，Linux 需 `patchelf`。从安装目录运行 CLI，Windows 用 `./mosaicraft.exe --version`，Linux/macOS 用 `./mosaicraft --version`。

Windows 桌面版在配置时启用 `DEPLOY_QT` 或 `INSTALLER`，也可更新已配置构建目录。构建用的 Qt 应包含 Image Formats 组件。下列命令将 Qt 运行库、插件、CLI 和桌面程序安装到当前用户目录，并注册 `.mscproj` 的文件关联。

```powershell
cmake -S . -B build/dev-desktop -DMOSAICRAFT_DEPLOY_QT=ON
cmake --build build/dev-desktop --config Release --parallel 4
$installDir = "$env:LOCALAPPDATA/Programs/Mosaicraft"
cmake --install build/dev-desktop --config Release --prefix "$installDir"
& "$installDir/MosaicraftDesktop.exe"
```

手动删除该安装目录前，运行其中的 `MosaicraftDesktop.exe --unregister-project-file` 清理文件关联。临时检查 Windows 安装树时可设置 `MOSAICRAFT_STAGE_INSTALL=1`，让安装步骤跳过关联登记。Linux 和 macOS 可按[桌面归档](#qt-桌面发布包)生成包含 Qt 和相邻 CLI 的可搬移目录。

## Windows 本地离线安装器

配置环境时传 `-DINSTALLER=ON`，脚本会启用 Qt 部署并准备锁定的 Qt Installer Framework。自装工具时同时传 `"-DQT_IFW_BIN_DIR=C:/Qt/Tools/QtInstallerFramework/4.11/bin"`。若已有构建目录，也可直接设置 `MOSAICRAFT_DEPLOY_QT=ON` 与 `MOSAICRAFT_QT_IFW_BIN_DIR`。

```powershell
cmake --build build/dev-desktop --config Release --target mosaicraft_desktop_installer --parallel 4
```

产物为 `build/dev-desktop/Mosaicraft_v<版本>_desktop_setup.exe` 和同名 `.sha256`。加 `-DDESKTOP_WEBUI=ON` 或 `-DSMART_CROP=ON` 配置后，安装向导会提供相应可选组件。此智能裁剪配置使用 CPU 推理。安装器包含维护工具和本地组件，可离线安装、覆盖升级及卸载。“快速安装”沿用上次安装范围、位置、快捷方式和组件选择。 [Qt 离线安装器](https://doc.qt.io/qtinstallerframework/ifw-offline-installers.html)

## CMake 发布入口

`Release.cmake` 与 `ReleaseDesktop.cmake` 在干净的 Git 检出上构建和验包。可用 `BUILD_DIR` 和 `OUTPUT_DIR` 为每种归档指定独立目录。CPack 生成原生归档，Qt 脚本部署归档与可选 Windows 安装器。 [CLI 与 CI 自动化](automation.md) · [发布流程](releasing.md)

### CLI / Web UI 归档

基础 CPU 归档可用于复查构建与验包入口。三条命令采用[开发环境的 vcpkg 选择规则](environment.md#自行安装编译器qt-和-cuda)。使用默认检出目录时，`Prepare` 会在缺少检出时自动取得锁定版本。

```sh
cmake -DMODE=Prepare -P cmake/PrepareRelease.cmake
cmake -DMODE=Install -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cpu-only -P cmake/Release.cmake
```

正式智能裁剪归档另加模型和 DNN。macOS ARM64 在 `Prepare`、`Install` 加 `-DSMART_CROP=ON`，运行 `MODE=Models`，再用 `-DRUNTIME=cpu-only -DSMART_CROP=ON -DVCPKG_INSTALLED_DIR=third_party/vcpkg_installed/smart-crop` 打包。

Windows/Linux x64 的正式包需要 CUDA、Vulkan 和双后端智能裁剪。下面以 Windows 实机为例。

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
  "-DVCPKG_INSTALLED_DIR=third_party/vcpkg_installed/smart-crop-cutlass" -P cmake/Release.cmake
```

在 Linux 上为相同的准备模式和打包参数使用 POSIX Shell，`MOSAICRAFT_GLSLANG` 指向系统的 `glslangValidator`，ncnn 配置与许可路径以脚本输出为准。Windows 和 Linux 的无 GPU 构建选项见[发布附件](releasing.md#发布附件)。传 `SMART_CROP_FIXTURE_ROOT` 可用项目锁定的标注正例验收主脸覆盖。

产物及每个归档的 `.sha256` 默认进入 `build/archives/`。Windows 使用 ZIP，Linux 和 macOS 使用保留执行权限与符号链接的 tar.gz。归档包括 `BUILD_INFO.txt`、契约、许可证、README，以及 `cmake/ReleaseDocumentation.cmake` 列出的用户指南和参考文档。所附页面之间沿用相对链接，仓库文档和历史数据可通过固定到发布提交的链接查阅。原生 GPU 打包核对七个 CUDA 原生编译目标及对应 PTX，部署运行库后运行 CTest、Web UI/API 和独立解包验收。 [CUDA 架构与运行库](cuda.md) · [标注验收](releasing.md#使用原生验包器)

## Qt 桌面发布包

| 平台 | 归档后缀 | 解压后的启动路径 |
| --- | --- | --- |
| Windows x64 | `_windows-x64_qt_cuda-vulkan.zip` | `bin/MosaicraftDesktop.exe`，也可运行同前缀的 `_setup.exe` |
| Linux x64 | `_linux-x64_qt_cuda-vulkan.tar.gz` | `./bin/MosaicraftDesktop` |
| macOS ARM64 | `_macos-arm64_qt.tar.gz` | `MosaicraftDesktop.app` |

归档含锁定 Qt 运行库、插件、Qt Image Formats 和配套 CLI。Windows/Linux GPU 包还内置真人和动漫智能裁剪模型，建库的推理设备可选自动、CPU 或 CUDA。特征提取和匹配的自动模式使用 CUDA → CPU，Vulkan 可在通用设置中显式选择。Windows 的运行基线是 Windows 10 22H2，Linux Qt 包在 Ubuntu 24.04 构建并使用系统图形服务和驱动，macOS `.app` 使用 ad-hoc 签名。安装时保留解压后的目录结构。

Windows 便携 ZIP 中的 `bin/mosaicraft-portable.flag` 启用本地配置。首次启动时，程序将 Windows 用户目录中已有的设置和图库列表复制到 `bin/mosaicraft.ini` 和 `bin/libraries.json`。此后便携版只读写本地配置。升级时保留这两个文件，并确保 `bin/` 可写。图库列表继续引用原来的素材位置。安装版继续将配置保存在 Windows 用户目录。

使用已准备的 vcpkg 依赖，按 Qt 锁下载 SDK，再运行桌面打包。macOS ARM64 Qt 默认启用 CPU 智能裁剪。为 macOS 归档准备依赖时，给 `Prepare` 和 `Install` 传 `-DSMART_CROP=ON`，并运行 `cmake -DMODE=Models -P cmake/PrepareRelease.cmake`。模型随 `.app` 一起签名，macOS 归档校验会用真人和动漫模型各执行一次 Qt 建库。

```sh
cmake -DMODE=Qt -P cmake/PrepareRelease.cmake
cmake -DRUNTIME=cpu-only -P cmake/ReleaseDesktop.cmake
```

Windows/Linux GPU 归档先准备 `MODE=CUDA`、`MODE=Vulkan`、`MODE=Models`、`MODE=SmartCropVulkan` 和 `MODE=SmartCropVulkanModels`。按上节设置 SDK 路径，为 `Prepare` 和 `Install` 传 `-DSMART_CROP=ON -DSMART_CROP_CUTLASS=ON`，再使用 `-DRUNTIME=cuda-vulkan -DGPU_VALIDATION=Required` 打包。GPU 归档默认编入 CUDA 和 Vulkan 智能裁剪，可用 `-DSMART_CROP_VULKAN=OFF` 关闭 Vulkan 智能裁剪。Linux 还需图形库、`xvfb` 与 `xauth`。无 GPU 环境用 `-DGPU_VALIDATION=BuildOnly`，Windows 产物带 `_candidate`，Linux 记录设备实测 `not-run`。

生成正式 Windows GPU 安装器时，另准备 `MODE=QtIfw`，再按准备步骤的输出向 `ReleaseDesktop.cmake` 传入 `QT_IFW_BIN_DIR`。Web UI 和智能裁剪模型是安装器的可选组件。需要在 Qt 中使用智能裁剪时，请安装模型组件。归档和安装器默认输出到 `build/archives-qt/`，均生成 `.sha256`。

复查桌面归档时可用 `VerifyDesktopPackage.cmake` 将归档、摘要、提交与实际文件结构对照。Windows/Linux 可加 `-DRUN_SMOKE=ON` 运行解包 GUI，双后端包可再加 `-DREQUIRE_GPU=ON` 验两个 GPU 后端。分发时保留包内 Qt 许可证和源码来源说明。 [发布附件与复核](releasing.md#发布附件)
