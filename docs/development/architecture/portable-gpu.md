# 计算后端实现与验收

## 执行方式

| 后端 | FP64（显式） | FP32（当前默认） | 自动选择 |
|---|---|---|---|
| CPU | 原 FP64 评分 | FP32 评分，按运行时能力分派 SIMD 或标量归约 | 兜底 |
| CUDA | 模板/通用 FP64 评分 | FP32 五特征评分与紧凑分数输出 | 双后端包优先 |
| Vulkan | GPU 整数统计 + CPU 收尾/FP64 评分 | GPU 整数统计与 FP32 加权评分 | 显式选择 |
| Metal | 与 Vulkan 相同数据契约 | MSL FP32 加权评分 | 显式选择 |

`mosaicraft devices --json` 或 `/api/info.devices` 返回实际设备、能力与不可用原因。建库、追加和生成使用 `--backend`、`--device`。生成使用 `--score-mode FP32` 或 `--score-mode FP64`，预览请求使用对应的 `scoreMode`。后端与设备冲突会被拒绝。GPU 提取与评分使用同一选定设备，Vulkan 和 Metal 的 FP64 评分由 CPU 执行。

设备 ID 以本机枚举为准。独立 Vulkan 构建可用 `MOSAICRAFT_VULKAN_AUTO` 启用 Vulkan 优先策略。 [GPU 使用指南](../../user_guide/gpu-backends.md)

## 计算与资源边界

- `ComputeBackend` 隔离设备和会话，保留既有 CUDA 工作区；`PortableCompute` 共享预处理、收尾与数据布局，原生句柄不进入业务层。
- CPU 完成 OpenCV 颜色转换、Tiny、Canny；GPU 每块最多处理 4096 像素，使用有界 uint32 统计 LAB/Grid/LBP；CPU uint64 合并，再按现有舍入、LBP 饱和与归一化规则收尾。
- 评分布局固定为 518 个 uint32；Tiny 每四字节打包，不要求 8 位存储或 FP64/64 位原子操作。所有 ANN 候选均计算，不增加 GPU Top-K。
- FP32 距离有独立 CPU 参考；权重、历史使用惩罚、邻域处理、排序和随机选择复用原流程。缺失必需特征时拒绝匹配；无效候选使用原最大分数语义。
- 工作区按任务复用，图库常驻单独计量；图库主机打包以最多 4096 行分段上传，避免额外分配整库副本。设备范围、工作组能力和实际分配均检查。
- 核显使用映射/共享缓冲。`gpuSharedMemoryBytes` 与 `gpuResidentBytes` 指向同一份分配，不将它们再次相加。主机工作区、GPU 缓冲和进程 RSS 分别报告；驱动不可取得的指标保持不可用。
- Vulkan 统计和距离输出优先使用主机可缓存内存；读回使用非缓存 BAR 内存会让 CPU 下载远慢于内核。设备选择只探测所选后端，完整枚举留给设备发现，避免无关驱动初始化拖慢 CUDA 启动。
- `gpuComputeWaitMs` 包括命令提交和同步等待。当前没有独立设备时间戳，不能将该项解释为纯内核时间。
- 显式 GPU 请求准备或执行失败时返回退出码 4。仅在建库或追加时，若后端和设备均由程序自动选择，通用特征提取失败会在事务开始前告警，整批交由 CPU 重算，后续批次继续使用 CPU。生成时的上传、执行和同步错误仍传播到任务。输出沿用原有原子发布流程。

## 固定验收集

用 doctest、回归和 Web UI smoke 覆盖功能，再用 `mosaicraft_match_benchmark` 和 `mosaicraft_quality_benchmark` 比较后端。用例覆盖小尺寸、非整除尺寸、横竖长边、非连续 ROI、尾批、资源不足、无效候选、平分与缺失特征。跨后端对照固定图库、种子、输入、候选生成规则和 Top-N。

跨后端对照在每个场景、种子和 Top-N 上要求无漏配、实际执行请求的后端，五特征误差的 mean、p90、p99 分别满足 `candidate <= reference * 1.01 + 1e-6`。素材 ID 差异和位置仍记录，但不用于准入：固定种子不固定各后端的候选排序，Top-N 随机选材会放大顺序差异；Top-1 选中不同的近似素材也不直接代表质量下降。同一后端的新旧版本固定种子配对仍单独比对选材与输出，不以跨后端质量检查替代。

冷启动单独记录；热路径预热一次，使用五组交替对照的中位数。性能报告包括完整任务及匹配阶段；计时含整库上传和管线准备，不能只选择内核时间宣称加速。

用固定清单运行后端验收。

```text
python scripts/studies/verify_compute.py manifest.json --benchmark <mosaicraft_match_benchmark> --quality <mosaicraft_quality_benchmark> --output build/private-acceptance --performance
```

清单包括源数据库 `source`、目标 `cases`（id/input/width/height）、设备 `devices`、`seeds` 和 `top_n`。工具创建私有副本，输出选择序列、逐项质量、差异位置、冷/热计时和通过状态；不满足任一门槛时返回失败。使用 `--performance-case photo` 指定性能场景，使用 `--baseline-benchmark <原版基准程序>` 执行 CUDA 的五组交替端到端回归门槛。

## 构建与候选包

CPU 构建不引入 GPU SDK。Vulkan 使用 1.1 基线，动态加载系统驱动，GLSL 离线编译并嵌入 SPIR-V。`cmake -DMODE=Vulkan -P cmake/PrepareRelease.cmake` 使用 `cmake/manifests/vulkan-tools.json` 锁定 Vulkan 头文件和 Windows 的 glslang。Metal 仅在 macOS 使用完整 Xcode 的 metal/metallib 工具离线编译并嵌入，无快速数学和浮点收缩。

在平台预设上通过 `-DMOSAICRAFT_VULKAN=ON` 或 `-DMOSAICRAFT_METAL=ON` 开启后端。CUDA 与 Vulkan 的组合再加 `-DMOSAICRAFT_CUDA=ON`。 [GPU 构建参数](../building/environment.md#backend-options)

`Portable GPU candidates` CI 复用发布、CTest、smoke 和归档校验。按 [打包说明](../building/packaging.md#cmake-release-entry) 准备依赖和 SDK 后，运行 `cmake -DRUNTIME=vulkan -DCHANNEL=candidate -P cmake/Release.cmake`。Windows 上可将运行时改为 `cuda-vulkan` 生成双后端候选，macOS ARM64 上可改为 `metal`。这些归档带 `_candidate` 后缀，记录 `PortableGpuValidation: not-run` 和 `PortableAutoSelection: disabled`，不能替代本机实测。
