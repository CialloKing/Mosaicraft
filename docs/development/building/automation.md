# 3. CLI 与 CI 自动化

本地开发与 GitHub Actions 共用同一套 CMake 脚本、CTest 用例、依赖锁与原生验包器。

## 本地复现 CI 回归

装齐系统工具链后，在仓库根目录执行以下命令复现核心 CPU 回归（`tests/test_command_shell.js` 需 Node.js；Windows 用 PowerShell 逐步检查 `$LASTEXITCODE`）：

```sh
set -e
cmake -DBUILD_DIR=build/dev-ci -P cmake/PrepareDevelopment.cmake
cmake --build build/dev-ci --config Release --target mosaicraft_test_targets --parallel 4
ctest --test-dir build/dev-ci -C Release --no-tests=error --output-on-failure
node tests/test_command_shell.js
```

| 专项检查 | 说明 |
| --- | --- |
| 文档导航、相对链接与锚点 | 包含于 CTest `documentation_native`；单独检查见 [文档检查](../../STRUCTURE.md#check-and-packaging) |
| Web UI 启动与接口冒烟 | 构建包含 Web UI 时自动纳入 CTest `webui_native_smoke` |
| Qt 桌面端冒烟 | 改动 Qt 工作模式后运行 `desktop_smoke`（见[构建和测试](packaging.md#build-and-test)） |
| Windows 安装向导组件 | 改动安装向导时参照 `ci.yml` 的 `Test installer component selection` 构建 `SetupWizardTests` |

<a id="ci-workflows"></a>

## GitHub Actions

| 工作流 | 触发方式 | 检查与产物 |
| --- | --- | --- |
| `CI`（`ci.yml`） | PR、推送 `main`、手动 | Windows x64、Linux x64、macOS ARM64 CPU 版 CLI/Web UI 构建与 Unix 启动检查；命令转义、文档检查、Windows `desktop_smoke` 与安装向导测试 |
| `Portable GPU candidates`（`portable-gpu.yml`） | PR、手动 | Windows/Linux Vulkan 与 macOS Metal 候选包，执行 CTest、冒烟、归档与解包验收 |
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
