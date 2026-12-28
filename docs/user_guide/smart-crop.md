# 智能裁剪

新建图库或仅归一化时，可以让程序根据人脸和主体移动裁剪窗口。`smart-real` 适合真人照片，`smart-anime` 适合动漫图。省略裁剪模式时使用中心裁剪。请选带有智能裁剪模型的发行包。 [下载与运行](quick-start.md#download-and-run)

## Web UI

打开「建库」，选择「新建图库」或「仅归一化」。填写素材目录、目标尺寸和输出路径，再选择「智能裁剪·真人」或「智能裁剪·动漫」及推理设备。若只想预览裁剪效果，先用「仅归一化」输出图片。 [Web UI 指南](web-ui.md)

## Qt 桌面

在图库管理中打开「新建图库」，选好素材目录和归一化尺寸，再选择智能裁剪方式和推理设备。独立图库和托管图库都调用核心建库服务，保存裁剪后的素材，并根据保存的图片提取特征写入 `mosaicraft.db`。建库完成后，可在日志中查看 CPU、CUDA 和 Vulkan 各自处理的图片数。

托管图库手动同步来源时沿用保存的裁剪方式和推理设备。模型或指定设备不可用时，客户端显示核心报错，已发布的图库可以继续使用。 [Qt 桌面](quick-start.md#qt-desktop)

## 命令行

在解压目录运行以下命令。第一条生成归一化图片，第二条将动漫图片整理为可用于生成马赛克的图库。Windows PowerShell 使用 `./mosaicraft.exe`。

```sh
./mosaicraft library normalize photos -o normalized --size 180x320 --crop smart-real --crop-device auto
./mosaicraft library build illustrations -o library --size 180x320 --crop smart-anime --crop-device auto
```

加 `--json` 可查看实际推理设备、检测到脸的图片数和移动过裁剪框的图片数。设备选择只作用于裁剪推理，建库的特征提取用 `--backend` 和 `--device` 单独设置。 [命令行参数](cli.md) · [计算后端](gpu-backends.md)

<a id="inference-device"></a>

## 推理设备

macOS ARM64 Qt 版内置真人和动漫模型。在「新建图库」选择智能裁剪后，「自动」和「CPU」均使用 CPU 推理。

在 Windows/Linux 的 CUDA + Vulkan Qt 桌面版中，从「新建图库」选择智能裁剪后，可在「推理设备」里指定 CUDA。安装 Vulkan 模型且检测到兼容设备时，可选择 Vulkan。检测到两种兼容适配器时，还可选择 CUDA + Vulkan。选择「自动」时优先尝试 CUDA。使用 Windows 安装器时需要安装 Smart Crop 模型组件。

| `--crop-device` | 行为 |
| --- | --- |
| `auto` | 默认设置。具备 CUDA 推理能力时优先 CUDA，遇到可恢复的设备故障时用 CPU 处理当前图片并探测恢复 |
| `cpu` | 使用 CPU 推理 |
| `cuda` | 只用 CUDA 推理，预检失败时终止，不回退 CPU |
| `vulkan` | 新建图库和独立归一化均可使用。要求可用的 Vulkan 设备 |
| `cuda+vulkan` | 新建图库和独立归一化均可使用。要求 NVIDIA CUDA 卡和独立的 AMD 或 Intel Vulkan 适配器、至少 8 张图片和 4 个应用线程。调度器按图片尺寸和设备忙闲分配工作 |

单张图片推理失败时，程序会单独重试该图。如果重试仍失败，程序会用小图检查新会话。检查通过后，程序会跳过这张图片，并记录路径和原因。若连续三张图片重试都失败，任务会中止。模型校验或健康检查失败、指定的 CUDA 设备出现不可恢复的故障时，任务也会中止。

显式 Vulkan 和双 GPU 策略在预检失败时终止。双 GPU 可以通过 `MOSAICRAFT_SMART_CROP_VULKAN_DEVICE` 指定 ncnn 的设备索引。设备索引以本机枚举结果为准。

Windows x64 CUTLASS 构建在 `--crop-device auto` 选中 CUDA 或显式指定 `--crop-device cuda` 时，可以用 `--crop-cuda-sessions 1` 固定单会话，或用 `2` 至 `8` 为同一显卡请求固定会话数。自动档在少于 128 张时使用单会话，较大批次按实际吞吐选档。`--crop-cuda-retune` 可跳过缓存提示。 [会话调优](../development/architecture/smart-crop.md#cuda-session-tuning)

Windows 默认把自动调优结果保存在 `%LOCALAPPDATA%\Mosaicraft\cuda-crop-tuning.sqlite3`。程序旁有 `mosaicraft-portable.flag` 时，桌面端和同目录的 CLI、Web UI 默认把缓存保存在程序旁。可通过环境变量 `MOSAICRAFT_DATA_DIR` 指定其他可写的绝对目录。桌面端显式指定 `--settings-file` 时优先使用该 INI 所在目录。目录不可写时仍能运行，调优结果不会保存到其他位置。
