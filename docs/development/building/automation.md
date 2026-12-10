# 3. CLI 与 CI 自动化

本地开发与 GitHub Actions 共用同一套 CMake 脚本、CTest 用例、依赖锁与原生验包器。日常开发按改动范围选择对应检查，无需每次全量构建全部测试目标。

<a id="scoped-checks"></a>

## 本地复现与按改动范围检查

### 按改动范围选择检查

| 改动范围 | 构建与检查方式 |
| --- | --- |
| 文档、导航与锚点 | 构建 `mosaicraft_release_check`，运行 CTest `documentation_native`（独立入口见 [文档检查](../../STRUCTURE.md#check-and-packaging)） |
| Web 命令转义 | 运行 `node tests/test_command_shell.js`（需 Node.js） |
| 核心 C++ 逻辑 | 按需构建 `mosaicraft_tests`（单项规则）或 `mosaicraft_regression_tests`（跨步骤回归），可用 CTest `-R` 或直接传 doctest `--test-case` 筛选用例 |
| Web UI 启动与接口 | 构建 `mosaicraft_release_check` 与 `MosaicraftWebUI`，运行 CTest `webui_native_smoke` |
| Qt 文案、图标或布局 | 检查差异，按需增量构建 `MosaicraftDesktop` |
| Qt 桌面交互与运行行为 | 构建独立测试目标 `MosaicraftDesktopSmoke`，按分组运行 `desktop_workspace` / `desktop_canvas` / `desktop_library` / `desktop_preview` / `desktop_export`，或用 `-L '^desktop$'` 跑全部 5 组（命令见 [构建和测试](packaging.md#build-and-test)） |
| Windows 安装向导组件 | 参照 `ci.yml` 的 `Test installer component selection` 构建并运行 `SetupWizardTests` |
| CUDA 工具链配置 | 运行对应的 `cuda_architecture_config`、`cuda_toolkit_config` 或 `cuda_build_info_native` |

> 便携图库与便携工程的 Python 集成检查默认关闭，改动对应功能时配置 `-DMOSAICRAFT_PYTHON_TESTS=ON` 后运行相关 CTest。

### 完整本地回归（跨组件改动或发版前）

装齐系统工具链后，在仓库根目录执行以下命令复现当前配置的完整 CTest 与命令转义检查（Windows 用 PowerShell 逐步检查 `$LASTEXITCODE`）：

```sh
set -e
cmake -DBUILD_DIR=build/dev-ci -P cmake/PrepareDevelopment.cmake
cmake --build build/dev-ci --config Release --target mosaicraft_test_targets --parallel 4
ctest --test-dir build/dev-ci -C Release --no-tests=error --output-on-failure
node tests/test_command_shell.js
```

<a id="ci-workflows"></a>

## GitHub Actions

| 工作流 | 触发方式 | 检查与产物 |
| --- | --- | --- |
| `CI`（`ci.yml`） | PR、推送 `main` 按路径筛选作业；手动运行全部 | 通过 `.github/ci_paths.py` 按改动路径选择作业：纯文档改动只跑文档检查；按需运行三平台 CPU CLI/Web UI 构建、命令转义、Windows Qt 客户端与受影响的桌面冒烟分组及安装向导测试 |
| `Portable GPU candidates`（`portable-gpu.yml`） | 改动原生源码、构建输入或相关测试的 PR；手动运行 | Windows/Linux Vulkan 与 macOS Metal 候选包，执行 CTest、冒烟、归档与解包验收 |
| `Native packages`（`packages.yml`） | 推送 `v*` 标签、手动 | 按 `cmake/release-packages.json` 并行生成原生与 Qt 归档并校验摘要（Windows/Linux GPU 桌面包默认启用 CUDA + Vulkan 智能裁剪，macOS 桌面包默认启用 CPU 智能裁剪），上传 `release-native-*`、`release-qt-*` 与 `verified-release-set` |
| `Audit CMake release packages`（`release-migration.yml`） | 手动 | 用 `phase=cpu|portable|cuda` 审计包；`cold` 跳过缓存；`published-tag` 对照已发布附件 |
| `Verify published release`（`verify-release.yml`） | 手动 | 按 `tag` 复核已发布文件；传 `artifact_run` 则下载指定工作流产物重新验包 |

> `Native packages` 的 `desktop_release_tag` 输入用于为既有标签补发双后端 Qt 归档（会自动检测原标签的 `ReleaseDesktop.cmake` 是否支持 CUDA / Vulkan 智能裁剪并按需开启）；分发 Windows GPU 正式包前仍需在同标签完成实机验收（见 [4. 发布流程](releasing.md)）。

## CI 运行环境与依赖缓存

- **Runner 基线**：日常 CPU 作业使用 Windows（VS 2026）、Ubuntu 22.04 与 macOS ARM64。发布归档中，Linux 原生包用 Ubuntu 22.04（glibc 2.35），Qt 桌面包用 Ubuntu 24.04。本地复现 Linux Qt 无头冒烟时，在 [1. 开发环境搭建](environment.md#route-b-linux) 依赖基础上补装：
  ```sh
  sudo apt-get install -y --no-install-recommends xvfb xauth
  ```
- **依赖锁与缓存（`.github/actions/native-dependencies/action.yml`）**：依次执行 `PrepareRelease.cmake` 的 `Lock`（检出锁定 vcpkg 提交）→ `Prepare`（按平台、架构、编译器、SDK、CMake、vcpkg 提交与依赖配置生成指纹，核心源码与版本号变更不失效）→ 恢复缓存 → `Install` 并保存缓存。PR 只读缓存，`main` 与 `v*` 标签可写入；`cache-namespace` 用于隔离冷/热缓存对照。
- **依赖树隔离与路径传递**：普通 CPU 与 CUDA 共用基础依赖树，CPU/Vulkan 智能裁剪与 CUTLASS 智能裁剪使用独立安装树与缓存；`cmake/ports/opencv5` 锁定 OpenCV 5.1.0，自定义 triplet 仅构建 Release 动态库。分步调用 `PrepareRelease.cmake` 时，Actions 通过 `GITHUB_ENV`/`GITHUB_PATH` 传递 SDK 路径；本地开发直接用 `PrepareDevelopment.cmake` 一次注入即可。
