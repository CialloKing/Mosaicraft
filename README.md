# Mosaicraft

**简体中文** · [English](README.en.md)

Mosaicraft 用图库里的照片拼出一张目标图，提供 Qt 桌面应用、本地 Web UI 和命令行，支持交互预览、逐格换图、超大图流式输出与离线 HTML 工程。

（本项目纯AI生成，~~绝无手写代码~~部分文档SteveYu000人工修订了的，包括这句）

[下载稳定版](https://github.com/CialloKing/Mosaicraft/releases/latest) · [快速开始](docs/user_guide/quick-start.md) · [文档中心](docs/README.md) · [开发环境搭建](docs/development/building/environment.md)

## 下载与运行

在 GitHub Releases 的 **Assets** 中按平台选包。智能裁剪包提供 CLI 和 Web UI，Qt 包提供桌面客户端。文件名后缀见下表。[下载稳定版](https://github.com/CialloKing/Mosaicraft/releases/latest) · [版本历史](docs/archive/history/releases.md)

| 平台 | 智能裁剪包 | Qt 客户端包 |
| --- | --- | --- |
| Windows x64 | `_windows-x64_cuda-vulkan-smart-crop.zip` | `_windows-x64_qt_cuda-vulkan.zip` |
| Linux x64 | `_linux-x64_cuda-vulkan-smart-crop.tar.gz` | `_linux-x64_qt_cuda-vulkan.tar.gz` |
| macOS ARM64（按需提供） | `_macos-arm64_cpu-only-smart-crop.tar.gz` | `_macos-arm64_qt.tar.gz` |

> **不保证每次 Release 都提供 Mac 版。** GitHub Actions 的 macOS ARM64 运行器容量不足，构建经常排队，项目暂时停用 macOS 自动 CI 和自动打包。需要最新版本时，可按 [macOS 编译指南](docs/development/building/environment.md#route-b-macos) 从源码构建。

Windows 和 Linux 的智能裁剪包内置真人与动漫模型，支持 CPU、CUDA 和 Vulkan 推理。Vulkan 推理可用于命令行的新建图库和仅归一化，也可用于 Qt 桌面端新建图库。macOS 智能裁剪使用 CPU。桌面版解压后启动 `MosaicraftDesktop`（macOS 打开 `.app`）。[智能裁剪用法](docs/user_guide/smart-crop.md) · [桌面包说明](docs/development/building/packaging.md#qt-desktop-packages)

## 快速开始

使用 Web UI 时，Windows 启动 `MosaicraftWebUI.exe`，Linux/macOS 在解压目录运行 `./MosaicraftWebUI`。浏览器打开 [http://localhost:8080](http://localhost:8080)。

1. 在「建库」页导入素材，建立新图库。
2. 在「生成马赛克」页选择目标图、图库和输出路径。
3. 先用预览检查选图，再运行生成；任务详情显示实际后端与耗时。

命令行可在解压目录运行：

```sh
./mosaicraft library build photos -o library --size 180x320 -r
./mosaicraft create target.jpg -l library -o result.png --output-tile 18x32 --thumbnail
```

Windows PowerShell 使用 ./mosaicraft.exe。完整步骤见[快速开始](docs/user_guide/quick-start.md)。

## Windows 右键单击超大 AVIF 时资源管理器卡死

部分超大 AVIF 包含大量 Grid 图块。右键单击这类文件时，Windows 文件资源管理器可能在读取图片属性时长时间无响应。遇到此问题时，可以禁用 Windows 的 AVIF 属性处理器。

- 在 **Qt 桌面端**打开「设置 → 通用设置 → Windows 兼容性」，在「AVIF 右键卡顿修复」中点击「禁用 AVIF 属性处理器」。按系统提示授权后立即生效，无需点击「保存」。要撤销，在同一位置点击「启用 AVIF 属性处理器」。
- 使用 **Web UI 或 CLI** 时，在 `MosaicraftWebUI.exe` 或 `mosaicraft.exe` 所在目录打开 PowerShell，运行 `.\Set-AvifPropertyHandler.ps1`。按提示输入 `D` 禁用或 `R` 恢复。请将脚本和 `MosaicraftAvifHandler.exe` 放在同一目录。

**此操作需要管理员权限，影响本机所有用户的全部 AVIF 文件。** 图片内容不会改变，但资源管理器和 Windows 搜索可能无法读取图片尺寸等属性。Qt 与脚本共用备份，可以互相恢复。[查看脚本参数和备份说明](docs/user_guide/quick-start.md#windows-avif)

## 文档导航

| 需要做什么 | 文档 |
| --- | --- |
| 使用桌面端建库、调参、逐格换图与导出（图文 + 动图 + 视频） | [桌面客户端教程](docs/user_guide/desktop.md) |
| 操作界面、预览、复制多种 Shell 命令 | [Web UI 指南](docs/user_guide/web-ui.md) |
| 管理图库、调整尺寸、选择输出格式 | [命令行指南](docs/user_guide/cli.md) |
| 选择显卡、后端与精度模式 | [GPU 后端](docs/user_guide/gpu-backends.md) |
| 复制图库、离线浏览或回导工程 | [搬移图库](docs/user_guide/portable-libraries.md) · [便携工程](docs/user_guide/portable-projects.md) |
| 接入服务、构建、测试与打包 | [HTTP API](docs/user_guide/reference/api.md) · [开发文档](docs/README.md#section-development) |
| 查找旧版验收、性能样本与研究 | [历史档案](docs/archive/README.md) · [原始数据](docs/archive/test_results/performance/README.md) |

## Star 历史

<p align="center">
  <a href="https://github.com/CialloKing/Mosaicraft/blob/star-history/stars.csv">
    <img src="https://raw.githubusercontent.com/CialloKing/Mosaicraft/refs/heads/star-history/star-history.svg" alt="Mosaicraft Star 数量历史图" width="960">
  </a>
</p>

GitHub Actions 每天北京时间 03:17 记录 Star 数量。首批历史按采集时仍有效的 Star 时间重建，后续以每日实测为准。 [查看 CSV 原始数据](https://github.com/CialloKing/Mosaicraft/blob/star-history/stars.csv)

## 许可证

程序源码采用 GNU 通用公共许可证第 3 版（GPL-3.0-only）。[许可证全文](LICENSE)

Mosaicraft 的图标与品牌标识保留所有权利，独立使用须经书面许可。[品牌资产声明](BRAND-NOTICE.txt)
