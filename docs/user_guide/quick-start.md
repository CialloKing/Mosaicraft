# 快速开始

以下步骤适用于 v1.15.36 的发布包。使用旧版本时可查看对应的附件及包内 `BUILD_INFO.txt`。[版本历史](../archive/history/releases.md)

<a id="download-and-run"></a>

## 下载与运行

在 Release 的 **Assets** 中按下表下载并解压。智能裁剪包提供 CLI 和 Web UI。Qt 包自带桌面界面及其 CLI。下载后可用同一 Release 的 `SHA256SUMS.txt` 核对文件。[下载稳定版](https://github.com/CialloKing/Mosaicraft/releases/latest)

| 平台 | 智能裁剪包后缀 | Qt 包后缀 |
| --- | --- | --- |
| Windows x64 | `_windows-x64_cuda-vulkan-smart-crop.zip` | `_windows-x64_qt_cuda-vulkan.zip` |
| Linux x64 | `_linux-x64_cuda-vulkan-smart-crop.tar.gz` | `_linux-x64_qt_cuda-vulkan.tar.gz` |
| macOS ARM64 | `_macos-arm64_cpu-only-smart-crop.tar.gz` | `_macos-arm64_qt.tar.gz` |

Windows 支持基线为 Windows 10 22H2。Linux 的 CLI / Web UI 包以 Ubuntu 22.04（glibc 2.35）为基线，Qt 包以 Ubuntu 24.04 为基线。macOS 原生包以 macOS 13 ARM64 为基线，Qt 客户端的构建要求见[桌面包说明](../development/building/packaging.md#qt-desktop-packages)。

Windows/Linux 的双后端包自动优先 CUDA，准备阶段无法使用时走 CPU。使用 Vulkan 时，在表单或 Qt 的「设置 → 通用设置」显式选择。GPU 计算与智能裁剪推理可独立设置。[后端与设备](gpu-backends.md)

<a id="qt-desktop"></a>

## Qt 桌面

Windows 启动 `bin/MosaicraftDesktop.exe`，Linux 运行 `./bin/MosaicraftDesktop`，macOS 打开 `MosaicraftDesktop.app`。

Windows 便携 ZIP 首次启动会导入已有的用户设置和图库列表。之后配置保存在可执行文件旁的 `mosaicraft.ini` 和 `libraries.json`。升级或移动便携版时，随程序保留这两个文件。安装版继续使用 Windows 用户目录。

1. 打开「图库」，导入已有图库或从原始素材新建图库。可将常用图库设为默认，新建工程时仍可另选图库。
2. 打开目标图，点击「生成预览图」。点击成品中的任意子图查看候选并换图。
3. 切换到「导出」，设置输出路径、格式和图块尺寸，再点击「开始导出」。

独立图库可追加素材，已有编号文件名可能重排。托管图库通过「同步来源」手动更新。已有工程下次生成预览时会使用更新后的图库。

新建或同步托管图库时，若没有找到支持的图片，或所有图片都无法入库，任务会失败，已有图库保持不变。如果图片放在子目录中，请开启「递归扫描子目录」。

同步时若有部分图片被跳过，或建库期间来源发生变化，程序会发布已验证的有效素材，并保留上一次完整的图库。请查看日志，处理问题后再次同步。

「完整性检查」可检查素材文件和数据库特征，「图库报告」可查看色系及亮度覆盖。

在「图库设置」可为选中的图库开启「启动时在后台检查完整性」。该选项默认关闭。开启后，客户端照常直接打开主窗口，后台逐一检查已启用的图库。检查结果会显示在图库卡片和报告中。

## Qt 桌面预览的内存

「设置 → 性能」中的预览内存上限默认为自动，也可设为物理内存的 1% 至 100%。旧版的 65% 默认值会升级为自动，其他有效历史值继续作为上限。预算随系统余量调整，所有工程共享画布预算。在生成页把鼠标停在画布底部、缩放框旁的「成品图」「目标图」或对比说明上，可查看所有工程的已缓存贴图和当前预算（MiB）。

总览和画布共享原尺寸素材缓存，预览默认优先处理可见区域。系统内存紧张时回收缓存，并按需把压缩素材快照迁移到磁盘。并行导出时，画布预算随导出任务的预约和系统余量调整。缓存淘汰不改变选图和输出像素。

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
