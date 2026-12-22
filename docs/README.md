# 文档导航

按使用目的查阅。新增或移动文档时，参照[目录规范](STRUCTURE.md)。

## user_guide

| 任务 | 文档 |
| --- | --- |
| 下载、启动、首次生成 | [快速开始](user_guide/quick-start.md) |
| 使用 Qt 桌面客户端建库、调参、逐格换图和导出（图文 + 动图 + 视频） | [桌面客户端](user_guide/desktop.md) |
| 使用浏览器建库、预览和生成 | [Web UI](user_guide/web-ui.md) |
| 使用 CLI 管理图库、生成和导出 | [命令行指南](user_guide/cli.md) |
| 配置真人或动漫裁剪 | [智能裁剪](user_guide/smart-crop.md) |
| 选择计算后端、显卡和评分模式 | [GPU 后端](user_guide/gpu-backends.md) |
| 备份与搬移图库 | [搬移图库](user_guide/portable-libraries.md) |
| 浏览、回导和打包离线工程 | [便携工程与命令迁移](user_guide/portable-projects.md) |
| 接入服务与读取任务指标 | [HTTP API](user_guide/reference/api.md) · [性能指标](user_guide/reference/benchmark-metrics.md) |

<a id="section-development"></a>

## development

### 构建与发布

1. [开发环境搭建](development/building/environment.md)
2. [构建、打包和安装](development/building/packaging.md)
3. [CLI 与 CI 自动化](development/building/automation.md)
4. [发布流程](development/building/releasing.md)

按需查阅 [CUDA 构建配置](development/building/cuda.md) 和 [智能裁剪构建与模型](development/building/smart-crop.md)。

### 产品架构

- [架构与数据契约](development/architecture/overview.md)
- [桌面端 GUI 设计规范](development/architecture/desktop-ui-guidelines.md)
- [计算后端实现与验收](development/architecture/portable-gpu.md)
- [智能裁剪实现](development/architecture/smart-crop.md)

## archive

- [测试结果](archive/README.md#测试结果)收录功能验收、性能报告、原始数据和实验。
- [历史归档](archive/README.md#历史归档)收录版本状态与旧版说明。
- [日志记录](archive/README.md#日志记录)收录运行日志和诊断相关记录。
