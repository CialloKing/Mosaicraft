# 4. 发布流程

发布顺序为确定版本提交、推送标签、收集并验收归档、发布 GitHub Release、复核下载。打包使用[第 2 部分的 CMake 入口](packaging.md#cmake-发布入口)，工作流负责构建、验包和上传 Actions 产物。维护者负责发布 Release。

## 准备版本和标签

更新 `contracts.json` 的 `softwareVersion`，在 `docs/archive/history/releases.md` 加入对应的 `## vX.Y.Z` 标题和摘要。涉及接口或格式变更时，同步相应契约、用户指南和 API 参考。确认主分支 CI、文档检查及变更涉及的回归均已通过。 [文档检查](../../STRUCTURE.md#检查与打包)

提交完成后检查工作区和提交，再由维护者创建并推送标签。以下 PowerShell 示例从版本源读取标签。`Native packages` 会用同一标签构建附件。

```powershell
git status --short --branch
if (git status --porcelain) { throw 'Release requires a clean checkout.' }
git rev-parse HEAD
$version = (Get-Content -Raw contracts.json | ConvertFrom-Json).softwareVersion
$tag = "v$version"
git tag -a $tag -m "Mosaicraft $tag"
if ($LASTEXITCODE -ne 0) { throw "Could not create $tag." }
git push origin "refs/tags/$tag"
```

## 发布附件

从标签触发的 `Native packages` 取得 `verified-release-set`。`cmake/release-packages.json` 定义六个归档，Windows Qt 任务同时生成离线安装器。

| 平台 | CLI / Web UI | Qt 桌面 |
| --- | --- | --- |
| Windows x64 | `_windows-x64_cuda-vulkan-smart-crop.zip` | `_windows-x64_qt_cuda-vulkan.zip`、`_windows-x64_qt_cuda-vulkan_setup.exe` |
| Linux x64 | `_linux-x64_cuda-vulkan-smart-crop.tar.gz` | `_linux-x64_qt_cuda-vulkan.tar.gz` |
| macOS ARM64 | `_macos-arm64_cpu-only-smart-crop.tar.gz` | `_macos-arm64_qt.tar.gz` |

Windows 云端的两个 GPU 归档及安装器带 `_candidate`。在有 CUDA 和 Vulkan 驱动的 Windows x64 实机检出同一个标签，通过 `CUDA_VALIDATION=Required` 生成 CLI/Web UI 正式包，再通过 `GPU_VALIDATION=Required` 生成 Qt 正式归档和安装器。发布页使用实机验收的 Windows 产物。智能裁剪验收覆盖显式 CPU、CUDA、Vulkan 的真人和动漫推理，桌面验收覆盖 CUDA/Vulkan 预览和无 GPU 时的 CPU 回退。 [本机打包命令](packaging.md#cmake-发布入口) · [桌面打包](packaging.md#qt-桌面发布包)

Linux 云端原生包使用 `CUDA_VALIDATION=BuildOnly` 和 `ALLOW_UNVALIDATED_LINUX_CUDA=ON`，桌面包使用 `GPU_VALIDATION=BuildOnly`。两者完成构建、解包及 CPU 路径验证，在 `BUILD_INFO.txt` 记录 `GpuValidation: not-run`，发布说明同步记录该状态。Windows 的 `passed` 对应 `BUILD_INFO.txt` 记录的实际设备、驱动和运行时。macOS CPU 包的原生 GPU 状态为 `not-applicable`。历史包沿用对应发布时的附件和证据。 [CUDA 证据字段](cuda.md)

## 校验最终附件集

把六个正式归档、Windows 安装器和各自的 `.sha256` 放进同一个目录，例如 `build/final-release`。核对包内版本、提交、运行时和设备验收字段。随后由 CMake 检查文件名和逐个 SHA-256，并生成 `SHA256SUMS.txt`。安装器推出前的历史标签可省略 `REQUIRE_DESKTOP_INSTALLER`。

```powershell
cmake "-DTAG=$tag" -DREQUIRE_DESKTOP_INSTALLER=ON "-DARCHIVE_DIR=build/final-release" `
  -P cmake/VerifyReleaseSet.cmake
```

核对云端集合时，用实际下载目录和 `-DHOSTED=ON`。发布后复查附件名称时，可在 PowerShell 7 或 POSIX Shell 执行 `gh release view "$tag" --json assets > build/release-assets.json`，再用 `-DASSETS_FILE=build/release-assets.json` 代替 `ARCHIVE_DIR`。

### 使用原生验包器

先用同标签源码构建平台原生的 `mosaicraft_release_check`，再测试待发布包的 CLI、Web UI/API、中文和空格路径、模型、依赖及权限。Qt 包另用 `VerifyDesktopPackage.cmake`，检查目录布局、Qt 库和插件、提交、SHA-256 以及 macOS 签名。

```sh
cmake -S tools/release-check -B build/check-tool -DCMAKE_BUILD_TYPE=Release
cmake --build build/check-tool --config Release
```

Windows 的验包工具通常位于 `build/check-tool/Release/mosaicraft_release_check.exe`。替换下例变量为待验归档的完整路径、可信 SHA-256 和标签提交。Linux/macOS 使用相同 CMake 参数，工具通常位于 `build/check-tool/mosaicraft_release_check`。

```powershell
$check = (Resolve-Path build/check-tool/Release/mosaicraft_release_check.exe).Path
$commit = git rev-parse "refs/tags/$tag^{commit}"
cmake "-DARCHIVE=$archive" "-DEXPECTED_SHA256=$sha256" "-DEXPECTED_COMMIT=$commit" `
  "-DCHECK_TOOL=$check" -P cmake/VerifyPackage.cmake
cmake "-DARCHIVE=$desktopArchive" "-DEXPECTED_SHA256=$desktopSha256" "-DEXPECTED_COMMIT=$commit" `
  -P cmake/VerifyDesktopPackage.cmake
```

`VerifyPackage.cmake` 也接受 `ARCHIVE_DIR`，从目录读取唯一归档和 `.sha256`。用 `TAG` 和 `ASSET` 可让脚本通过 `gh` 获取已发布的附件与提交。引入 `contracts.json` 之前的旧包由验包器按历史 CLI/API 契约检查。

需用标注正例验包时，在同提交构建 `mosaicraft_fixture_check`。独立构建可在提供 libpng 时加 `-DMOSAICRAFT_BUILD_FIXTURE_CHECK=ON`。验包时传 `SMART_CROP_FIXTURE_ROOT`，像素检查工具默认从验包器旁查找，也可用 `SMART_CROP_FIXTURE_CHECK_TOOL` 指定。普通包验收用生成的测试图测推理设备和输出尺寸。 [模型锁与发布条件](smart-crop.md#模型锁与发布条件)

## 发布与复核

在 GitHub 为已推送的标签创建 Release 草稿，填写版本变更、平台和 GPU 实测状态，附上全部正式附件与 `SHA256SUMS.txt`。检查 Windows 安装器和 Qt 归档的许可证及对应 Qt 源码获取方式，然后发布。

发布后，手动运行 `Verify published release` 并填写 `tag`，核对实际下载的归档、Windows 安装器及摘要。发布前也可填 `artifact_run`（`Native packages` 的运行 ID），让同一流程独立验证云端候选集合。 [工作流说明](automation.md#github-actions)

为既有 Release 补发双后端桌面归档时，手动运行 `Native packages` 并填写 `desktop_release_tag`。产品源码和依赖锁取自原标签。核对两个归档的提交后追加附件并更新摘要和发布说明，Windows 正式归档仍需同标签的实机验收。保留原标签指向及版本历史。 [版本记录](../../archive/history/releases.md)
