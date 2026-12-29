# 3. CLI 与 CI 自动化

本地开发与 GitHub Actions 共用同一套 CMake 脚本、CTest 用例、依赖锁与原生验包器。日常开发按改动范围选择对应检查，无需每次全量构建全部测试目标。

## CMake 目录

从仓库根目录执行的开发、发布和验包命令保留在 `cmake/` 顶层。常用的 `cmake -P cmake/PrepareDevelopment.cmake`、`cmake -DMODE=Lock -P cmake/PrepareRelease.cmake` 等入口路径不变。

| 目录 | 用途 |
| --- | --- |
| `cmake/generate/` | 生成契约、命令行选项、便携查看器和裁剪资源头文件，嵌入二进制资源 |
| `cmake/cuda/` | CUDA SDK 路径、版本和目标架构校验 |
| `cmake/dependencies/` | vcpkg 环境探测、依赖准备和清单目录解析 |
| `cmake/manifests/` | 记录默认下载的工具链、模型、SDK 和可再分发组件版本与校验值 |
| `cmake/ports/`、`cmake/triplets/` | vcpkg 端口覆盖和平台配置 |
| `cmake/packaging/` | 安装布局、运行库部署和桌面安装器生成 |
| `cmake/release/` | 共用的发布检查、随包文档、智能裁剪发布条件和发布矩阵 |
| `cmake/verification/` | 归档对比、运行库校验、进程审计和桌面 GPU 冒烟检查 |

为旧版本补发桌面包时，`SOURCE_DIR` 指向要构建的源码。脚本优先从该版本的 `cmake/manifests/` 读取清单。旧标签没有这个目录时，仍从该标签的 `cmake/` 根目录读取。修改这些路径后可运行 CTest `manifest_paths` 检查两种布局。

## 开发脚本

| 目录 | 用途 |
| --- | --- |
| `scripts/benchmarks/native/` | C++ 和 CUDA 性能采样程序。构建目标仍由根工程提供，默认构建会跳过这些目标 |
| `scripts/benchmarks/python/` | 命令行、建库、渲染、预览和后端对比，以及缓存轨迹回放 |
| `scripts/studies/` | 画质、选图与计算精度验证 |
| `scripts/smart_crop/` | 智能裁剪基准、模型准备及 CUDA 和 Vulkan 探针 |
| `scripts/maintenance/` | CI 使用的依赖更新和 Star 历史脚本 |
| `scripts/common/` | 私有图库快照、检查点路径及公开报告处理 |

在仓库根目录可以执行 `python -m scripts.benchmarks.python.benchmark_create --help`。从其他工作目录调用时，将脚本的完整路径传给 Python。运行 `python tests/integration/test_study_paths.py` 可检查跨目录导入和路径处理。

## Web UI 资源

`src/webui/frontend/index.html` 保留页面结构和资源插入顺序。表单与命令生成在 `app/`，服务发现与请求封装在 `api/`，其他功能按 `tasks/`、`library/`、`preview/` 和 `output/` 分组。样式和图标分别在 `styles/`、`assets/`。

新增资源时，在 `src/webui/CMakeLists.txt` 中用 `webui_asset` 登记文件，并在 HTML 模板的加载位置加入对应的占位符。需要注入版本、命令行选项或尺寸预设的脚本使用 `.js.in`。便携工程也使用 `viewer/` 下的脚本，因此根目录的 CMake 在关闭 Web UI 时仍会读取它们。构建后发布的页面仍为单个 `index.html`。

## 测试目录

| 目录 | 用途 |
| --- | --- |
| `tests/unit/` | 按 API、运行时、素材库、特征、匹配、计算和输出等模块检查单项规则 |
| `tests/regression/` | 用小型图库和图像覆盖建库、裁剪、预览、渲染、发布和故障恢复 |
| `tests/support/` | 共享临时工作区、图像与数据库夹具，以及可控的主机内存样本 |
| `tests/desktop/`、`tests/installer/` | Qt 桌面交互和安装向导组件测试 |
| `tests/webui/`、`tests/integration/` | Web 服务、命令转义、浏览器检查，以及 Python 端到端测试 |
| `tests/cmake/`、`tests/data/` | 构建配置检查和固定输入文件 |

新增 C++ 用例时，在对应模块添加 `TEST_CASE`，在 `unit/CMakeLists.txt` 或 `regression/CMakeLists.txt` 登记新源文件。两个 `Main.cpp` 负责进程入口，保留 CUDA 探测和崩溃恢复参数。测试目标、CTest 名称和可选 Python 检查在 `tests/CMakeLists.txt` 中配置。

单元、回归、桌面和 Web 服务测试共用固定的主机内存样本。内存边界测试会显式模拟低内存并恢复默认样本。Web 测试入口与正式程序共用同一份服务实现，正式程序使用系统内存数据。

<a id="scoped-checks"></a>

## 本地复现与按改动范围检查

### 按改动范围选择检查

| 改动范围 | 构建与检查方式 |
| --- | --- |
| 文档、导航与锚点 | 构建 `mosaicraft_release_check`，运行 CTest `documentation_native`（独立入口见 [文档检查](../../STRUCTURE.md#check-and-packaging)） |
| Web 命令转义 | 运行 `node tests/webui/test_command_shell.js`（需 Node.js） |
| 核心 C++ 逻辑 | 按需构建 `mosaicraft_tests`（单项规则）或 `mosaicraft_regression_tests`（跨步骤回归），可用 CTest `-R` 或直接传 doctest `--test-case` 筛选用例 |
| Web UI 启动与接口 | 构建 `mosaicraft_release_check` 与 `mosaicraft_webui_test_server`，运行 CTest `webui_entry` 和 `webui_native_smoke` |
| Qt 文案、图标或布局 | 检查差异，按需增量构建 `MosaicraftDesktop` |
| Qt 桌面交互与运行行为 | 构建独立测试目标 `MosaicraftDesktopSmoke`，按分组运行 `desktop_workspace` / `desktop_canvas` / `desktop_library` / `desktop_preview` / `desktop_export` / `desktop_codecs`，或用 `-L '^desktop$'` 跑全部 6 组（命令见 [构建和测试](packaging.md#build-and-test)） |
| Windows 安装向导组件 | 参照 `ci.yml` 的 `Test installer component selection` 构建并运行 `SetupWizardTests` |
| CUDA 工具链配置 | 运行对应的 `cuda_architecture_config`、`cuda_toolkit_config` 或 `cuda_build_info_native` |

> 便携图库与便携工程的 Python 集成检查默认关闭，改动对应功能时配置 `-DMOSAICRAFT_PYTHON_TESTS=ON` 后运行相关 CTest。

### 完整本地回归（跨组件改动或发版前）

装齐系统工具链后，在仓库根目录执行以下命令复现当前配置的完整 CTest 与命令转义检查（Windows 用 PowerShell 逐步检查 `$LASTEXITCODE`）：

```sh
set -e
cmake -DBUILD_DIR=build/dev-ci -P cmake/PrepareDevelopment.cmake
cmake --build build/dev-ci --config Release --target mosaicraft_test_targets --parallel
ctest --test-dir build/dev-ci -C Release --no-tests=error --output-on-failure
node tests/webui/test_command_shell.js
```

<a id="ci-workflows"></a>

## GitHub Actions

GitHub Actions 的 macOS ARM64 运行器容量不足，排队会拖延整次 CI 和发布。项目暂时停用 macOS 自动构建。下列工作流的 `platform` 默认为 `default`，只运行 Windows 和 Linux。手动选择 `windows-x64`、`linux-x64` 或 `macos-arm64` 可单独运行一个平台，Mac 作业排队不影响其他平台。需要最新 Mac 版可[自行编译](environment.md#route-b-macos)。

| 工作流 | 触发方式 | 检查与产物 |
| --- | --- | --- |
| `CI`（`ci.yml`） | PR、推送 `main`、手动 | `.github/ci_paths.py` 按路径选择作业。纯文档改动只检查文档。各平台独立构建 CPU CLI/Web UI，Windows 另有 Qt、桌面冒烟及安装向导测试。手动选择 `default` 还会运行文档和命令转义检查 |
| `Portable GPU candidates`（`portable-gpu.yml`） | 改动原生源码、构建输入或相关测试的 PR、手动 | Windows/Linux 构建 Vulkan 候选包，手动选 macOS 构建 Metal 候选包。各自执行 CTest、冒烟、归档与解包验收 |
| `Native packages`（`packages.yml`） | 推送 `v*` 标签、手动、`main` 的发布依赖变更 | 标签和常规手动构建并行生成 `release-native-*`、`release-qt-*`，默认平台组合还会上传 `verified-release-set`。主分支的依赖变更仅预热缓存 |
| `Audit CMake release packages`（`release-migration.yml`） | 手动 | `phase` 可选 `cpu`、`portable` 或 `cuda`（macOS 仅支持前两项）。`cold` 跳过缓存，`published-tag` 对照已发布附件 |
| `Verify published release`（`verify-release.yml`） | 手动 | 按 `tag` 复核已发布文件，传 `artifact_run` 则下载指定构建产物重新验包。单平台复核只检查所选平台 |

打包、审计和复核共用 `cmake/release/release-packages.json` 的平台策略。原 `unix_only` 参数已由 `platform` 取代。`desktop_release_tag` 仅用于补发 Windows/Linux 双后端 Qt 归档，脚本按原标签支持的智能裁剪后端构建。Windows GPU 正式包仍需在同标签完成实机验收。Mac 补包步骤见[发布流程](releasing.md#optional-macos)。

## CI 运行环境与依赖缓存

- **Runner 基线**：日常 CPU 作业使用 Windows（VS 2026）和 Ubuntu 22.04。发布归档中，Linux 原生包用 Ubuntu 22.04（glibc 2.35），Qt 桌面包用 Ubuntu 24.04。本地复现 Linux Qt 无头冒烟时，在 [1. 开发环境搭建](environment.md#route-b-linux) 依赖基础上补装：
  ```sh
  sudo apt-get install -y --no-install-recommends xvfb xauth
  ```
- **依赖缓存**由 `.github/actions/native-dependencies/action.yml` 管理。先按工具链和完整配置精确匹配，再优先查找相同后端和 Qt 选项的缓存，最后尝试同一工具链的其他缓存。vcpkg 按包核对 ABI。CUDA 和 cuDNN 在原路径升级时，版本变化只计入 OpenCV 的构建输入。PR 只读缓存，`main` 与 `v*` 标签可写入。
- **发布前预热**使用与标签相同的系统、工具链和依赖选项。修改 vcpkg 清单、端口、triplet 或相关准备脚本并推送到 `main` 后，`Warm` 任务自动生成可供后续标签读取的缓存。普通源码、文档和版本号修改不会触发预热。也可在发布前执行 `gh workflow run packages.yml --ref main -f cache_only=true`，追加 `-f platform=linux-x64` 可单独预热 Linux。预热不生成发布文件。
- **依赖树隔离与路径传递**：普通 CPU 与 CUDA 共用基础依赖树，CPU/Vulkan 智能裁剪与 CUTLASS 智能裁剪使用独立安装树与缓存；`cmake/ports/opencv5` 默认构建 OpenCV 5.1.0，自定义 triplet 仅构建 Release 动态库。分步调用 `PrepareRelease.cmake` 时，Actions 通过 `GITHUB_ENV`/`GITHUB_PATH` 传递 SDK 路径；本地开发直接用 `PrepareDevelopment.cmake` 一次注入即可。
