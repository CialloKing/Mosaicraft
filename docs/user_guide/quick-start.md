# 快速开始

各版本提供的安装包和功能以对应 Release 的附件及包内 `BUILD_INFO.txt` 为准。[版本历史](../archive/history/releases.md)

<a id="download-and-run"></a>

## 下载与运行

在 Release 的 **Assets** 中按下表下载并解压。智能裁剪包提供 CLI 和 Web UI。Qt 包自带桌面界面及其 CLI。下载后可用同一 Release 的 `SHA256SUMS.txt` 核对文件。[下载稳定版](https://github.com/CialloKing/Mosaicraft/releases/latest)

| 平台 | 智能裁剪包后缀 | Qt 包后缀 |
| --- | --- | --- |
| Windows x64 | `_windows-x64_cuda-vulkan-smart-crop.zip` | `_windows-x64_qt_cuda-vulkan.zip` |
| Linux x64 | `_linux-x64_cuda-vulkan-smart-crop.tar.gz` | `_linux-x64_qt_cuda-vulkan.tar.gz` |
| macOS ARM64（按需提供） | `_macos-arm64_cpu-only-smart-crop.tar.gz` | `_macos-arm64_qt.tar.gz` |

> GitHub Actions 的 macOS ARM64 运行器容量不足，排队时间较长，项目暂时停用 macOS 自动 CI 和自动打包。部分 Release 可能没有 Mac 版，需要最新版本可[自行编译](../development/building/environment.md#route-b-macos)。

Windows 支持基线为 Windows 10 22H2。Linux 的 CLI / Web UI 包以 Ubuntu 22.04（glibc 2.35）为基线，Qt 包以 Ubuntu 24.04 为基线。macOS 原生包以 macOS 13 ARM64 为基线，Qt 客户端的构建要求见[桌面包说明](../development/building/packaging.md#qt-desktop-packages)。

Windows/Linux 的双后端包自动优先 CUDA，准备阶段无法使用时走 CPU。使用 Vulkan 时，在表单或 Qt 的「设置 → 通用设置」显式选择。GPU 计算与智能裁剪推理可独立设置。[后端与设备](gpu-backends.md)

<a id="qt-desktop"></a>

## Qt 桌面

Windows 启动 `bin/MosaicraftDesktop.exe`，Linux 运行 `./bin/MosaicraftDesktop`，macOS 打开 `MosaicraftDesktop.app`。

需要完整图文、动图与视频操作讲解，请参阅[桌面客户端使用教程](desktop.md)。

Windows 便携 ZIP 首次启动会导入已有的用户设置和图库列表。之后配置保存在可执行文件旁的 `mosaicraft.ini` 和 `libraries.json`。升级或移动便携版时，随程序保留这两个文件。安装版继续使用 Windows 用户目录。

1. 打开「图库」，导入已有图库或从原始素材新建图库。可将常用图库设为默认，新建工程时仍可另选图库。
2. 打开目标图，点击「生成预览图」。点击成品中的任意子图查看候选并换图。
3. 切换到「导出」，设置输出路径、格式和图块尺寸，再点击「开始导出」。

独立图库可追加素材，已有编号文件名可能重排。托管图库通过「同步来源」手动更新。已有工程下次生成预览时会使用更新后的图库。

新建或同步托管图库时，若没有找到支持的图片，或所有图片都无法入库，任务会失败，已有图库保持不变。如果图片放在子目录中，请开启「递归扫描子目录」。

同步时若有部分图片被跳过，或建库期间来源发生变化，程序会发布已验证的有效素材，并保留上一次完整的图库。请查看日志，处理问题后再次同步。

「完整性检查」可检查素材文件和数据库特征，「图库报告」可查看色系及亮度覆盖。

在「图库设置」可为选中的图库开启「启动时在后台检查完整性」。该选项默认关闭。开启后，客户端照常直接打开主窗口，后台逐一检查已启用的图库。检查结果会显示在图库卡片和报告中。

<a id="windows-avif"></a>

### Windows 右键单击超大 AVIF 图片时卡顿

右键单击包含大量 Grid 图块的超大 AVIF 时，Windows 文件资源管理器可能在读取图片属性时长时间无响应。禁用 AVIF 属性处理器可以缓解此问题。**禁用会影响本机所有用户的全部 AVIF 文件**，资源管理器和 Windows 搜索可能无法读取图片尺寸等属性。图片内容、默认看图程序和 Mosaicraft 导出设置保持不变。

**Qt 桌面端**打开「设置 → 通用设置 → Windows 兼容性」，在「AVIF 右键卡顿修复」中查看当前状态。点击「禁用 AVIF 属性处理器」，按 Windows 提示授权。要撤销，在同一位置点击「启用 AVIF 属性处理器」。授权后立即生效，无需点击「保存」，关闭设置窗口也不会撤销。取消管理员授权会保留原状。

**Web UI 和 CLI** 在 `MosaicraftWebUI.exe` 或 `mosaicraft.exe` 所在目录打开 PowerShell，运行 `.\Set-AvifPropertyHandler.ps1`，按提示输入 `D` 禁用或 `R` 恢复。也可以直接运行下表中的任一命令。请保留同目录的 `MosaicraftAvifHandler.exe`，只有实际更改时才会请求管理员权限。

| 目的 | PowerShell 命令 |
| --- | --- |
| 查看当前状态 | `.\Set-AvifPropertyHandler.ps1 Status` |
| 预演禁用，不更改系统 | `.\Set-AvifPropertyHandler.ps1 Disable -WhatIf` |
| 禁用并备份 | `.\Set-AvifPropertyHandler.ps1 Disable` |
| 恢复原注册项 | `.\Set-AvifPropertyHandler.ps1 Restore` |

Qt 和脚本共用一份备份。禁用时，工具会在注册表中将原来的 `.avif` 项改名为 `Mosaicraft.Disabled.avif`。若其他程序重新注册了处理器，工具会保留当前注册项和备份，避免互相覆盖。若之前手动删除过注册项，工具无法从外部 `.reg` 文件自动恢复。若系统策略禁止运行脚本，可使用 Qt 桌面端。

**卸载时恢复**。完整卸载 Windows 安装版时，如果存在有效备份且当前没有处理器，卸载向导会询问是否为所有用户恢复。选择“否”或取消授权会保留禁用状态。更新和移除可选组件不会触发恢复。卸载后也可使用便携包中的脚本恢复。

命令行卸载默认保留处理器状态和用户配置。如需恢复，请在管理员终端执行 `.\MosaicraftMaintenance.exe --confirm-command purge RestoreAvifHandler=true`。需要一并清理[用户配置和缓存](desktop.md)时，可独立追加 `RemoveUserConfig=true`。

如果不想更改系统设置，新导出时可以尝试减少图块数量。在 Qt 或 Web UI 中把「Grid 块数上限」设为 4096（命令行使用 `--avif-grid-max-blocks 4096`），也可以选择「Grid 分块策略 → 普通大块优先」，块宽和块高保持自动。命令行使用 `--avif-grid-policy large`，不要手动指定块尺寸。这个选项不会改变已有文件。

<a id="qt-桌面预览的内存"></a>

## Qt 客户端的内存上限

在「设置 → 性能」中可以查看程序当前占用的物理内存，并设置「程序内存上限」。所有工程、预览、匹配、建库和导出任务共享这份额度，显存单独计算。

- 默认「自动」按系统当前可用内存调整。手动可选物理内存总量的 1% 至 100%，保存后立即生效。两种模式都不再固定预留 20%。
- 例如，32 GiB 内存设为 90% 时，整个进程的上限是 28.8 GiB。若程序已占用 8 GiB，最多还能使用 20.8 GiB，同时受系统实际可用内存约束。设置上限不会提前分配内存。
- Windows 还会对进程的物理内存工作集设置上限。其他平台由程序按进程占用控制内存预算，第三方库和在途任务的临时分配可能短时超出预算。上限过低时可能出现换页、变慢或任务因内存不足而停止。
- 升级时会沿用原先手动设置的预览内存百分比。旧版标记为默认的 65% 会迁移为自动。

在生成页将鼠标停在画布底部缩放框旁的「成品图」「目标图」或对比说明上，可以查看所有工程的贴图缓存用量和当前预算。内存紧张时客户端会缩减缓存，并按需将压缩素材快照迁移到磁盘。缓存淘汰不改变选图和输出像素。

## 本地 Web UI

解压智能裁剪包后，Windows 启动 `MosaicraftWebUI.exe`，Linux/macOS 在解压目录运行 `./MosaicraftWebUI`。浏览器默认打开 [http://localhost:8080](http://localhost:8080)。

1. 在「建库」页选择素材目录与新图库目录，完成后点击「使用此图库生成」。
2. 在「生成马赛克」页选择目标图与输出路径，首次尝试可将输出 Tile 尺寸设为 18x32。
3. 可直接点击「生成马赛克」，也可先点「预览并选图」，调整选图后返回生成。
4. 在「任务与结果」查看输出、实际后端和阶段耗时。

详细说明见 [Web UI](web-ui.md)。

## 命令行

在解压目录运行以下命令。`photos` 是素材目录，`target.jpg` 是目标图。示例生成 `result.png` 和便于查看的 `result_preview.jpg`。Windows PowerShell 也可运行 `./mosaicraft.exe`。

```sh
./mosaicraft library build photos -o library --size 180x320 -r
./mosaicraft create target.jpg -l library -o result.png --output-tile 18x32 --thumbnail
```

如果只想先试智能裁剪，可输出一份归一化图片，之后再决定是否建库：

```sh
./mosaicraft library normalize photos -o normalized --size 180x320 --crop smart-real --crop-device auto
```

动漫图片使用 `--crop smart-anime`。每个命令支持 `--help`，完整选项用 `--help-all`。

后续操作见[命令行指南](cli.md)、[GPU 后端](gpu-backends.md)及[便携工程](portable-projects.md)。
