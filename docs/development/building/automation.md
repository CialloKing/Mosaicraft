# 3. CLI 与 CI 自动化

本地与 GitHub Actions 共用 CMake、CTest、依赖锁及验包器。日常回归用开发构建目录，发布作业用[独立的打包目录](packaging.md#cmake-发布入口)。

## 命令行复跑

完成系统工具链安装后，可用下面的 POSIX Shell 顺序复跑 CPU 构建与测试。Windows 用相同的 CMake 和 CTest 命令，或在 PowerShell 脚本中逐步检查 `$LASTEXITCODE`。`tests/test_command_shell.js` 需要 Node.js。

```sh
set -e
cmake -DBUILD_DIR=build/dev-ci -P cmake/PrepareDevelopment.cmake
cmake --build build/dev-ci --config Release --target mosaicraft_test_targets --parallel 4
ctest --test-dir build/dev-ci -C Release --no-tests=error --output-on-failure
node tests/test_command_shell.js
```

CTest 包含 `documentation_native`，构建了 Web UI 时还包含 `webui_native_smoke`。改变 Qt 工作模式时，可用桌面构建运行 `desktop_smoke`。修改 Windows 安装向导时，按 `ci.yml` 中的 `Test installer component selection` 步骤构建 `SetupWizardTests`。只检查文档时可单独构建原生验包工具。 [文档检查](../../STRUCTURE.md#检查与打包) · [本地构建和测试](packaging.md#构建和测试)

## GitHub Actions

| 工作流 | 触发方式 | 检查与产物 |
| --- | --- | --- |
| `CI`（`ci.yml`） | PR、推送 `main`、手动 | Windows x64、Linux x64、macOS ARM64 CPU 版 CLI/Web UI 构建，Unix 启动检查。另跑命令转义、文档检查、Windows 桌面 smoke 和安装向导组件测试 |
| `Portable GPU candidates`（`portable-gpu.yml`） | PR、手动 | Windows/Linux Vulkan、macOS Metal 候选包，执行原生 CTest、冒烟、归档及解包检查 |
| `Native packages`（`packages.yml`） | 推送 `v*` 标签、手动 | 按 `cmake/release-packages.json` 并行生成原生和 Qt 归档，再检查矩阵和摘要。默认上传 `release-native-*`、`release-qt-*` 和汇总的 `verified-release-set` |
| `Audit CMake release packages`（`release-migration.yml`） | 手动 | 用 `phase=cpu`、`portable` 或 `cuda` 审计包，`cold` 跳过 Actions 依赖缓存，`published-tag` 可选择已发布的附件 |
| `Verify published release`（`verify-release.yml`） | 手动 | `tag` 关联到实际发布提交，默认读取已发布文件，加 `artifact_run` 则下载指定工作流的产物重新验包 |

`Native packages` 的 `desktop_release_tag` 输入用于补发既有标签的双后端 Qt 归档。分发 Windows GPU 正式包前需要在该标签上完成实机验收。 [发布流程](releasing.md)

## 运行环境

日常 CPU 作业使用 Windows 的 VS 2026、Ubuntu 22.04 和 macOS ARM64。Linux 原生归档构建用 Ubuntu 22.04（glibc 2.35），Qt 归档用 Ubuntu 24.04。复现 Linux Qt 作业时，在[基础工具链](environment.md#linux)之上安装工作流使用的图形库和虚拟显示工具。

```sh
sudo apt-get install -y --no-install-recommends \
  libgl-dev libegl-dev libopengl-dev libxkbcommon-x11-0 libxcb-cursor0 libxcb-icccm4 \
  libxcb-image0 libxcb-keysyms1 libxcb-render-util0 libxcb-xkb1 libxcb-xinerama0 \
  libxcb-xinput0 libx11-xcb1 libxcb-randr0 libxcb-shape0 libxcb-shm0 libxcb-sync1 \
  libxcb-xfixes0 libwayland-client0 libwayland-cursor0 libwayland-egl1 \
  glslang-tools xvfb xauth
```

## 锁定依赖和缓存

`.github/actions/native-dependencies/action.yml` 先用 `PrepareRelease.cmake` 的 `Lock` 读源码锁，检出该 vcpkg 提交，再用 `Prepare` 生成工具链指纹。恢复缓存后执行 `Install`，依赖成功即保存允许写入的缓存。PR 读取缓存，可信 `main` 和 `v*` 标签可以写入。`cache-namespace` 可隔离两轮冷/热缓存对照。

指纹包含平台、架构、编译器、SDK、CMake、vcpkg 提交和依赖配置哈希。核心源码和产品版本变更可复用依赖缓存。普通 CPU 和 CUDA 共用兼容的 vcpkg 依赖，CPU 智能裁剪和 CUTLASS 则使用独立安装树和缓存。`cmake/ports/opencv5` 锁定 OpenCV 5.1.0 源码、补丁及可选的 `opencv_contrib`，自定义 triplet 只构建 Release 动态库。

分步调用 `PrepareRelease.cmake` 时，Actions 会通过 `GITHUB_ENV` 和 `GITHUB_PATH` 接收 vcpkg、Qt、CUDA 和 Vulkan 路径。普通终端可用 `PrepareDevelopment.cmake` 一次传递给配置进程，或把各准备步骤打印的路径传给后续打包命令。
