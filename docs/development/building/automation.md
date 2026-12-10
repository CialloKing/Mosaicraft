# 3. CLI 与 CI 自动化

本地开发与 GitHub Actions 共用同一套 CMake 脚本、CTest 用例、依赖锁与原生验包器。日常修改按改动范围选择检查项，不要求每次都构建全部测试目标并运行完整 CTest。

## 按改动范围运行检查

先判断改动影响了哪种行为，再选择对应的检查。命令使用已配置的构建目录。

| 改动范围 | 检查项 |
| --- | --- |
| 文档、导航或链接 | 构建 `mosaicraft_release_check`，运行 CTest `documentation_native` |
| Web 命令转义 | 运行 `node tests/test_command_shell.js`（需要 Node.js） |
| 核心 C++ 逻辑 | 单项规则选 `mosaicraft_tests`，跨步骤行为选 `mosaicraft_regression_tests`。只构建对应目标，用 doctest 的 `--test-case` 运行相关用例 |
| Web UI 启动或接口 | 构建 `mosaicraft_release_check` 与 `MosaicraftWebUI`，只运行 `webui_native_smoke` |
| Qt 文案、图标、布局或仅影响显示的初始值 | 检查差异即可。需验证资源、表单生成或编译时，增量构建 `MosaicraftDesktop` |
| Qt 交互或影响运行行为的默认参数 | 显式构建 `MosaicraftDesktopSmoke`，只运行覆盖该行为的 CTest 组。例如工程参数的保存和重开由 `desktop_workspace` 覆盖 |
| Windows 安装向导 | 按 CI 的 `Test installer component selection` 构建并运行 `SetupWizardTests` |
| CUDA 工具链配置 | 只运行与修改项对应的 `cuda_architecture_config`、`cuda_toolkit_config` 或 `cuda_build_info_native` |

Qt 五组分别覆盖工作区和工程设置（`desktop_workspace`）、画布绘制（`desktop_canvas`）、图库管理（`desktop_library`）、预览生成与缓存（`desktop_preview`）、手动换图与导出（`desktop_export`）。跨组修改可在 CTest 的 `-R` 表达式中列出受影响的组。共享测试夹具或分组入口变更时，用 `-L '^desktop$'` 复核五组。[单组 CTest 和核心 doctest 命令](packaging.md#build-and-test)

便携图库和便携工程的 Python 集成检查默认关闭，改动对应功能时可配置 `-DMOSAICRAFT_PYTHON_TESTS=ON` 并运行相关测试。性能基准和研究脚本用于性能优化或研究任务。

## 按需运行当前配置的完整 CTest

跨多个组件的改动、测试基础设施调整，或需要确认当前构建配置的完整 CTest 时，在仓库根目录执行以下命令。Windows 使用 PowerShell 时逐步检查 `$LASTEXITCODE`：

```sh
set -e
cmake -DBUILD_DIR=build/dev-ci -P cmake/PrepareDevelopment.cmake
cmake --build build/dev-ci --config Release --target mosaicraft_test_targets --parallel 4
ctest --test-dir build/dev-ci -C Release --no-tests=error --output-on-failure
node tests/test_command_shell.js
```

文档检查的独立入口见[文档检查](../../STRUCTURE.md#check-and-packaging)，桌面冒烟的命令见[构建和测试](packaging.md#build-and-test)。

<a id="ci-workflows"></a>

## GitHub Actions

| 工作流 | 触发方式 | 检查与产物 |
| --- | --- | --- |
| `CI`（`ci.yml`） | PR 和推送 `main` 时按路径选择作业，手动运行全部 | 纯项目文档改动只检查文档。原生 CLI/Web UI 按需构建三平台 CPU 版。Qt 表单、资源和翻译触发 Windows 客户端构建，桌面逻辑按文件选择冒烟组。命令转义和安装向导各有独立的触发路径 |
| `Portable GPU candidates`（`portable-gpu.yml`） | 改动原生源码、候选包构建输入或相关测试的 PR，或手动运行 | Windows/Linux Vulkan 与 macOS Metal 候选包，执行 CTest、冒烟、归档与解包验收 |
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
