# 智能裁剪实现

归一化先由显著性模型与人脸检测模型确定裁剪区域，再按目标尺寸写出图片。建库从归一化结果提取特征，特征后端与裁剪推理设备分别选择。 [本地构建](../building/smart-crop.md#smart-crop-build) · [用户教程](../../user_guide/smart-crop.md)

<a id="device-policy"></a>

## 设备策略

中心裁剪仍为默认，且不接受设备选项。选择 `smart-real` 或 `smart-anime` 后，`--crop-device`（HTTP 请求中的 `cropDevice`）可取 `auto`、`cpu`、`cuda`，省略等同于 `auto`。

双后端构建在新建图库和独立归一化中提供 `vulkan` 和 `cuda+vulkan`。 [设备选项](../../user_guide/smart-crop.md#inference-device)

| 策略 | 行为 |
|---|---|
| `auto` | CUDA 智能版先用 CUDA；可捕获的 CUDA 故障会释放 GPU 会话，当前图用 CPU 重试。CPU 版直接使用 CPU，不探测。 |
| `cpu` | 全程只用 CPU，不探测 CUDA。 |
| `cuda` | 预检失败不创建输出；运行中只在 CUDA 上重试，不回退 CPU。 |

`auto` 在 CPU 续跑时由同一个 GPU worker 串行探测，最短重试间隔为 5、10、20、40、60 秒，之后最多每 60 秒重试一次。探测通过后只在下一张需要推理的图片试用，真实图片成功才计为恢复。已知需要重启进程的 CUDA 错误不再探测。Windows 加载器拒绝启动或进程崩溃也不属于自动回退。

单图推理失败后用单会话重试。同卡调度器先排空并发任务，已在主会话重试过的图片不再重复重试。若仍失败，重建会话并用小图调用 `probe()`，通过后才将原错误和路径记为 `source_skipped`。成功推理会清零连续失败计数。第三张连续失败、健康检查失败、模型或输出契约错误、显式 CUDA 上下文损坏均中止任务。

摘要中的 `smartCropCpuImages`、`smartCropCudaImages` 只计成功推理的正式图片，不含探测和跳过推理的图片；两边都用过时，实际设备为 `mixed`。`smartCropCudaFallbacks` 和 `smartCropCudaRecoveries` 统计设备切换。Web 根据 `smart-crop-device-auto` 和 `smart-crop-cuda` 两个功能标记展示选项，恢复任务保留请求策略，不用实际后端覆盖它。

## 人脸检测输入

- `smart-real` 将原图直接交给 YuNet，不缩放，不限制最长边。YuNet 在推理内部向右、向下补齐到 32 的倍数，检测框仍位于原图坐标系。
- `smart-anime` 先按原图尺寸检测，不限制原尺寸首检的最长边。用灰色像素把输入补齐到 32 的倍数；检测框撤销补边后映射回原图。OpenCV 5.1.0 DNN 加载锁定的 DeepGHS 原版动态 ONNX，按对齐尺寸校验 `output0` 为 `1×5×N`，其中 `N` 是步长 8、16、32 的网格数之和。
- 动漫原图长边至少 2048 且首检没有置信度达到 0.50 的有效人脸时，用同一个 DeepGHS 模型对长边 1024 的等比缩略图补检一次。只有补检得到更可靠的人脸才替换较弱的结果，未命中仍用原结果。缩略图只用于补检，不是原图尺寸上限，也不用于生成输出。
- 动漫先保留主脸和尽可能多的其他完整人脸，再比较主脸向上、向两侧扩出的头部估计范围。保留该范围至少 **75%** 后，不再为额外的头部面积移动裁剪框，允许按前景热图和居中规则兼顾构图；也不强制裁掉能留下的头部。若保脸约束下无法达到 75%，尽量保留最大面积。该范围不是头发分割，真人仍用原规则。
- U²-NetP 的 `320×320` 主体图输入不变；检测用补边不会进入输出。两种智能模式各用一套模型逐张处理，避免多份原尺寸张量同时占用内存；`--threads` 仍可控制中心裁剪的并行度。大图耗时和内存会上升。自动策略只允许整张原图改由 CPU 推理，不降分辨率重试。仅归一化因推理故障终止时，CLI 可保留已写出的图片；Qt 会丢弃未发布的暂存目录。

## Vulkan 推理

Vulkan 使用 ncnn 运行显著性模型与人脸检测模型。DeepGHS 的预测主干、分布回归和置信分数在设备上计算，主机解码达到阈值的候选，再用共同的边界过滤、NMS 和大图复检逻辑。显式双 GPU 策略按图为 CUDA 和 Vulkan 分配任务，按输入次序写出结果。

## CUDA 调度与配置

CUTLASS 的 1×1 卷积沿 GEMM 的 N 维分块，每块最多 `65535 × ThreadblockShape::kN` 列，避免超出 `grid.y` 上限。FP32 路径保留完整的 NCHW 通道跨度，分块不改变输入尺寸或推理精度。

### CUDA I/O 流水线

Windows x64 CUDA 智能版的 `smart-real` 和 `smart-anime` 默认使用流水线。设 `MOSAICRAFT_SMART_CROP_PIPELINE=1` 可显式请求流水线，`=0` 为两类强制串行。流水线要求启动时预检选中 CUDA、至少 8 个输入且应用线程预算至少为 3。单会话流水线中，读图解码和输出保存各使用一条线程，原图按输入顺序推理。`auto` 遇到可恢复的 CUDA 故障时可改用 CPU。读、写接力槽各保留一张、各有 128 MiB 缓冲额度。超额度图片独占处理。额度不含编解码临时内存、DNN 工作区或显存。

运行流水线或显式设置开发开关时，`smartCropPipeline` 报告实际路径（0 或 1）。`smartCropReadDecodeMs`、`smartCropCropMs`（含推理）、`smartCropEncodeWriteMs` 是各阶段累计时间，`smartCropWaitInputMs`／`smartCropWaitOutputMs` 是协调线程的等待时间；阶段时间有重叠，不能相加作为墙钟。

<a id="cuda-session-tuning"></a>

### 同卡 CUDA 会话调优

Windows x64 CUTLASS 构建的真人和动漫智能裁剪在 `--crop-device auto` 选中 CUDA 或显式指定 `--crop-device cuda` 时在线选档，适用于独立归一化和新建图库。`--crop-cuda-sessions auto|1…8` 也可手动指定目标，优先于 `MOSAICRAFT_SMART_CROP_CUDA_LANES`。`1` 选择原有单会话，旧的环境变量 `=2` 仍有效。`MOSAICRAFT_SMART_CROP_PIPELINE=0` 强制串行。搜索上限受 SM、应用线程和显存约束。启动估算和运行时派发都留出固定的 256 MiB 显存安全余量。派发时按补齐到 32 的倍数后的尺寸估算逐图显存。并发预算不足时，等待已有推理释放预约后立即复查。单图仍无法通过估算时，释放空闲的额外会话，再由主会话独占尝试。解码队列的主机内存额度仍适用。

少于 128 张的自动任务直接使用单会话。至少 8 张图且应用线程预算允许时，单会话建库同样通过流水线重叠解码、推理和写出。128–1,023 张比较单、双会话，至少 1,024 张可逐档测试到上限。调优使用正常生产输入，最多占四分之一，且至多 2,048 张。较长任务选择达到最高有效写出吞吐 97% 的最小档。缓存位于 `%LOCALAPPDATA%/Mosaicraft/cuda-crop-tuning.sqlite3`，为相似负载提供优先试档。`--crop-cuda-retune` 跳过缓存读取，完成后仍可记录新的有效结果。

真人智能建库默认使用渐进选档。Ada 显卡上的动漫智能建库在 128–1,023 张时也使用渐进选档。该策略优先短窗复验可信档案，再根据当前负载和吞吐试探相邻档位。可用 `MOSAICRAFT_BENCH_CROP_TUNER=legacy|progressive` 对照两种策略。

实验策略 `MOSAICRAFT_BENCH_CROP_TUNER=online` 适用于 Windows CUTLASS 的 FP32 自动会话，在独立归一化和新建图库中均可对照。生产默认沿用原来的选择。在线策略从单会话起步，用实际交付速度和有效并发评估相邻档位。被显存、解码或写出限制的窗口允许复试。读入继续使用有界队列，推理可有限地越过暂时放不进显存的队首，输出和建库交付按原序号进行。在线档案与旧档案使用不同的兼容键，`--crop-cuda-retune` 跳过档案读取。

同卡调度沿用原始输出编号。并发 OOM 会收束并降低会话上限，然后在主会话重试。`smartCropCudaMaxSessions`、`smartCropCudaOptimalSessions` 和 `smartCropCudaPeakActiveSessions` 分别记录搜索上限、选定档位和峰值实际并发。`smartCropCudaLaneOverlapMs` 计量至少两条推理线程重叠的时间。`smartCropCudaMemoryThrottles`、`smartCropCudaLaneRetries` 和 `smartCropCudaTuningImages` 用于检查限流、重试和调优消耗。

调优档案按真人、动漫以及归一化、建库独立记录。建库调优包含素材写出和特征管线背压。裁剪结果按源图编号交付，PNG 可复用裁剪像素，有损素材使用实际写出字节的解码像素。`smartCropCudaFeatureReserveBytes` 表示给同卡特征提取预留的显存，`smartCropCudaPeakReservedBytes` 表示裁剪调度器的峰值预约估算。实际显存使用可在建库时用 `--resource-monitor` 采样。

建库为推理、读图和有序写出预留执行位，再按剩余 CPU、图片数量和缓冲额度分配辅助编码线程。压缩级别为 9 的 PNG 和无损 WebP 从 230,400 像素起可提前编码，有损 WebP 从 518,400 像素起可提前编码。辅助线程使用同一编码参数，仅准备字节。存盘、去重和入库仍按输入顺序执行。

CUDA 流水线启动时取主机内存余量的八分之一作为缓冲额度，其中四分之一留给读图。动漫智能裁剪建库时，若输入全部为 PNG 且不少于 32 张，按剩余 CPU 和读队列容量分配读图线程。无法安全并行读取的图片单独解码，超过读图额度的图片独占主机队列。

`smartCropHostQueueBytes` 记录额度，`smartCropHostExclusiveImages` 记录触发主机独占的图数。`smartCropWaitDecodeMs` 记录没有可执行的推理输入、且读图线程仍在读取或解码时的墙钟等待。多会话的 `smartCropCudaMemoryThrottles` 按遇到显存准入延迟的图计数，`smartCropCudaMemoryWaitMs` 汇总从首次准入失败到派发的时间，`smartCropCudaMemoryExclusiveImages` 记录需要主会话独占尝试的图数。

在带 CUDA 计时补丁的 CUTLASS 构建上，设置 `MOSAICRAFT_SMART_CROP_CUDA_TIMING=1`，运行归一化或建库并查看 `--json` 中的以下指标。

| 指标 | 计时范围 |
| --- | --- |
| `smartCropCudaUploadDeviceMs` | CUDA 事件测得的输入及中间张量 H2D 拷贝时间，覆盖常规和融合上传 |
| `smartCropCudaUploadSubmitMs` | 主机提交 H2D 调用的耗时，包含驱动暂存开销 |
| `smartCropCudaSyncWaitMs` | 主机在 DNN 已有的 CUDA 流同步点等待的时间，可能包含尚在执行的计算或拷贝 |
| `smartCropCudaDownloadMs` | 张量 D2H 拷贝调用占用主机的时间 |

`smartCropCudaTimedImages`、`smartCropCudaUploadCopies`、`smartCropCudaTimedUploadCopies` 和 `smartCropCudaSyncCalls` 可核对覆盖范围。CUDA Graph 捕获里的拷贝可能没有设备计时。不同会话的活动会重叠，主机等待也会和设备拷贝重叠，各项累计值不能相加作为 GPU 空闲或整批墙钟。CUDA 事件复用既有的同步点读取，不为计时单独等待设备。

### DeepGHS CUDA 输入

带 `smart-crop-cuda-input.patch` 的 CUTLASS 构建默认让 DeepGHS 使用 `fused`。它上传 8 位 BGR，在 DNN 的同一条 CUDA 流上生成 FP32 RGB 张量。可用 `MOSAICRAFT_SMART_CROP_CUDA_INPUT=legacy|pinned|fused` 指定路径。`pinned` 使用 OpenCV 在 CPU 上转换张量，复用页锁定的 FP32 上传缓冲。两条优化路径都为补齐后至多 400 万像素的三通道 8 位输入复用缓冲。Windows 上更大的连续图像由 `fused` 按显存余量使用临时 GPU 缓冲，直接上传解码后的 BGR；会话调度将这块缓冲计入显存预约。超出适用范围或无法分配暂存缓冲时使用 `legacy`。`smartCropOptimizedCudaInputs` 记录优化路径的使用次数。

### CUTLASS CUDA 卷积精度

`MOSAICRAFT_SMART_CROP_CUDA_PRECISION=fp32|fp16|tf32` 默认使用 `fp32`。FP16 支持明确识别的 RTX 20 及支持矩阵指令的后续目标，TF32 从 SM 8.0 起尝试。两个候选都用 FP32 累加和输出。通道对齐的普通 3×3 卷积及步长为 1、无填充的 1×1 GEMM 尝试 Tensor Core，设备、形状、对齐或资源不符合条件时使用 FP32 CUDA 算子。
