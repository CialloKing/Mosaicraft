# CUDA 配置与验收

本文补充 NVIDIA CUDA 的底层编译目标、单架构调试、实卡基准及 `BUILD_INFO.txt` 验收字段口径。SDK 安装与常规配置请先看 [1. 开发环境搭建](environment.md)。

## 编译目标与单卡调试

默认正式 CUDA 包编译七种原生机器码与七种前向兼容 PTX（依据 [NVIDIA GPU 列表](https://www.google.com/search?q=https%3A%2F%2Fdeveloper.nvidia.com%2Fcuda%2Fgpus) 与 [NVIDIA 兼容规则](https://www.google.com/search?q=https%3A%2F%2Fdocs.nvidia.com%2Fcuda%2Fblackwell-compatibility-guide%2Findex.html)）：

- **原生机器码**：`sm_75`（RTX 20 / GTX 16）、`sm_80`（A100 / A30）、`sm_86`（RTX 30）、`sm_89`（RTX 40）、`sm_90`（H100 / H200）、`sm_100`（B200 / GB200）、`sm_120`（RTX 50）。
- **PTX**：`compute_75/80/86/89/90/100/120`（原生机器码优先，PTX 供更新架构驱动 JIT）。

源码锁定 **CUDA 13.5.0 / nvcc 13.5.37**，运行时需支持该工具链与对应 PTX 版本的 NVIDIA 驱动。本地调试特定显卡时，可在独立构建目录配置完成后通过 `CUDA_ARCH` 缩小编译目标（支持分号分隔多目标，配置时去重、排序并校验合法性）：

```sh
cmake -S . -B <构建目录> -DCUDA_ARCH=sm_86
# 多目标示例（PowerShell 注意引号）
cmake -S . -B <构建目录> "-DCUDA_ARCH=sm_86;sm_89"
```

Release 构建下，`nvcc` 向主机编译器传递 MSVC `/O2` 或 Linux `-O3`；设备端使用默认优化，兼容评分模式关闭 FMA 并启用精确除法、精确平方根与非 FTZ。

## 预检、设备端 Canny 与实卡基准

- **预检与回退**：建库与生成前会校验设备、内核、线程数与共享内存限制。`auto` 失败时记录原因并回退 CPU；显式 `--backend cuda` 失败直接报错；`--backend cpu`、CPU-only 构建与仅归一化不执行 CUDA 预检（完整语义见 [GPU 后端指南](https://www.google.com/search?q=..%2F..%2Fuser_guide%2Fgpu-backends.md)）。
- **设备端 Canny 触发条件**：通过预检后，在普通 `fast` 单图生成中满足 `180×320` 图库、`9×16` 匹配格且至少 **14,400 格**时，默认尝试原图上传与设备 Canny（准备失败回退原同设备流水线；设 `MOSAICRAFT_BENCH_CUDA_TARGET=legacy` 可强制主机 Canny）。
- **实卡配对基准与画质门禁**：
  - 吞吐对比：用 `scripts/benchmark_create.py`，令 `--baseline` 与 `--candidate` 指向同一二进制，传入 `--backend cuda --baseline-cuda-target legacy --tiles 900 14400 57600`；另加 `--diagnose` 采样 `deviceCannyTiles`、传输量与 `gpuPeakBufferBytes`（基线与 900 格应为 0，大图候选在预算充足时应覆盖全部格）。
  - 逐种子画质门禁：运行 `scripts/precision_quality_gate.py --require-device-canny --qualify-cuda-template portrait-180x320`（`--baseline-match` 与 `--match` 指向同一匹配程序）。

## `BUILD_INFO.txt` 验收字段口径

| 字段 | 来源与语义 |
| --- | --- |
| `CudaArchitectures`、`CudaPtx` | 由构建配置与 `cuobjdump` 核对产出；新正式包必须通过七架构与七 PTX 检查，拒绝旧目录残留的单架构缓存 |
| `CudaToolkit`、`CudaRuntimeMode` | 记录编译工具链（13.5）与运行库加载方式（Windows `hybrid` / Linux `shared`） |
| `GpuValidationDevice`、`GpuValidationComputeCapability`、`GpuValidationDriver`、`GpuValidationRuntime` | 来自 `Required` 实机预检；未经实机验收（含 Linux 云端正式附件）统一为 `not-run`。注意 `GpuValidationDriver` 是 `cudaDriverGetVersion` 返回的驱动 API 整数，而非 `nvidia-smi` 驱动包版本；`GpuValidationRuntime` 仅在设备枚举成功后读取 |
