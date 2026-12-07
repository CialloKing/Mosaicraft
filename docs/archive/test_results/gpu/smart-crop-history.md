# 智能裁剪历史测试与实验

当前构建选项和推理设备说明见[智能裁剪开发文档](../../../development/architecture/smart-crop.md)。

## 头部覆盖策略复验

用同一目录的两张偏侧插图按 `180×320` 复测 75% 策略。神里绫华样本的人工标记头部横向覆盖由最大化策略的 100% 放宽到约 70.9%（`1: scale` 对照为约 66.3%）；第二张为约 75.7%。这些读数是人工标记的横向比例，不等同于按检测框扩展范围计算的面积目标。两张的检测主脸均完整保留，CPU/CUDA 输出逐字节相同，原图未变。

### 旧版最大化头部覆盖策略复验（2026-11-24）

- 两张约 6K 的 HighLikes 偏侧插图按 `180×320` 复测：一张原尺寸漏检，另一张只有低置信度误检。补检找回相应人脸，输出按与原图像素匹配复核，两个裁剪框分别覆盖了人工标记头部横向范围的 100% 和约 99.5%。CPU/CUDA 两路输出逐字节相同，原图未变。
- 同一 HighLikes 样本 97/97 成功，需推理的 85 张均使用 CUDA，另外 12 张按旧规则不推理；检测到脸的图片从 68 增至 76。这是运行和覆盖抽查，不是整库人工质量评审。另抽验中心与真人输出，和旧版逐字节一致；两种智能构建的 CTest 各 7/7 通过。

## 2026-11-23 本地验收记录

- Windows x64 OpenCV 4.12：默认构建和启用构建均通过 7 项 CTest；命令转义测试通过。CLI 两路分别移走未选模型仍可运行；移走或篡改所选模型时失败且不创建输出目录。同尺寸、隐式和显式中心裁剪与 v1.15.14 对应输出逐字节一致，原图哈希不变。
- Windows x64 私人 CPU ZIP：两张人工画框的偏侧正例均检测到脸并移动裁剪框，复验确认输出像素完整覆盖标注主脸。HTTP API 两路成功并保留模式，非法值及非归一化用途返回 `400`；Chromium、Firefox 检查了选择器、生成的 CLI、参数恢复和旧后端的禁用保护。未做操作系统级断网验证或跨平台公开包验收。
- 同一台机器、每次输入一张、`--threads 1`：中心约 0.16–0.18 秒、进程峰值工作集约 12–13 MiB；真人约 1.67 秒、306.5 MiB；动漫约 2.05 秒、398.7 MiB。两份私人安装树用同样的 ZIP 工具压缩，开启后由 6,985,686 字节增至 27,880,433 字节（约 +19.93 MiB）。这不是批量基准或正式发布包体积。
- 隔离的 OpenCV **5.1.0** Windows CPU 实验：直接加载 DeepGHS 原版动态 ONNX（未改文件），用同一个网络实例交替输入 `640×640`、`320×320`、`640×384` 和 `960×960`，`output0` 分别为 `1×5×8400`、`1×5×2100`、`1×5×5040` 和 `1×5×18900`。同一动漫正例与原版 ONNX Runtime 相比，最大框坐标差约 0.00121 像素、置信度差约 2.81×10⁻⁶。YuNet 和 U²-NetP 也做了接口探测。5.1 新图执行器会提示不支持显式设置 target；这次单独测试使用 CPU wheel，不替代原生产品构建验收。

### 升级至 OpenCV 5.1.0 后的原生复验

- Windows x64 普通版和智能裁剪版分别通过全部 7 项 CTest。普通 CPU ZIP 通过 `Release.cmake` 的解包验收。智能裁剪私人 ZIP 在清空依赖搜索路径、把代理指向不可用地址后，从另一工作目录复验两张人工标注偏侧正例，真人和动漫均保全主脸；这不是操作系统级断网测试。HTTP API 两种模式均实际完成推理，非法用法仍被拒绝。
- 原生 C++ 探测用同一个 DNN 实例直接读 DeepGHS 原版 ONNX，再次确认 `640×640`、`320×320`、`640×384`、`960×960` 分别产生 `1×5×8400`、`1×5×2100`、`1×5×5040`、`1×5×18900`。该轮复验的动漫 CLI 仍用 `640×640`。两个模式只需要本模式的人脸模型；所选模型丢失或 SHA-256 不符时，在创建输出目录前失败。同尺寸路径和隐式／显式中心裁剪在两张正例中与旧版逐字节一致。
- 同批 HighLikes 分层抽样 96 张，`180×320`、4 线程：中心和动漫智能裁剪各有 96/96 张与 4.12 对应输出逐字节一致，96 张样本原图哈希未变；同批普通建库的 `grid_lab`、`tiny`、`lbp` 特征也逐条一致。动漫智能模式检测到 77 张、移动 34 张。按检测框复算，能完整放进裁剪窗口的 73 个主脸，中心保全 58 个、智能裁剪保全 73 个；未新切断中心已保全的主脸。另有 4 个主脸大于裁剪窗口。这是同模型复算，不是独立人工质量标注，也不代表全库。
- 样本单次动漫批处理约 35.49 秒，进程峰值工作集约 1.29 GiB；当时有其他构建活动，不作为版本性能比较。相同工具压缩的两份 Windows x64 私人安装树分别为 9,863,890 和 31,722,528 字节，智能版本增加约 20.85 MiB。Linux、macOS、Windows ARM64、GPU 和 Qt 变体未在这次复验中运行。

### 使用 cuDNN 的历史 CUDA 对照构建

只针对 Windows/Linux x64。`MOSAICRAFT_SMART_CROP_CUDA` 默认关闭，普通智能裁剪仍用 CPU。需要带 `dnn-cuda` 的 `opencv5`，以及锁定的 CUDA 13.5.37 SDK（含 cuBLAS）和 cuDNN 9.28.1.4 CUDA 13。cuDNN 用 `cmake -DMODE=CuDNN -P cmake/PrepareRelease.cmake` 下载、校验并解包；普通依赖安装不会下载 cuDNN。以下示例假定已准备锁定的 vcpkg 和模型：

```powershell
$env:MOSAICRAFT_CUDA_SDK = $env:CUDA_PATH.Replace('\','/')
$env:MOSAICRAFT_CUDNN_SDK = "$($PWD.Path.Replace('\','/'))/build/tools/cudnn-9.28.1.4"
$env:VCPKG_ROOT = "$PWD/build/tools/vcpkg"
$deps = "$PWD/third_party/vcpkg_installed/smart-crop-cuda"
cmake -DMODE=Install -DSMART_CROP=ON -DSMART_CROP_CUDA=ON -P cmake/PrepareRelease.cmake
# 独立构建，不复用 CPU 构建缓存。
cmake --preset windows-x64 -B build/windows-smart-crop-cuda -DVCPKG_MANIFEST_INSTALL=OFF `
  "-DVCPKG_INSTALLED_DIR=$deps" -DMOSAICRAFT_CUDA=ON -DMOSAICRAFT_SMART_CROP=ON `
  -DMOSAICRAFT_SMART_CROP_CUDA=ON -DMOSAICRAFT_BUNDLE_RUNTIME=OFF `
  "-DCUDAToolkit_ROOT=$env:MOSAICRAFT_CUDA_SDK" `
  "-DMOSAICRAFT_SMART_CROP_MODELS_DIR=$PWD/build/smart-crop-models/prepared"
cmake --build build/windows-smart-crop-cuda --config Release --target mosaicraft MosaicraftWebUI
cmake --install build/windows-smart-crop-cuda --config Release --prefix build/windows-smart-crop-cuda/local
```

从本地安装运行前，Windows 在 `PATH` 加入 `$deps/x64-windows-release/bin`、SDK 的 `bin/x64`、cuDNN 的 `bin/x64`；Linux 使用 `linux-x64` preset，并按 SDK 布局设置 `LD_LIBRARY_PATH`。CUDA 版是本地验证构建，不是可再分发的安装包。指定 `--crop-device cuda --json` 后，只有图中卷积已选择 CUDA 执行器才接收输出。排查回退时，可设置 `OPENCV_LOG_LEVEL=INFO` 查第一个不支持的算子。

**性能与发布门槛：**先复验两类正例，逐张核对 CPU 已保全的标注主脸没有被 CUDA 新切断，再测试不同尺寸连续切换、无卡、缺库、显存不足和部分输出。按模式分别运行 `python scripts/bench_smart_crop_cuda.py <cli> <input> <new-work-dir> --mode smart-anime`（真人替换为 `smart-real`，Python 3.11+ 仅用于验收）。脚本交错三轮，比较整条流程的中位吞吐，要求实际后端正确、零失败且比值至少 1.5；记录逐次模型耗时、设备级采样显存、输入 SHA-256 和完整 CLI 日志。显存采样含桌面与其它进程，可能漏掉瞬时峰值，不等同于进程精确峰值。正式比较时应排除后台负载，动漫输入包含 HighLikes 的 96 张样本与 `6534×8802` 最大图；真人用独立标注样本与同等级大图。开发机短测通过后再隔离复跑 HighLikes 全量；已有 CPU 全量任务不停止。

cuDNN 分发和独立验收的说明适用于早期 Windows CUDA 包。现行 Windows/Linux 正式包的 CUDA 路径使用 CUTLASS，与 Vulkan 推理同包分发。[当前打包入口](../../../development/building/packaging.md#cmake-发布入口) · [早期 cuDNN 发布证据](../verification/smart-crop-release-evidence.md)

#### 自动策略变更前的 Windows 开发基线（2026-11-24）

RTX 4060 Laptop 8188 MiB、驱动 621.14、CUDA 13.5.37、cuDNN 9.28.1.4。原生 OpenCV 5.1.0 未补丁时三个图都因 `Resize`/`Resize2` 整图回落；补入设备 Resize 和主机生成的动态坐标轴后，前向结束时 U²-NetP 119/119、YuNet 53/53、DeepGHS 64/64 个卷积在 CUDA。真人与动漫分别在同一会话正反切换形状，DeepGHS 的动态网格随输入变化。两份独立标注的偏侧正例均以输出像素复核保全主脸。真人三个衍生尺寸也与原尺寸 CPU 结果逐字节相同。

| 输入 | CPU 中位墙钟 / 张每秒 | CUDA 中位墙钟 / 张每秒 | 中位吞吐比 | CUDA 设备级采样峰值 | 失败 |
|---|---:|---:|---:|---:|---:|
| 动漫：HighLikes 96 张 + `6534×8802` 原图 | 316.02 s / 0.307 | 27.75 s / 3.495 | 11.39× | 7617 MiB | 0 |
| 真人：同一照片和四张衍生图（最大 `6534×8802`） | 13.36 s / 0.374 | 2.87 s / 1.741 | 4.65× | 5662 MiB | 0 |

每个配置各三轮、`180×320`、一个会话。两个模式每轮 CPU/CUDA 输出逐字节相同，参加测试的输入 SHA-256 未变。U²-NetP / 人脸适配器耗时中位数（整批累计，含预处理和解析）：动漫 CPU 92.81/211.14 s、CUDA 2.83/14.61 s；真人 CPU 5.04/6.25 s、CUDA 0.11/1.17 s。采样值含桌面与其他进程；既有 HighLikes CPU 批次未停止，因此结果不是独占机器的正式性能报告。真人样本同源，不能替代独立真人质量评审。

隐藏 GPU 和使用未补算子的 DLL 都在创建输出前明确失败，未降级。移除开发运行环境中的 cuDNN 路径时，Windows 加载器以 `0xC0000135` 拒绝启动，未生成输出；此情况下程序本身无法返回 JSON。真实显存耗尽后的部分输出、Linux GPU 和无 Toolkit/cuDNN 的离线解包尚未验收。

### 真人与动漫原尺寸推理复验

- Windows x64 OpenCV 5.1.0 智能版原生构建通过 7/7 项 CTest，安装目录的 CLI 从另一工作目录运行，两种模式都保全了各自偏侧正例的人工标注主脸。HTTP API 两路实际完成推理，三种非法用法仍返回 `400`。
- 从同一人工标注真人正例制作三张不同尺寸的偏侧图（`1603×541`、`4299×2069`、`1327×639`），同批提交以验证尺寸切换。原尺寸 YuNet 检测到 3/3 张，输出像素与包含完整标注的裁剪窗口一致；旧版最长边 640 检测到 0/3 张。隐式中心、显式中心与旧版中心输出逐字节一致，原图未变。样本源自同一正例，不代表三张独立照片。新真人批次约 4 秒，峰值工作集约 998 MiB。
- 动漫原尺寸实现复跑同一 HighLikes 分层抽样 96 张，`180×320`：96/96 张都生成输出，中心裁剪与旧版逐字节一致，原图哈希未变。动漫智能模式检测到 67 张、移动 33 张；按原尺寸模型框复算，能放进窗口的 63 个主脸中，中心保全 51 个，智能保全 63 个。改用旧版固定输入的检测框作为参照，旧版保全 73 个，新版保全 69 个；说明两种输入会漏检或选择不同人脸，不能据此宣称原尺寸全面胜出。这些数据不是独立人工标注，也不代表全库。
- 该动漫批次约 168 秒，峰值工作集约 3.12 GiB，运行时有其他构建和测试任务，不作为独立性能基准。合并两种原尺寸方案后，在最终安装树复测该批最大原图 `4299×6068`（对齐至 `4320×6080`），输出与动漫批次逐字节一致；该图未达可靠人脸阈值。

本轮自动设备策略的复验、缺失证据及实际放行状态见[发布证据](../verification/smart-crop-release-evidence.md)。


### CUDA I/O 流水线：开发机基准

Windows x64 CUDA 智能版的 `smart-real` 和 `smart-anime` 已分别通过门槛，默认使用流水线。设 `MOSAICRAFT_SMART_CROP_PIPELINE=1` 可显式请求流水线，`=0` 为两类强制串行。流水线要求启动时预检选中 CUDA、至少 8 个输入且应用线程预算至少为 3。单会话流水线中，读图解码和输出保存各使用一条线程，原图按输入顺序推理。`auto` 遇到可恢复的 CUDA 故障时可改用 CPU。读、写接力槽各保留一张、各有 128 MiB 缓冲额度。超额度图片独占处理。额度不含编解码临时内存、DNN 工作区或显存。

```text
python scripts/bench_smart_crop_cuda.py <cli> <input> <new-work-dir> --mode smart-anime --study pipeline
python scripts/bench_smart_crop_cuda.py <cli> <input> <new-work-dir> --mode smart-anime --study hybrid
```

`pipeline` 对比同一 CLI 的串行／流水线；全量成对复验用 `--rounds 1 --timeout 5400`，不能用单轮代替样本三轮。`hybrid` 额外需要 Pillow，把 5%／10% 的输入像素工作量分给 CPU（不分配最大档），限制 CPU 子进程的 OpenCV 并行线程数并把较慢子进程的尾部也计入墙钟。两套试验都逐文件对比 SHA-256，记录 Windows 进程峰值工作集和设备级采样显存；混合工作集使用两个子进程各自峰值之和作为上界。混合试验不改变生产调度。

运行流水线或显式设置开发开关时，`smartCropPipeline` 报告实际路径（0 或 1）。`smartCropReadDecodeMs`、`smartCropCropMs`（含推理）、`smartCropEncodeWriteMs` 是各阶段累计时间，`smartCropWaitInputMs`／`smartCropWaitOutputMs` 是协调线程的等待时间；阶段时间有重叠，不能相加作为墙钟。


2026-11-24，Ryzen 9 7940H／RTX 4060 Laptop 8 GiB（驱动 621.14），同一个 Windows x64 CLI、`180×320`、3 个应用线程，既有 CPU 全量任务结束后进行开发机对照：

| 输入 | 串行 CUDA 墙钟 | 流水线墙钟 | 缩短 | 流水线最大新增工作集 |
| --- | ---: | ---: | ---: | ---: |
| 真人 32 张独立照片 | 7.93 s | 6.62 s | 16.5% | 1.05 MiB |
| HighLikes 97 张（含 6534×8802 原图） | 19.39 s | 15.58 s | 19.6% | 0.66 MiB |
| HighLikes 200 张分层复验（含最大原图） | 34.57 s | 26.29 s | 24.0% | 0.63 MiB |

真人 32 张和动漫 97 张各跑三轮，表中取中位数。动漫 200 张复验替代原定的 12,340 张全量成对验证：按原图像素数排序（相同像素数用原文件顺序），从首尾之间等距取 200 个秩，按原文件顺序跑一组串行／流水线。两路各输出 200 张，输入 SHA-256 不变、文件名和输出 SHA-256 完全一致、零失败，`6534×8802` 最大图未出现 OOM。设备级采样显存峰值为 6132／6110 MiB（含桌面占用）。流水线推理累计 23.24 s，等待输入 0.45 s；串行推理累计 23.41 s，提速主要来自把读图、写盘与推理重叠，不是推理本身变快。未完成全量成对验证，不将样本提速外推为全库实测。

其他对照也保持输入不变、输出 SHA-256 一致、零失败。另用真人 8 张（含 6534×8802 压力图）对照，未出现 OOM。32 张真人输入来自 Wikimedia Commons 标注为美国国会作品公有领域的肖像，一人一张；这是性能集，不是独立的主脸质量审核。图片、来源清单及原始报告只存于本地 `build/smart-crop-cuda/pipeline-study-20261124-163502/`。

同批 97 张再做三轮分工：纯 CUDA 流水线 16.29 s，CPU 分得 4.94% 像素（24 张）时为 22.54 s，分得 9.85% 像素（36 张）时为 34.91 s。两档结果均保持输出字节一致，但都因为总时间变长、工作集上界增加超过 512 MiB 而不采纳。

### 同卡 CUDA 会话调优

Windows x64 CUTLASS 构建的真人和动漫智能裁剪在 `--crop-device auto` 下默认在线选档，适用于独立归一化和新建图库。`--crop-cuda-sessions auto|1…8` 也可手动指定目标，优先于 `MOSAICRAFT_SMART_CROP_CUDA_LANES`。`1` 选择原有单会话，旧的环境变量 `=2` 仍有效。`MOSAICRAFT_SMART_CROP_PIPELINE=0` 强制串行。搜索上限受 SM、应用线程和显存约束。启动估算和运行时派发都留出固定的 256 MiB 显存安全余量。派发时按补齐到 32 的倍数后的尺寸估算逐图显存。并发预算不足时，等待已有推理释放预约后立即复查。单图仍无法通过估算时，释放空闲的额外会话，再由主会话独占尝试。解码队列的主机内存额度仍适用。

少于 128 张的自动任务直接使用单会话。128–1,023 张比较单、双会话，至少 1,024 张可逐档测试到上限。调优使用正常生产输入，最多占四分之一，且至多 2,048 张。较长任务选择达到最高有效写出吞吐 97% 的最小档。缓存位于 `%LOCALAPPDATA%/Mosaicraft/cuda-crop-tuning.sqlite3`，为相似负载提供优先试档。`--crop-cuda-retune` 跳过缓存读取，完成后仍可记录新的有效结果。

真人智能建库默认使用渐进选档。Ada 显卡上的动漫智能建库在 128–1,023 张时也使用渐进选档。该策略优先短窗复验可信档案，再根据当前负载和吞吐试探相邻档位。可用 `MOSAICRAFT_BENCH_CROP_TUNER=legacy|progressive` 对照两种策略。

实验策略 `MOSAICRAFT_BENCH_CROP_TUNER=online` 适用于 Windows CUTLASS 的 FP32 自动会话，在独立归一化和新建图库中均可对照。生产默认沿用原来的选择。在线策略从单会话起步，用实际交付速度和有效并发评估相邻档位。被显存、解码或写出限制的窗口允许复试。读入继续使用有界队列，推理可有限地越过暂时放不进显存的队首，输出和建库交付按原序号进行。在线档案与旧档案使用不同的兼容键，`--crop-cuda-retune` 跳过档案读取。

`--study cuda-sessions` 可对照通用与同卡单会话、固定双会话及各自动策略。独立归一化以文件哈希和裁剪框验证输出。添加 `--session-operation build --session-build-backend cuda` 会测到新建库提交完成，并校验库内图片哈希、逻辑记录和实际特征后端。模板 CUDA 的 LAB 浮点原子累加可能因执行顺序出现舍入差异，逐项绝对容差为 0.001，其他字段按原值核对。`sessionGate` 给出在线档对最佳可行固定档和旧自动档的墙钟比值。使用 `--session-threads 8` 可固定对照的应用线程预算。 全量复测可用 `--session-reference auto --session-count online` 仅比较旧默认和在线档。归一化中的 PNG 跨版本写入设置应通过同一二进制保持一致。


同卡调度沿用原始输出编号。并发 OOM 会收束并降低会话上限，然后在主会话重试。`smartCropCudaMaxSessions`、`smartCropCudaOptimalSessions` 和 `smartCropCudaPeakActiveSessions` 分别记录搜索上限、选定档位和峰值实际并发。`smartCropCudaLaneOverlapMs` 计量至少两条推理线程重叠的时间。`smartCropCudaMemoryThrottles`、`smartCropCudaLaneRetries` 和 `smartCropCudaTuningImages` 用于检查限流、重试和调优消耗。

调优档案按真人、动漫以及归一化、建库独立记录。建库调优包含素材写出和特征管线背压。裁剪结果按源图编号交付，PNG 可复用裁剪像素，有损素材使用实际写出字节的解码像素。`smartCropCudaFeatureReserveBytes` 表示给同卡特征提取预留的显存，`smartCropCudaPeakReservedBytes` 表示裁剪调度器的峰值预约估算。实际显存使用可在建库时用 `--resource-monitor` 采样。

```text
python scripts/bench_smart_crop_cuda.py <cli> <混合尺寸输入> <新报告目录> --mode smart-anime --study cuda-sessions --session-count 2 --session-count 4 --session-count auto --rounds 3
python scripts/bench_smart_crop_cuda.py <cli> <真人输入> <新报告目录> --mode smart-real --study cuda-sessions --rounds 3
python scripts/bench_smart_crop_cuda.py <cli> library/HighLikes <新全量报告目录> --mode smart-anime --study cuda-sessions --session-count auto --rounds 1 --timeout 5400
```

`cuda-sessions` 始终以单会话为基准，按变体记录墙钟、整卡采样显存、实际并发、裁剪框和输出 SHA-256。按机器的线程与显存条件选择固定档位。历史 `same-cuda` 仍可用于单、双会话对照。

流水线的 `smartCropWaitDecodeMs` 记录没有可执行的推理输入、且读图线程仍在读取或解码时的墙钟等待。多会话的 `smartCropCudaMemoryThrottles` 按遇到显存准入延迟的图计数，`smartCropCudaMemoryWaitMs` 汇总从首次准入失败到派发的时间，`smartCropCudaMemoryExclusiveImages` 记录需要主会话独占尝试的图数。

在带 CUDA 计时补丁的 CUTLASS 构建上，设置 `MOSAICRAFT_SMART_CROP_CUDA_TIMING=1`，运行归一化或建库并查看 `--json` 中的以下指标。

| 指标 | 计时范围 |
| --- | --- |
| `smartCropCudaUploadDeviceMs` | CUDA 事件测得的输入及中间张量 H2D 拷贝时间，覆盖常规和融合上传 |
| `smartCropCudaUploadSubmitMs` | 主机提交 H2D 调用的耗时，包含驱动暂存开销 |
| `smartCropCudaSyncWaitMs` | 主机在 DNN 已有的 CUDA 流同步点等待的时间，可能包含尚在执行的计算或拷贝 |
| `smartCropCudaDownloadMs` | 张量 D2H 拷贝调用占用主机的时间 |

`smartCropCudaTimedImages`、`smartCropCudaUploadCopies`、`smartCropCudaTimedUploadCopies` 和 `smartCropCudaSyncCalls` 可核对覆盖范围。CUDA Graph 捕获里的拷贝可能没有设备计时。不同会话的活动会重叠，主机等待也会和设备拷贝重叠，各项累计值不能相加作为 GPU 空闲或整批墙钟。CUDA 事件复用既有的同步点读取，不为计时单独等待设备。

2026-11-29 在 RTX 4060 Laptop 8 GiB 上对照 192 张公开真人肖像，8 个应用线程，每档 3 轮。混合尺寸组保留 3 张超过 400 万像素的原图。同尺寸组使用 `450×550` 版本。每个用例的输出哈希和裁剪框一致。建库的逻辑记录与整数特征一致，CUDA 浮点特征最大绝对差为 `0.000229`。 [肖像来源](https://github.com/unitedstates/images)

| 真人用例 | 固定 1 会话 | 固定 2 会话 | 自动 |
| --- | ---: | ---: | ---: |
| 混合尺寸归一化 | 7.59 s | 5.76 s | 7.51 s |
| 同尺寸归一化 | 6.08 s | 4.75 s | 6.18 s |
| 混合尺寸新建图库 | 9.32 s | 5.97 s | 7.69 s |

上述自动档在试档期间实际并发达 2 个会话，测完后选择了单会话。另验 24 张的小任务直接走单会话，将同尺寸肖像循环至 1,024 张时，默认自动档选中双会话，完成全部 CUDA 推理，真人调优档案与已有的动漫档案分开保存。

### DeepGHS CUDA 输入试验

带 `smart-crop-cuda-input.patch` 的 CUTLASS 构建默认让 DeepGHS 使用 `fused`。它上传 8 位 BGR，在 DNN 的同一条 CUDA 流上生成 FP32 RGB 张量。可用 `MOSAICRAFT_SMART_CROP_CUDA_INPUT=legacy|pinned|fused` 指定路径。`pinned` 使用 OpenCV 在 CPU 上转换张量，复用页锁定的 FP32 上传缓冲。`pinned` 和 `fused` 适用于补齐后至多 400 万像素的三通道 8 位输入。超出适用范围或无法分配暂存缓冲时使用 `legacy`。`smartCropOptimizedCudaInputs` 记录优化路径的使用次数。

```text
python scripts/bench_smart_crop_cuda.py <cli> <混合尺寸输入> <新报告目录> --mode smart-anime --study cuda-input --rounds 3
python scripts/bench_smart_crop_cuda.py <cli> library/HighLikes <新全量报告目录> --mode smart-anime --study cuda-input --cuda-input-variant fused --rounds 1 --timeout 5400
```

`--cuda-input-lanes 1` 可固定使用单会话做独立对照。HighLikes 全量对照中，`fused` 耗时缩短 5.65%，输出文件哈希与裁剪框一致，采样显存峰值的相对增量增加 542 MiB。 [全量对照记录](../performance/cuda-preview-f928d4861.md#highlikes-全量-cuda-输入对照)

### CUTLASS CUDA 卷积精度试验

`MOSAICRAFT_SMART_CROP_CUDA_PRECISION=fp32|fp16|tf32` 默认使用 `fp32`。FP16 支持明确识别的 RTX 20 及支持矩阵指令的后续目标，TF32 从 SM 8.0 起尝试。两个候选都用 FP32 累加和输出。通道对齐的普通 3×3 卷积及步长为 1、无填充的 1×1 GEMM 尝试 Tensor Core，设备、形状、对齐或资源不符合条件时使用 FP32 CUDA 算子。

```powershell
python scripts/bench_smart_crop_cuda.py <cli> <输入目录> <新报告目录> --mode smart-real --study cuda-precision --precision-fixtures <标注根目录>
python scripts/bench_smart_crop_cuda.py <cli> library/HighLikes <另一新报告目录> --mode smart-anime --study cuda-precision --precision-fixtures <标注根目录> --timeout 7200
```

同一个二进制轮流执行三种精度，以整批墙钟和显存采样对照。独立诊断使用交替尺寸样本，当中包含最大图，并记录每个模型实际使用的卷积类型与精度、FP32 显著图、人脸框和裁剪框。标注根目录使用模型锁中的两份 `positive.png`。指定该目录后，脚本检查检测框中心落在标注主脸内、裁剪完整保留标注范围，并用输出像素确认实际裁剪。编译可确认内核生成，实卡输出和性能由这些测量验证。

### CUDA 卷积权重复用（2026-11-24）

OpenCV 5 新图引擎在尺寸切换时会重建 `Conv2` 节点；尺寸相关的 cuDNN 描述符需要重建，固定卷积权重和偏置不需要再次上传。补丁让每个 FP32 cuDNN 卷积执行器各持有一份设备权重，跨尺寸复用；权重版本变化或会话销毁会清空。不缓存旧尺寸节点，不改卷积算法选择、模型、尺寸、裁剪顺序或恢复策略。

使用此补丁构建的新版本中，真人和动漫只要选中 CUDA FP32，就默认启用权重复用；不要求启用 I/O 流水线。设 `OPENCV_DNN_CUDA_REUSE_CONV2_WEIGHTS=0` 可回退，设为 `1` 可显式开启。CPU 和中心裁剪路径不变。已发布的 v1.15.16 不含此补丁。

```text
python scripts/bench_smart_crop_cuda.py <cli> <input> <new-work-dir> --mode smart-anime --study weights
```

用包含此补丁的 Windows x64 构建，两路都强制使用 CUDA 流水线。脚本显式设置开关，交错三轮，记录同一 CLI 和 DLL 的 SHA-256，对照墙钟、输出 SHA-256、工作集以及设备级采样显存。脚本仍用原试验判据：至少 5% 墙钟收益、逐文件字节一致、零新增失败、峰值工作集最多增加 512 MiB；它不决定程序默认值。

RTX 4060 Laptop 上，同一批 HighLikes 24 张混合尺寸图做了两组三轮对比，中位墙钟分别从 **6.71 s 降至 5.03 s（−25.0%）**、从 **6.28 s 降至 5.14 s（−18.1%）**。24 张输出 SHA-256 与基线完全相同，输入未变、零失败，最大新增进程工作集约 0.30 MiB。真人另取 8 张做一轮回归，两路输出逐字节一致，不作为真人性能验收。启用实验开关的 CUDA 构建通过 7/7 项 CTest。

单次同输入 Nsight 对照中，`cudaMalloc` 从 3,773 次降至 598 次，`cudaFree` 从 3,777 次降至 602 次，主机到设备上传从 1,132 MiB 降至 845 MiB。内核次数未变；CUDA API 累计时间可能含同步，不能直接换算为墙钟收益。

上述短测时有其他 GPU 负载。另一项把动漫补边和张量转换移到读线程的实验，在同批三轮中位由 6.43 s 变为 6.48 s，未保留实现。

后台 GPU 重负载退出后，继续使用同一候选 CLI/DLL、`180×320`、3 个应用线程，在同一输入上交错三轮。两路都是严格 CUDA 流水线：

| 样本 | 现有流水线中位 | 权重复用中位 | 墙钟缩短 | 最大配对新增工作集 | 设备级采样显存峰值（现有 → 复用） |
| --- | ---: | ---: | ---: | ---: | ---: |
| HighLikes 200 张，含 `6534×8802` 最大原图 | 31.80 s | 26.05 s | **18.1%** | 0.34 MiB | 6205 → 6258 MiB |
| 32 张独立真人照片 | 6.53 s | 6.25 s | **4.3%** | 1.20 MiB | 3400 → 3313 MiB |

动漫三轮配对分别为 `26.55 → 26.11 s`、`31.80 → 26.05 s`、`32.11 → 23.54 s`，每轮均更快，但幅度有波动。人脸阶段累计中位由 22.81 s 降至 17.02 s。两种模式所有轮次均为零失败、零 CPU 回退，输入 SHA-256 不变，输出文件名和 SHA-256 也与此前流水线报告一致。最大动漫图每轮均成功、无 OOM；未跑全库，显存采样也不等同于进程瞬时峰值。

启用候选开关再做真人 8 张回归：可见 GPU 时 `auto` 与严格 CUDA 输出一致；隐藏 GPU 时严格 CUDA 失败且不创建输出目录，`auto` 退到 CPU，输出与显式 CPU 一致。这验证的是启动阶段回退，不是真实运行中 OOM。动漫达到原试验门槛；真人的 4.3% 低于原门槛，但复验输出和内存均通过，仍采用该优化。报告和时间线留在 `build/cuda-crop-profile-20261124/`。

切换默认值后，不设置开关重跑动漫 200 张、真人 32 张，输出 SHA-256 均与旧路径相同，没有新增失败。Nsight 短测中，未设置开关与显式 `=1` 的 `cudaMalloc` 次数一致，动漫 24 张均为 598 次、真人 8 张均为 480 次；显式 `=0` 分别恢复为 3,773 和 1,328 次。三种设置的短测输出逐字节一致。默认行为的报告位于本地 `build/cuda-crop-profile-20261124/default-enabled/`。

## HighLikes 完整建库复测（2026-12-07）

Windows x64 CUTLASS，Ryzen 9 7940H、RTX 4060 Laptop 8 GiB，12 个应用线程，输出 180×320。使用原尺寸人脸初检、FP32、自动 CUDA 裁剪会话与 CUDA 模板特征。每轮新建图库，以进程墙钟计时，包含输出写入、特征提交和颜色重排。

分块读取素材（`5353cb5`）相对 `6a860d9` 的全量建库墙钟为 1,279.67 → 1,222.77 秒（−4.45%），等待读图供给从 81.19 降到 18.90 秒。两版各跑一轮。

随后以 `5353cb5` 比较大图 BGR 上传缓冲复用。候选每会话可缓存约 23 MiB，仍受显存准入限制。小批量测试以交错运行的中位数计。全量重新跑相同基线，候选和基线各一轮。

| 输入 | 基线 | 大图缓存候选 |
| --- | ---: | ---: |
| 47 张大图，固定单会话，各 3 轮 | 9.59 秒 | 9.57 秒 |
| 1,024 张混合图，自动会话，各 2 轮 | 79.54 秒 | 78.71 秒 |
| 14,714 张原图，自动会话，各 1 轮 | 1,211.54 秒 | 1,224.22 秒 |
| 全量整卡显存采样峰值 | 6,099 MiB | 7,437 MiB |

全量墙钟增加 1.05%，显存准入拒绝次数从 1,291 增至 2,182，候选撤回。整卡峰值包含桌面及其他进程。两轮均处理全部输入，去重后入库 14,482 张，素材 SHA-256、最终路径、颜色排序键及 14,625 条 ROI 一致。两库通过 SQLite 完整性与外键检查，零警告、CUDA 裁剪回退、重试和设备故障。47 张大图使用 CPU 模板特征复验时，图库逻辑行哈希完全一致。候选通过原生 CTest 8/8。

1,024 张图上，默认自动、渐进自动与固定单会话各交错两轮，中位墙钟分别为 79.42、79.64、78.67 秒。512 张的主机队列对照，1 GiB 和 512 MiB 分别为 40.87 和 40.67 秒。显著性预处理改为直接写入平面、使用页锁定上传及读图前按文件长度预留内存，在混合图上均未测得加速。真人双模型并行只在由两份照片衍生的 24 张图上验证，墙钟从 1.74 降至 1.69 秒。上述试验保留现有策略，逐轮记录位于本地 `build/smart-crop-performance-20261207/`。

### 建库读线程提前进行等比缩放

在同一台 RTX 4060 Laptop 上对照 `a19635c` 的运行代码。Windows x64 CUTLASS，`180×320` 输出，12 个应用线程。读图线程完成解码后，在读槽剩余额度内提前调用原有的 `INTER_AREA` 等比缩放，单张额外缓冲限为 4 MiB。原图继续用于 FP32 人脸与显著性推理，裁剪使用同样的候选位置和排序规则。主机队列对两份像素缓冲都计费，超过预算的图片走原有路径。

| 样本 | 每版轮数 | 基线墙钟中位数 | 候选墙钟中位数 | 耗时降幅 |
| --- | ---: | ---: | ---: | ---: |
| 192 张混合动漫，原型，固定单会话 | 3 | 15.39 秒 | 13.75 秒 | 10.6% |
| 1,024 张混合动漫，自动选档 | 2 | 79.47 秒 | 71.26 秒 | 10.3% |
| 47 张大图，固定单会话 | 2 | 9.76 秒 | 8.81 秒 | 9.7% |
| HighLikes 全部 14,714 张，自动选档 | 1 | 1,208.08 秒 | 1,112.10 秒 | 7.94% |

1,024 张的读图供给等待中位数从 0.84 秒增至 3.67 秒，完整建库仍节省 8.21 秒。47 张大图切换到 CPU 模板特征再对照，两库的逻辑行 SHA-256 一致。原生 CTest 使用较短的临时路径复跑通过 8/8，首轮 DeepZoom 测试在准备临时源瓦片时报访问被拒绝。

HighLikes 全量先跑候选，再跑基线，两轮均入库 14,482 张。吞吐由 11.99 提升至 13.02 张/秒，节省 95.98 秒。读图供给等待由 18.64 增至 85.84 秒，整卡显存采样峰值由 6,127 降至 6,113 MiB，进程工作集采样峰值由 2,620 降至 2,604 MiB。两轮均无警告、CUDA 重试、回退或设备故障。

运行前后核验了全部原图 SHA-256。两库的 14,482 个素材逐文件 SHA-256、14,625 条有序 ROI、文件路径及颜色排序键完全一致，SQLite `integrity_check` 和外键检查均通过。CUDA 模板特征的 Lab 和 Grid 最大绝对差分别为 0.00007629 和 0.00141907。逐轮 JSON 与一致性检查位于本地 `build/smart-crop-performance-20261207/r6-highlikes-full/`。

同轮也检查了模型输出与下游阶段。96 张图的 DeepGHS 网格原型仅为过置信度阈值的候选重建坐标，逐图素材与 ROI 一致，单对墙钟为 8.02 → 8.42 秒。96 张图的 U²-NetP 单输出原型将两个模型合计的 CUDA 下载计时从 104.38 降至 47.44 ms。正常并行的 192 张对照中，三轮墙钟中位数为 13.85 → 13.70 秒，逐对结果有快有慢。两种原型均撤回。192 张基线的模板 CUDA 特征提取约 0.24–0.28 秒，数据库批提交约 1–2 ms，未观测到特征队列容量等待。

### 大内存档位扩大建库预读窗口

以 `5662a03` 为基线，沿用上述 Windows x64 CUTLASS 实机、12 个应用线程、180×320 输出和 FP32。192 张混合动漫图的两轮读线程剖析中，读取与解码累计约 6.5 秒，提前缩放累计约 1.9 秒。约 0.45 秒的读图供给等待全部出现在 800 万像素以上的 JPG 或 PNG。保持主机队列的字节预算与有序交付，只在建库选择 1 GiB 队列档位时将预读项目数上限从 8 提到 24，并为受影响的自动选档使用新的缓存键。

| 样本 | 每版轮数 | 基线墙钟中位数 | 候选墙钟中位数 | 读图供给等待中位数 |
| --- | ---: | ---: | ---: | ---: |
| 192 张混合动漫，固定单会话 | 2 | 13.91 秒 | 13.58 秒 | 0.45 → 0.15 秒 |
| 1,024 张混合动漫，自动选档 | 2 | 72.33 秒 | 68.73 秒 | 3.89 → 0.14 秒 |
| HighLikes 全部 14,714 张，自动选档 | 1 | 1,114.16 秒 | 1,073.90 秒 | 85.59 → 47.68 秒 |
| 135 张 JPG，固定单会话 | 2 | 10.09 秒 | 10.16 秒 | — |

192 张和 1,024 张使用预读窗口原型。1,024 张两对耗时各为 72.62 → 68.84 秒、72.05 → 68.62 秒。正式版全量先跑候选，再跑基线，墙钟缩短 3.61%，以去重后的入库数计，吞吐从 13.00 提升至 13.49 张/秒。进程工作集采样峰值从 2,643 增至 2,677 MiB，整卡显存从 6,100 增至 6,147 MiB。1,024 张试验中两轮最高工作集从 1,982 增至 2,114 MiB。

在同一批 192 张混合图上，独立缩放线程的中位墙钟为 13.84 秒，有待推理任务时才提前缩放为 13.74 秒。两者接近基线。87 张 180×320 高压缩 PNG 试验中，仅扩大窗口为 6.98 秒，加入一个或两个编码线程分别为 6.72 秒和 6.72 秒，各跑两轮。保留扩大预读窗口这一项。

全量两版均入库 14,482 张，零警告、CPU 裁剪回退、CUDA 重试和设备故障。原图运行前后 SHA-256 一致。素材逐文件 SHA-256、最终路径、确定性特征与 14,625 条有序 ROI 一致。两库通过 SQLite `integrity_check` 和外键检查。CUDA 模板特征 Lab 和 Grid 的最大绝对差分别为 0.00006104 和 0.00102234。`014329.png` 有 1 条颜色排序键差异。同一基线二进制在上一轮全量中也产生过该行的另一取值，候选与上一轮基线的所有颜色排序键一致。

47 张大图、19 张含损坏图和重复素材的 WebP 分别用 CPU 模板特征复验，两侧图库逻辑行 SHA-256 一致。WebP 两侧均入库 17 张并报告同一条跳过警告。原生 CTest 8/8 通过。逐轮 JSON、输入校验和排序键复核保存在本地 `build/smart-crop-performance-20261207/r7-*`。
