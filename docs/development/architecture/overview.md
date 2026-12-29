# 架构与数据契约

本页描述当前源码的边界。细节以 contracts.json、cli-options.json 和实现为准；旧版本的逐次演进保留在[历史百科](../../archive/history/encyclopedia.md)。

## 应用入口与核心服务

CLI、Web UI 服务端和 Qt 桌面端动态链接同一个 C++17 核心库 `Mosaicraft::Core`。核心库动态链接工程归档库 `mosaicraft_archive`，安装时两份共享库随程序部署。建库、生成、预览、检查、工程和设备服务保留在核心库。CLI 解析命令行参数，Web UI 服务端负责 HTTP、JSON 和任务历史，浏览器通过 HTTP 请求计算。CLI 选项定义集中在 `cli-options.json`。HTTP 端点及请求字段见[接口参考](../../user_guide/reference/api.md)。

Qt 在一个后台线程串行调用核心。前台任务优先，并请求正在进行的启动图库检查尽快释放锁。任务通过 `RuntimeContext` 传递取消、进度和诊断，Qt 按任务 ID 将结果交回界面线程。桌面进程持有一个活动 `EditorSession`，复用匹配结果和候选缓存。总览和参考图共享只读像素，原尺寸贴图保存在临时快照中，由画布按需加载并与其他标签页分配缓存预算。关窗时等待计算和清理，无法中断的驱动调用可能延迟退出。

## 桌面端源码目录

`src/desktop/` 按页面和共享功能组织。主窗口的成员函数分布在多个编译单元中，新增实现时按功能选择目录。

| 目录 | 职责 |
| --- | --- |
| `app/`、`window/` | 应用初始化、主题、主窗口与启动流程 |
| `pages/edit/`、`pages/export/` | 编辑交互、导出设置和输出规划 |
| `pages/library/` | 图库窗口、素材浏览、拼接、设置与图库专用控件 |
| `libraries/` | 各页面共用的图库路径、注册表和文档绑定 |
| `canvas/`、`dialogs/` | 跨页面使用的画布、图像预览与对话框 |
| `tasks/`、`platform/windows/` | 后台任务、进度与历史，以及 Windows 窗口和系统集成 |

Qt Designer 可打开 `src/desktop/ui/` 中的窗口表单。在主窗口的 `workspaces` 中切换 `currentIndex` 可查看编辑页（0）和导出页（1）。素材库配置位于设置窗口的 `librarySettingsPage`。移动自定义控件时，同步更新表单中的 `<header>` 和 `.github/ci_paths.py` 中的测试选择规则。

## 核心源码目录

`src/core/` 按职责组织源码。服务入口和实现放在对应的业务模块中，例如建库从 `library/BuildService.cpp` 开始，生成从 `mosaic/MosaicService.cpp` 开始。

| 目录 | 职责 |
| --- | --- |
| `api/`、`app/` | API 请求解析与 JSON 转换、请求校验、任务管理与历史 |
| `library/`、`normalize/` | 建库与图库维护、图像归一化。数据库读写在 `library/storage/`，智能裁剪在 `normalize/crop/` |
| `features/`、`image/` | 特征提取与索引、图像读取与缓存 |
| `mosaic/` | 生成与规划。匹配策略在 `matching/`，质量分析在 `analysis/` |
| `preview/`、`project/` | 编辑会话与候选预览、工程校验与回导 |
| `output/` | 图像合成、编码与发布。编码器位于 `writers/` 和 `avif/` |
| `runtime/` | 执行上下文、进度、内存和线程预算，平台适配在 `platform/` |

同目录的头文件可直接按文件名引用。跨目录引用从 `src/` 起写，例如 `#include "core/runtime/RuntimeContext.h"`。新增编译单元在所属一级模块的 `CMakeLists.txt` 中通过 `target_sources` 加入 `mosaicraft_core`。修改 CUDA 或着色器共用文件的位置时，还要同步检查 `src/compute/CMakeLists.txt` 中的编译命令和文件依赖。

## 按任务查找实现

下表的目录相对于 `src/`。同一个类的成员函数可以分布在多个 `.cpp` 文件中。

| 任务 | 入口 | 相关实现 |
| --- | --- | --- |
| 图库与拼接 | `desktop/pages/library/MainWindowLibraryPage.cpp` | `MainWindowLibraryCards.cpp` 刷新图库卡片和详情，`materials/` 管理素材模型与委托，`stitch/` 处理拼接预览、独立窗口和导出 |
| 编辑与预览 | `desktop/pages/edit/MainWindowEditor.cpp` | `MainWindowCanvas.cpp` 处理画布交互，`MainWindowPreview.cpp` 和 `MainWindowEditorTasks.cpp` 协调预览与任务。分块加载、预取、视口和绘制在 `desktop/canvas/` |
| 编辑会话 | `core/preview/EditorSession.cpp` | `EditorMaterials.cpp` 管理素材，`EditorFrame.cpp` 合成画面，`EditorCapture.cpp` 保存选图结果和预览素材 |
| 建库与裁剪 | `core/library/BuildService.cpp` | `BuildOrderedBatches.cpp` 和 `BuildTemplateQueue.cpp` 负责两条建库路径，`core/normalize/crop/CudaCropPipeline.cpp` 协调读取、推理和写入 |
| 匹配与选图 | `core/mosaic/MosaicEngine.cpp` | `MosaicSelectionRun.cpp` 处理选图和复用，`MosaicBatches.cpp` 调度批次。索引、设备、特征、评分与扩搜在 `matching/`，统计和报告在 `analysis/` |
| 输出与工程 | `core/output/MosaicOutput.cpp`、`core/project/ProjectService.cpp` | 图像输出的预算、行编码和 AVIF 网格写入分别在 `OutputBudget.cpp`、`MosaicRowWriter.cpp` 和 `avif/`。工程的清单、校验、归档和 HTML 写入在 `core/project/` |
| API 与任务 | `core/api/ApiHandlers.cpp`、`core/app/JobManager.cpp` | `ApiEndpoints.cpp` 定义端点，`ApiRequestParser.cpp` 解析请求。预览任务和服务任务分别在 `PreviewJobs.cpp` 和 `ServiceJobs.cpp` |
| Windows 安装向导 | `desktop/installer/SetupWizard.cpp` | `SetupWizardPages.cpp` 构建页面，`SetupWizardFlow.cpp` 处理导航和安装进度。该目录有独立的 CMake 工程和 `SetupWizardTests` 测试目标 |

一次生成尝试共用 `MosaicGeneration.h` 中的状态。`MosaicBatches.cpp` 管理批次缓冲区和预取线程，等预取完成后再交换缓冲区。新增评分路径时，同步检查 `core/CMakeLists.txt` 中按源文件设置的编译选项。

## 建库与图库读取

建库将解码、归一化和特征提取与 SQLite 批次写入分离。SQLite 保存元数据、全部特征和使用统计；素材本体仍是普通文件，ANN 是可重建索引。图库资源路径相对数据库目录解析，普通命令参数相对工作目录解析。

智能裁剪在归一化时结合显著性与人脸检测移动裁剪窗口。CPU 与 CUDA 由 OpenCV DNN 执行，Vulkan 使用 ncnn。裁剪推理的设备与后续特征提取设备分别选择。[设备策略](smart-crop.md#device-policy)

完整复制图库见[搬移图库](../../user_guide/portable-libraries.md)。版本不匹配时使用原有校验，不通过修改标记绕过检查。

## 生成与选图

1. 预处理目标图，按匹配网格提取 AvgLAB、Grid、TinyImage、边缘密度和 LBP。
2. 沿用既有 ANN 和亮度范围规则生成候选。
3. 计算候选距离，合成权重、历史使用惩罚，再执行邻域处理、排序和随机选图。
4. 将最终排列交给合成与输出流程，成功后记录对应使用情况。

x64 的 HNSW 距离计算按 AVX-512、AVX2、SSE 自动分派，保持四通道浮点累加顺序。已有图库索引使用同一数据布局。

预览与正式生成复用既有选图流程和缓存身份；后端、设备、评分模式及内核版本改变时不能复用不兼容的结果。HTML 工程保存排列与使用资源，render 按固定排列回导，无须重新匹配或访问原图库。

## 计算后端与资源

`src/compute/ComputeBackend.h` 定义设备、能力和会话边界。CUDA 通过适配器保留原工作区和计算实现；PortableCompute 共用 Vulkan/Metal 的预处理、收尾与数据布局，原生缓冲和同步留在各后端内部。

`src/compute/cpu/` 管理 SIMD 距离计算及各指令集的编译选项。`portable/` 保存共享计算逻辑，`vulkan/` 和 `metal/` 各自维护后端及 `shaders/`。CUDA 的特征提取、评分和智能裁剪输入分别位于 `cuda/features/`、`cuda/scoring/` 和 `cuda/crop/`。移动 CUDA 文件时也要检查 `cuda/CMakeLists.txt` 中的 nvcc 命令和显式依赖。Web UI 的尺寸预设取自 `cuda/TemplateFeatureSizes.h`。

任务按批次调度计算，复用任务工作区、图库上传和管线；CPU 线程预算、GPU 暂存和常驻图库分别计量。共享缓冲按同一分配解释，不能重复累加为物理内存。不可取得的指标显示不可用。

后端及回退规则见[GPU 指南](../../user_guide/gpu-backends.md)，精度、同步、预算和验收边界见[四后端实现](portable-gpu.md)。

## 输出与失败边界

单图、HTML、Deep Zoom 和分块输出复用既有规划、编码与发布逻辑。工程及归档先暂存再发布，覆盖按输出所有权检查；批次执行错误不应提交部分图库事务或对外发布不完整工程。取消和运行故障沿用任务生命周期传播。

便携工程仅使用当前内部结构，不设置独立格式版本；其资源校验与目录结构见[便携工程](../../user_guide/portable-projects.md)。

## 版本的唯一来源

软件、API、图库及特征等版本值统一来自根目录 contracts.json。CMake 与代码使用生成值，文档在[版本状态](../../archive/history/releases.md)解释公开状态和兼容边界，不另造一套版本体系。图库版本仍为 1，读端以 `image_features` 表区分 1.15.12 和之前的磁盘布局。

研究、历史测试数量和性能样本分别在[历史档案](../../archive/README.md)与[原始数据](../../archive/test_results/performance/README.md)中维护，不能替代当前回归或准入结果。
