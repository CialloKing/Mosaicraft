# 4. 发布流程

发版按以下六步单向推进：

`① 更新版本并推送标签 → ② 获取云端附件 → ③ Windows 实机补打正式 GPU 包 → ④ 校验附件集与单包验收 → ⑤ 发布 GitHub Release → ⑥ 发布后在线复核`

打包底层复用 [2. 构建、打包和安装流程](https://www.google.com/search?q=packaging.md%23cmake-%E5%8F%91%E5%B8%83%E5%85%A5%E5%8F%A3) 的 CMake 入口，GitHub Actions 负责多平台构建、验包与上传产物，维护者负责实机验收与正式发布。

## 第 1 步：更新版本并推送标签

1. 更新 `contracts.json` 中的 `softwareVersion`，并在 [版本记录](https://www.google.com/search?q=..%2F..%2Farchive%2Fhistory%2Freleases.md) 中新增 `## vX.Y.Z` 标题与变更摘要（涉及接口或格式变更时同步契约、用户指南与 API 参考）。
2. 确认主分支 CI、[文档检查](https://www.google.com/search?q=..%2F..%2FSTRUCTURE.md%23%E6%A3%80%E6%9F%A5%E4%B8%8E%E6%89%93%E5%8C%85) 及变更涉及的回归均已通过。
3. 提交后确保工作区干净，创建附注标签并推送（自动触发 `Native packages` 工作流）：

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

## 第 2 步：获取云端构建附件

等待该标签触发的 `Native packages` 完成后，下载汇总产物 `verified-release-set`。

### 发布附件

`cmake/release-packages.json` 定义了正式发布所需的 **6 个归档 + 1 个 Windows 离线安装器**：

| 平台 | CLI / Web UI 归档 | Qt 桌面归档与安装器 | 云端产物状态 |
| --- | --- | --- | --- |
| Windows x64 | `_windows-x64_cuda-vulkan-smart-crop.zip` | `_windows-x64_qt_cuda-vulkan.zip`、`_windows-x64_qt_cuda-vulkan_setup.exe` | 带 `_candidate`，**需在第 3 步用实机正式包替换** |
| Linux x64 | `_linux-x64_cuda-vulkan-smart-crop.tar.gz` | `_linux-x64_qt_cuda-vulkan.tar.gz` | 直接采用；云端无 GPU，记录 `GpuValidation: not-run` |
| macOS ARM64 | `_macos-arm64_cpu-only-smart-crop.tar.gz` | `_macos-arm64_qt.tar.gz` | 直接采用；原生 GPU 状态为 `not-applicable` |

> **GPU 验证状态口径**（同步写入 Release 说明）：Linux 原生包使用 `CUDA_VALIDATION=BuildOnly` + `ALLOW_UNVALIDATED_LINUX_CUDA=ON`，桌面包使用 `GPU_VALIDATION=BuildOnly`，均完成构建、解包与 CPU 路径验证并在 `BUILD_INFO.txt` 记为 `GpuValidation: not-run`；Windows 实机正式包记为 `passed` 及实际设备/驱动/运行时字段（详见 [CUDA 配置与验收](https://www.google.com/search?q=cuda.md)）；macOS 记为 `not-applicable`。

## 第 3 步：在 Windows x64 实机生成正式 GPU 产物

在有 NVIDIA CUDA 与 Vulkan 驱动的 Windows x64 实机检出同一 `$tag` 提交，按 [2. 构建、打包和安装流程](https://www.google.com/search?q=packaging.md%23cmake-%E5%8F%91%E5%B8%83%E5%85%A5%E5%8F%A3) 准备 SDK、模型与 `smart-crop-cutlass` 依赖树后，依次生成正式包：

```powershell
# 1. 正式 CLI / Web UI 归档（输出至 build/archives/）
cmake -DRUNTIME=cuda-vulkan -DSMART_CROP=ON -DSMART_CROP_CUDA=ON `
  -DSMART_CROP_CUTLASS=ON -DSMART_CROP_VULKAN=ON -DCUDA_VALIDATION=Required `
  -P cmake/Release.cmake

# 2. 正式 Qt 桌面归档与离线安装器（输出至 build/archives-qt/；$qtIfwBin 见 Qt 桌面发布包）
cmake -DRUNTIME=cuda-vulkan -DGPU_VALIDATION=Required `
  "-DQT_IFW_BIN_DIR=$qtIfwBin" -P cmake/ReleaseDesktop.cmake
```

实机打包自动覆盖显式 CPU / CUDA / Vulkan 的真人与动漫智能裁剪推理、桌面端 CUDA / Vulkan 预览及无 GPU 时的 CPU 回退。

## 第 4 步：校验最终附件集与单包验收

### 4.1 汇总目录并生成 `SHA256SUMS.txt`

将全部 6 个正式归档、Windows 安装器及各自 `.sha256` 放入同一目录（如 `build/final-release`，确认不含 `_candidate`），核对版本、提交与设备验收字段后运行集合校验并生成 `SHA256SUMS.txt`：

```powershell
cmake "-DTAG=$tag" -DREQUIRE_DESKTOP_INSTALLER=ON "-DARCHIVE_DIR=build/final-release" `
  -P cmake/VerifyReleaseSet.cmake
```

- 安装器推出前的历史标签可省略 `-DREQUIRE_DESKTOP_INSTALLER=ON`；核对云端候选集合加 `-DHOSTED=ON`。
- 发布后仅复查附件名称时，执行 `gh release view "$tag" --json assets > build/release-assets.json`，再以 `-DASSETS_FILE=build/release-assets.json` 替代 `ARCHIVE_DIR`。

### 使用原生验包器

先用同标签源码构建平台原生的 `mosaicraft_release_check`（Windows 位于 `build/check-tool/Release/mosaicraft_release_check.exe`，Linux/macOS 位于 `build/check-tool/mosaicraft_release_check`）：

```sh
cmake -S tools/release-check -B build/check-tool -DCMAKE_BUILD_TYPE=Release
cmake --build build/check-tool --config Release
```

替换待验文件路径与可信摘要后执行单包深度验收：

```powershell
$check = (Resolve-Path build/check-tool/Release/mosaicraft_release_check.exe).Path
$commit = git rev-parse "refs/tags/$tag^{commit}"

# CLI / Web UI 归档（覆盖 CLI、Web UI/API、中文与空格路径、模型、依赖与权限）
cmake "-DARCHIVE=$archive" "-DEXPECTED_SHA256=$sha256" "-DEXPECTED_COMMIT=$commit" `
  "-DCHECK_TOOL=$check" -P cmake/VerifyPackage.cmake

# Qt 桌面归档（覆盖目录布局、Qt 库与插件、提交、SHA-256 及 macOS 签名）
cmake "-DARCHIVE=$desktopArchive" "-DEXPECTED_SHA256=$desktopSha256" "-DEXPECTED_COMMIT=$commit" `
  -P cmake/VerifyDesktopPackage.cmake
```

- `VerifyPackage.cmake` 也接受 `ARCHIVE_DIR`（读取唯一归档与 `.sha256`），或传 `TAG` + `ASSET` 通过 `gh` 拉取已发布附件；旧包按历史契约验收。
- **标注正例像素验收**：同提交构建 `mosaicraft_fixture_check`（独立构建在提供 libpng 时加 `-DMOSAICRAFT_BUILD_FIXTURE_CHECK=ON`），验包时传 `SMART_CROP_FIXTURE_ROOT`（默认在验包器同目录查找像素工具，也可用 `SMART_CROP_FIXTURE_CHECK_TOOL` 指定）。[模型锁与发布条件](https://www.google.com/search?q=smart-crop.md%23%E6%A8%A1%E5%9E%8B%E9%94%81%E4%B8%8E%E5%8F%91%E5%B8%83%E6%9D%A1%E4%BB%B6)

## 第 5 步：创建并发布 GitHub Release

在 GitHub 为已推送的 `$tag` 创建 Release 草稿：填写变更摘要、平台与 GPU 实测状态，上传全部正式附件与 `SHA256SUMS.txt`，确认 Qt 归档与 Windows 安装器内的许可证及 Qt 源码获取说明完整后发布。

## 第 6 步：发布后复核与桌面包补发

- **在线复核**：手动运行 `Verify published release` 并填写 `tag`，核对公网下载的归档、安装器与摘要；发布前可传 `artifact_run`（`Native packages` 运行 ID）提前复核云端候选集合。[工作流说明](https://www.google.com/search?q=automation.md%23github-actions)
- **补发双后端桌面归档**：手动运行 `Native packages` 并填写 `desktop_release_tag`（源码与依赖锁取自原标签），Windows 正式包仍在同标签实机验收；核对提交哈希后追加附件并更新 `SHA256SUMS.txt` 与发布说明，保持原标签指向及 [版本记录](https://www.google.com/search?q=..%2F..%2Farchive%2Fhistory%2Freleases.md) 不变。