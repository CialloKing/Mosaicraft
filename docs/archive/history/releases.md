# 版本状态

当前[发布流程](../../development/building/releasing.md#release-assets)默认提供 Windows 和 Linux 包。GitHub Actions 的 macOS ARM64 运行器容量不足，Mac 版按需提供，需要最新版本可[自行编译](../../development/building/environment.md#route-b-macos)。历史版本保留各自发布时的附件范围。

本页区分当前源码与公开安装包，详细历史记录见[历史档案](../README.md)。软件与数据版本的唯一来源是根目录 contracts.json；安装后的实际能力以该包 BUILD_INFO.txt、contracts.json 和 --help-all 为准。

## v1.15.51

- AVIF Grid 导出会根据最终选定的素材排列自动分块。单个素材可以独立成块时直接复用，否则在合法的矩形组合中选择独立编码面积最小的方案。搜索无需试编码，输出分辨率保持不变。
- 右边、底边和右下角的图块可以复用可见区域素材排列完全一致的已有图块。文件大小估算和正式导出采用相同的分组规则。有损编码时，裁切边缘的像素可能与单独补边编码略有差异。
- 桌面端、Web UI 和命令行均可限制 Grid 块数，最高 65,280 块。导出时可查看分块优化进度和复用统计，也可在搜索期间取消任务。

## v1.15.50

- 桌面端保存 `.mscproj` 工程时，若预览仍与当前参数匹配，会一并保存预览总览和逐格选图结果。重新打开时先显示总览，再在后台恢复可编辑的预览。缺少目标图或图库时，仍可查看已保存的总览。
- 新版可打开旧版桌面工程。保存后使用新的压缩归档格式，旧版客户端无法读取。需要回到旧版时，请在保存前备份原工程。工程不打包原图和图库。
- 修复了桌面任务历史中峰值数据的显示问题。
- 构建脚本支持包含项目最低基线的新版 vcpkg，以及兼容的新版 OpenCV、CUDA、cuDNN、ncnn 和 Qt。默认下载仍校验文件哈希。

## v1.15.49

- 桌面端在通用设置中提供四档灰色主题和高亮颜色，可预览效果，取消时恢复原配色。编辑页的预览操作栏固定在侧栏底部，导出 AVIF 时可直接展开编码设置。
- Windows 完整卸载时可选择恢复此前由 Mosaicraft 禁用的全机 AVIF 属性处理器。遇到注册项冲突或无效备份时保留现状。覆盖升级不会触发恢复。
- 当前用户和所有用户安装统一使用临时安装缓存。卸载时清理空的 `.mscproj` 关联键并通知资源管理器，保留第三方关联和用户自行放入安装目录的文件。
- Web UI 任务历史随用户或便携目录保存，切换启动目录后仍可查看。旧工作目录中的 `.mosaicraft/history.sqlite3` 不会自动迁移或删除。Windows 卸载时可选择一并清除默认用户目录中的 Web UI 历史。
- Windows CUDA 智能裁剪调优缓存支持便携目录和桌面端的 `--settings-file`。可用 `MOSAICRAFT_DATA_DIR` 指定 Web UI 历史与调优缓存的独立目录。

## v1.15.48

- 桌面端统一了主窗口、图库、编辑、导出和设置页的深灰配色与控件间距。新建工程按钮移至标签栏旁，修复了切换工作区后可能出现两条蓝色下划线的问题。
- 编辑页可以直接切换当前工程使用的素材图库。「关于 Mosaicraft」新增 GitHub 仓库链接。
- Windows 卸载完成后可选择删除应用设置、已登记的图库列表、任务历史以及本地 CUDA 智能裁剪调优缓存，默认保留。素材图库和工程文件不受影响。
- 桌面端和 Windows 安装向导升级到 Qt 6.12.1，默认由 vcpkg 从源码构建 Qt；本地开发仍可通过 `QT_PREFIX` / `Qt6_DIR` 选用自装 Qt（开发 6.5+，部署与安装器 6.10+）以跳过 vcpkg 编译 Qt。修复了移动源码目录后 CMake 编译器探测可能失败的问题。

## v1.15.47

- AVIF 文件大小估算会根据当前选图重新规划。Grid 按需要独立编码的图块抽样，计入所有格位的封装开销。启用底图叠加时，同一素材在不同位置分别估算。
- CLI 和 HTTP API 按最终输出格式校验 AVIF 专用选项。若输出不是 AVIF 单图，传入这些选项会报错。使用脚本批量导出多种格式时，请只为 AVIF 输出传入这些选项。
- 修复部分 AVIF Grid 和 JPEG XL 总览读取未响应取消的问题。Web 预览评分和候选图查询按当前任务的线程设置读取工作图，支持取消，并减少重复读取。

## v1.15.46

- Qt 导出页只保留「HTML 便携工程」。默认导出为文件夹，勾选「打包为 ZIP」后可选仅归档（默认）或 1～9 级无损压缩。「便携工程工具」也支持选择压缩等级。旧工程或任务历史中的独立 ZIP 输出类型不再恢复，需重新选择。
- Qt 和 Web UI 统一用 FP32、FP64 表示评分精度。HTTP API 升至 1.22，CLI 的 `--score-mode` 和 API 的 `scoreMode` 只接受区分大小写的 `FP32`（默认）或 `FP64`，原 `fast` 和 `compatible` 分别改用这两个值。
- Qt 图库覆盖矩阵按色系和 L* 亮度区间配色，同一格的底色不再随素材数量改变。
- Windows 安装向导首页的按钮统一尺寸，支持使用键盘访问键操作。

## v1.15.45

- Qt 编辑页可临时收起右侧参数和候选图面板，全宽预览目标图、成品图或双图对比。展开后保留面板宽度和手动调整的预览视角。
- 改进超大图片缩放时的黑屏问题。新区域加载期间先显示已有图块或总览，连续缩放时取消过期请求，减少 JPEG XL 和 AVIF Grid 重复解码。
- 预览、建库、匹配和导出等任务按可用 CPU、内存和任务量自动分配线程，手动设置的线程上限仍然生效。
- 常规整图解码不再按 1 亿像素或约 2 GiB 文件大小提前拒绝图片。使用 OpenCV 的路径遵循其默认像素限制，实际可读尺寸仍受格式和可用内存影响。
- JPEG XL 和 AVIF 有损导出的默认质量改为 70，保留手动设置和已有工程中保存的质量值。
- AVIF 导出按实际范围选择容器字段宽度，校验 Grid 各块的解码配置，并根据实际 AV1 配置声明兼容性，避免错误标记高等级单图。

## v1.15.44

- Windows 右键单击含大量 Grid 图块的超大 AVIF 时，文件资源管理器可能长时间无响应。可在 Qt「设置 → 通用设置 → Windows 兼容性」中禁用或重新启用 AVIF 属性处理器。CLI 和 Web UI 随附的 PowerShell 脚本共用同一份备份。
- Qt 设置页统一为深色，显示进程实际内存占用。程序内存上限由匹配、预览和导出任务共享，可按物理内存比例设置或自动调整。
- JPEG XL 有损导出并行统计直方图，减少重复扫描和像素拷贝。

## v1.15.43

- AVIF 导出按可用 CPU、内存和图块数量自动分配并发，提升单图和 Grid 导出速度。手动设置的线程数和内存预算继续生效。
- JPEG XL 导出按编码分组分配线程，减少单格或少量大素材拼图的等待时间。大区块并行读取素材并混合底图。
- AVIF 和 JPEG XL 导出预览分批并行缩小，复用编码结束后释放的内存，减少重复解码。默认画质和编码力度保持不变。

## v1.15.42

- CLI、Qt 和 Web UI 支持导入 JPEG XL（含 Level 10）、普通 AVIF 和 AVIF Grid。可将这些格式用作目标图或图库素材，建库时自动归一化为 PNG。
- 超大 JXL 顺序解码，内存不足时使用自动回收的临时文件。AVIF Grid 按需解码相交的图块，并复用指向相同数据且解码属性一致的图像项。
- Qt 和 Web UI 按视口和缩放级别加载目标图块。改进大图解码期间的取消响应及批量归一化进度显示。
- 托管图库扫描不到可用图片时停止新建或覆盖，保留已有记录。Qt 客户端提示检查读取权限及递归扫描设置。
- HTTP API 升至 1.21，新增 `plan.sourceFormat` 和分级预览图块。图库格式仍为 1。

## v1.15.41

- 修复 CUDA 智能裁剪处理超大图片时因卷积网格超限而中断建库的问题（[Issue #6](https://github.com/CialloKing/Mosaicraft/issues/6)）。按网格上限分块计算，不缩小输入图，也不降低计算精度。
- 建库时跳过损坏的图片和不可读的子目录，记录路径与原因。单图推理失败后先重试，重试仍失败时检查新会话；健康检查失败或连续三张图片重试失败时中止。Qt 客户端显示跳过数量和路径。
- 托管图库部分同步时可使用已验证的素材，并保留上一次完整图库，方便处理问题后再次同步。Windows 下重排和清理文件遇到短暂占用时会自动重试。
- 修正实时预览和离线 HTML 工程在图块边界的选格偏差，支持只重试当前窗口内加载失败的图片。离线查看器新增“节省内存”选项，开启目标叠加时优先加载目标图。
- 修正 Web UI 的 AVIF 无损条件说明，补齐构建 libavif 所需的 JPEG 依赖。HTTP API 仍为 1.20，图库格式仍为 1。

## v1.15.40

- Web UI 按创作和图库管理重排导航、表单和任务结果，补齐智能裁剪、网格查询、工程重渲和图库拼接的参数及命令生成。
- 实时预览按原分辨率传输素材和参考图。JPEG、PNG、WebP、BMP 直接发送原文件，其他可解码格式按原尺寸转为 PNG。浏览器位图缓存增至 512 MiB，服务端图片缓存增至 256 MiB，缩放时可复用同一张图。
- Qt 客户端支持设置图库拼接线程上限、素材排名数量和自适应匹配权重及惩罚。工程和任务历史可恢复 AVIF 参数。
- 便携工程重渲始终沿用原随机种子。CLI 的 `--seed` 仅用于新建拼图，HTTP API 升至 1.20，重渲请求须移除 `seed`。图库格式仍为 1。
- 优化 AVIF 码流去重时的读回缓冲。

## v1.15.39

- AVIF 自动分块可沿素材边界规划 Grid，并在当前布局或位置相关效果不适合时回退。CLI、Web UI 和 Qt 可选择分块策略及是否去重。
- 重复素材布局可复用编码结果，逐字节相同的 AV1 码流可共享文件内的数据范围。导出时显示实际策略、编码块数和去重统计。
- HTTP API 升至 1.19，新增 `avifGridPolicy`、`avifDedup` 及相应的规划和任务统计字段。
- 修复退出 Qt 客户端时图库访问已销毁任务队列的问题。

## v1.15.38

- CLI、Web UI、Qt 和 HTTP API 的 AVIF 导出支持自动分块。大尺寸输出可以按原尺寸写为单个 AVIF Grid 文件，编码阶段显示分块进度并支持取消。
- AVIF 支持显式无损以及质量、色度采样、位深和分块参数。HTTP API 升至 1.18，图库格式为 1。
- 重构 Qt 图库管理界面，集中显示图库概览、素材浏览、色彩分析、拼接预览和设置。
- 修复 Windows Qt 客户端启动和打开图库时的首帧白屏，以及打开系统文件选择框和图库管理时的标题栏闪白。
- 修复退出 Qt 客户端时，图库控件访问已销毁的任务队列导致的崩溃。

## v1.15.37

- Windows 正式离线安装器使用 Qt Installer Framework 4.11.1 构建。
- 修复 Windows 主窗口顶部空隙，更新图库管理图标。
- 桌面编解码验收可以识别同一文件的 Windows 短路径和长路径，并在失败时记录输出文件和预览状态。

## v1.15.36

- CLI、Web UI、Qt 和 HTTP API 支持主拼图与工程重渲导出 JPEG XL 和 AVIF。两种格式在质量 100 时逐像素无损。AVIF 超过尺寸或内存预算时返回错误。
- JPEG XL 按矩形直接合成，可根据可用内存自动选择内部缓冲或可定位的流式写出。编码力度默认 3，可设为 1～10。进度按已读取的 8×8 块统计。
- Qt 和 Web UI 每 0.1 秒刷新任务计时，AVIF 等无法提供百分比的阶段也会继续计时。
- 更新至 libjxl 0.13.0、libaom 3.15.3 与新的 vcpkg 基线。GitHub Actions 每周检查 Qt 和 CUDA 之外的依赖更新。
- HTTP API 升至 1.17，新增 `jxlEffort`、JXL 块进度和运行中任务耗时。图库格式为 1。

## v1.15.35

- CLI 新增 `library stitch`，Web UI 新增「图库拼接」，Qt 新增「预览与拼接导出」。三端按图库文件编号以素材原尺寸拼接，支持目标宽高比和自定义列数，末行剩余格位留空。
- Qt 和 Web UI 支持导出前缩放预览。三端可导出 PNG、JPEG、WebP、TIFF，并可随成品保存缩略图。格式超限时提示改选兼容格式。
- HTTP API 升至 1.16，新增图库编号布局预览与异步拼接导出。图库格式仍为 1。

## v1.15.33

- Qt 导入便携 HTML 工程时复用原生画布预览和已保存布局，跳过 Deep Zoom 金字塔生成；素材仍逐项校验，任务取消与阶段进度保持可用。
- 图库追加素材支持智能裁剪，CLI、Web UI/API 与 Qt 共用核心流程，支持真人、动漫及 CPU、CUDA、Vulkan、CUDA + Vulkan 推理策略。
- HTTP API 升至 1.15，追加请求开放 `cropMode`、`cropDevice`、`cudaSessions` 和 `cudaRetune`。图库格式仍为 1。
- Qt 统一图库素材删除操作，并移除高清贴图就绪提示和数量显示。

## v1.15.32

- Qt 基础设置实时显示原图分辨率、分块格数和成品尺寸。目标图预览以原始分辨率加载，与对比模式一致。目标图缩放的总像素上限提高到 100 亿。
- Qt 和 Web UI 为耗时任务补齐阶段进度，覆盖图库构建和检查、导出、覆盖分析、高清贴图及便携工程素材加载。已知总量的阶段显示实测百分比。
- Qt 新建图库支持 CPU、CUDA、Vulkan 和 CUDA + Vulkan 智能裁剪，托管建库复用核心推理策略。macOS ARM64 的 Qt 包启用 CPU 智能裁剪。
- HTTP API 升至 1.14，新增异步图库操作与覆盖分析。图库格式为 1。

## v1.15.31

- Qt 预览并行读取素材、写入快照和合成总览，快照完整后发布预览。总览、画布和换图共用解码素材，首屏按实际视口保留高清像素。
- 预览和导出按主机余量协调缓存和工作内存。CPU 工作池和 OpenCV 共用并发预算，建库和裁剪按资源余量调整调度。预览默认优先可见区域。
- Windows 便携 ZIP 首次运行时复制用户目录中的设置和图库列表，后续使用程序目录中的 `mosaicraft.ini` 和 `libraries.json`。图库文件仍位于原目录。安装版继续使用 Windows 用户目录。
- HTTP API 为 1.13，图库格式为 1。

## v1.15.30

- Qt 预览和导出共享主机内存预算。便携工程校验、贴图写出和 Deep Zoom 金字塔分别预约内存，已驻留的贴图在阶段交接时按实测余量计入。
- 内存紧张时暂停后台高清预取，优先回收闲置标签的缓存，并将压缩素材分批迁移到 `materials.bin`。写入成功后才切换素材位置。
- 高清交接保持原有默认上限。配对实测中扩大额度增加了峰值工作集，中心视口的补载次数保持为零。[桌面内存复验](../test_results/performance/desktop-memory-20261208.md)
- HTTP API 为 1.13，图库格式为 1。

## v1.15.29

- 便携工程回导与导出共享任务内存预算，优先预热重复使用的贴图。导出在系统余量下降时回收贴图缓存，必要时降至零。
- Deep Zoom 按分块访问范围缓存源图，并复用已写出的 JPEG。宽幅样本较同版本 32 MiB 源图缓存快 6.9%，目录产物逐文件一致。[性能复验](../test_results/performance/memory-budget-20261208.md)
- Qt 按可用内存保留素材快照和高清贴图，快照超额部分写入磁盘。匹配与建库按主机余量安排工作区，Web UI 保留已复验的自动预览档位。
- HTTP API 为 1.13，图库格式为 1。

## v1.15.28

- Qt 桌面总览显示合成进度，并用多个 CPU 线程合成。画布优先加载当前视口的高清贴图，合并重绘，并按拖动方向和内存预算预取。
- 预览按内存预算保留压缩素材快照，空间不足时使用磁盘；总览可将已经解码的原尺寸贴图交给画布，减少放大时的重复解码。
- 图库素材校验、便携工程校验和打包减少重复读取。便携工程回导复用校验时解码的贴图，Deep Zoom 导出复用最高分辨率层的源图解码结果。
- HTTP API 为 1.13，图库格式为 1。

## v1.15.27

- 普通 Qt 工程先显示总览，再在后台解码当前视口的高清贴图。素材快照每张只保存一份原始压缩数据，图库同步后旧预览仍可重读。仅修改子图尺寸或原图叠加强度时复用已提交的选图与快照。
- Windows 开发机的 65,000 格单轮对照中，已有预览后开启原图叠加，首绘从 421.86 秒降到 6.00 秒，拖动与缩放绘制 P95 从 20.56 ms 降到 0.94 ms。首次放大到 100% 后，当前视口高清就绪从 35.61 ms 增到 56.28 ms。
- CLI、Web UI 和 Qt 客户端通过动态库共用 Core。Qt 将图库管理放入独立窗口。HTTP API 为 1.13，图库格式为 1。

## v1.15.26

- Qt 新增图库工作区，支持按工程选择图库、新建、追加、同步与覆盖报告。可按图库启用启动后台检查，任务列表显示阶段和处理速度。[快速开始](../../user_guide/quick-start.md#qt-桌面)
- Qt 在进程内执行编辑与图库任务。切换成品和目标图时保留缩放和位置，对比保留目标图原始像素，性能设置可调整预览内存上限。[桌面预览内存](../../user_guide/quick-start.md#qt-桌面预览的内存)
- CUDA 智能裁剪建库重叠读图、推理和编码，满足内存条件的纯 PNG 动漫图库可使用双读图线程。[实测记录](../test_results/gpu/smart-crop-history.md#纯-png-动漫建库并行读图)
- CLI、Web UI 和 HTTP API 移除亮度扰动。HTTP API 升至 1.13，旧请求需删除 `colorAdjust`、`colorStrength` 和 `brightnessJitter`。图库格式仍为 1。[API 参考](../../user_guide/reference/api.md)

## v1.15.25

- Web UI 图库报告显示颜色名称、数量与占比、颜色 × 亮度覆盖矩阵和亮度分布。少量格用虚线框标记。高级分析提供彩色 LAB a/b 气泡图和色度分布，现有图库可直接查看。[图库报告](../../user_guide/web-ui.md#图库报告)
- Windows 离线安装器支持覆盖更新，并可选装 Web UI 和智能裁剪模型。Qt 设置新增 GPU 识别，桌面建库可选择智能裁剪。[桌面包说明](../../development/building/packaging.md#qt-桌面发布包)
- HTTP API 升至 1.12，图库报告支持自定义中性色阈值，并返回联合分桶。图库格式仍为 1。[API 参考](../../user_guide/reference/api.md#数据库--database)

## v1.15.24

- Web UI 和 Qt 客户端的手动换图候选只按匹配质量排序。自动选图按瓦片的二维邻域计算重复惩罚，重复素材仍可选中。[命令行参数](../../user_guide/cli.md)
- Windows Qt 客户端改进启动和工程文件图标，新增离线安装器。安装器为当前用户注册 `.mscproj` 工程关联和开始菜单快捷方式。[桌面打包](../../development/building/packaging.md#qt-桌面发布包)
- Windows x64 CUDA 智能裁剪根据当前负载和输出吞吐在线试档，并按逐图显存预算调度。发布包保留手动会话档位。[会话调优](../../development/architecture/smart-crop.md#同卡-cuda-会话调优)
- HTTP API 为 1.11，图库格式为 1。

## v1.15.23

- Windows x64 CUTLASS 智能裁剪按逐图显存预算派发。超过 400 万像素的图片在预算充足时可并发，显存预约释放后立即重新检查待处理图片。[会话调优](../../development/architecture/smart-crop.md#同卡-cuda-会话调优)
- 归一化流水线记录解码供给等待和显存等待。带计时补丁的 CUTLASS 构建可通过 `MOSAICRAFT_SMART_CROP_CUDA_TIMING=1` 在 JSON 中查看设备上传及主机同步耗时。RTX 4060 Laptop 上 12 张 HighLikes 样本的输出与 v1.15.22 逐字节一致，全库吞吐待复测。[计时字段](../../development/architecture/smart-crop.md#同卡-cuda-会话调优)
- HTTP API 为 1.11，图库格式为 1。

## v1.15.22

- CLI、Web UI 和 HTTP API 的仅归一化保留源文件名及扩展名的大小写。递归扫描保留相对子目录，同名图片分别写入各自目录。[使用说明](../../user_guide/cli.md#建库与图库管理)
- 智能裁剪标注验收改用 CMake 和原生像素检查工具。CUTLASS 安装包审计由 CMake 生成对照 ZIP，并检查依赖库、逐文件大小和许可。[标注验包](../../development/building/releasing.md#使用原生验包器) · [CUTLASS 审计](../test_results/gpu/smart-crop-cutlass.md#本地包检查)
- HTTP API 为 1.11，图库格式为 1。

## v1.15.21

- 普通 CUDA 单图生成在 `fast` 模式下，使用 `180×320` 图库、`9×16` 匹配格且达到 14,400 格时，所有通过预检的架构都默认尝试设备端缩放和 Canny。准备失败时回到原同设备流水线。本轮编译覆盖七种架构，跨卡吞吐和画质待实测。[CUDA 预检](../../development/building/cuda.md#预检及验收信息)
- Windows x64 新建图库的真人智能裁剪现在支持渐进 CUDA 选档，已验收的 Ada 动漫批次同样使用渐进选档。DeepGHS 在适用输入上默认使用 GPU 融合预处理。另优化了热预览候选剪枝、成品素材缓存及图库颜色重排。[裁剪调优](../../development/architecture/smart-crop.md#同卡-cuda-会话调优) · [性能记录](../test_results/performance/README.md)
- CUTLASS 智能裁剪可通过 `MOSAICRAFT_SMART_CROP_CUDA_PRECISION=fp16` 或 `tf32` 试用 Tensor Core，默认使用 FP32。RTX 4060 Laptop 单会话的六轮配对测试中，FP16 对 64 张真人和 96 张动漫的整批耗时中位数分别缩短 11.0% 和 6.5%，TF32 分别缩短 8.5% 和 6.4%。真人输出一致，动漫各有同两张图的裁剪框发生变化。[精度试验与复测](../test_results/gpu/smart-crop-history.md#cutlass-cuda-卷积精度试验)
- HTTP API 为 1.11，图库格式为 1。

## v1.15.20

- Windows x64 CUTLASS 构建的独立动漫归一化可自动选择同卡 CUDA 会话数。少于 128 张时直接使用单会话，较大批次根据实际写出吞吐试档，最多使用 8 个会话。可用 `--crop-cuda-sessions` 指定档位，或用 `--crop-cuda-retune` 跳过缓存读取。[会话调优](../../development/architecture/smart-crop.md#同卡-cuda-会话调优)
- HTTP API 升至 1.11，新增 `cudaSessions` 和 `cudaRetune`。图库格式仍为 1。[API 参考](../../user_guide/reference/api.md)
- 自动选档、显存限流、重试和输出顺序经过模拟与回归测试。HighLikes 全量性能对照待测。

## v1.15.19

- Windows/Linux x64 各提供 CUDA + Vulkan 智能裁剪包与 Qt 客户端包。macOS ARM64 提供 CPU 智能裁剪包与 Qt 客户端包。[选择下载包](../../user_guide/quick-start.md#下载与运行)
- GPU 智能裁剪包可分别选择建库、生成的计算后端与裁剪推理设备。真人和动漫独立归一化均支持 Vulkan 推理。双 GPU 是显式实验选项，需另有 AMD/Intel Vulkan 设备。[设备用法](../../user_guide/gpu-backends.md#智能裁剪推理)
- x64 的 HNSW 候选检索自动选择 AVX-512、AVX2 或 SSE，保留距离累加顺序和已有索引兼容性。
- 默认使用生成的测试图验收包内推理。本地可选标注验收检查主脸保全。HTTP API 为 1.10，图库格式仍为 1。

## v1.15.18

- 智能裁剪的 CLI、HTTP 和 WebUI 增加两个显式实验策略：`vulkan`（真人）和 `cuda+vulkan`（真人或动漫）。仅适用于启用该实验且装有对应模型的 Windows x64 源码构建，只用于独立归一化，不保证比单 CUDA 更快。见 [Vulkan 双 GPU 实验](../test_results/gpu/smart-crop-vulkan.md)。
- [v1.15.18 正式附件](https://github.com/CialloKing/Mosaicraft/releases/tag/v1.15.18)只提供一种智能裁剪包：Windows x64 [CUTLASS CUDA 轻量包](../test_results/gpu/smart-crop-cutlass.md)（50.58 MiB），包含 CLI、WebUI、真人和动漫模型及 CPU 回退，不随包分发 cuBLAS、cuBLASLt 或 cuDNN。使用这些库的常规 CUDA 智能裁剪包不发布。普通 CPU、CUDA、Vulkan 和 Qt 附件不包含智能裁剪，Vulkan 智能裁剪仍只在实验源码构建中可用。HTTP API 仍为 1.9，图库格式不变。

## v1.15.17

- Windows x64 CUDA 智能裁剪补充包为真人和动漫的 CUDA FP32 推理默认启用卷积权重复用，避免输入尺寸变化时重复准备权重。可设 `OPENCV_DNN_CUDA_REUSE_CONV2_WEIGHTS=0` 回退；CPU 推理、中心裁剪、I/O 流水线启用条件和输出契约不变。
- RTX 4060 Laptop 开发机上，相对于已有 CUDA 流水线，三轮 A/B 墙钟中位数：HighLikes 动漫 200 张从 31.80 秒降至 26.05 秒（18.1%），独立真人 32 张从 6.53 秒降至 6.25 秒（4.3%）。默认路径复验中两组输出与旧路径 SHA-256 一致，零失败。这是抽样结果，不是全库或最终发布包跑分。见[权重复用实测和限制](../test_results/gpu/smart-crop-history.md#cuda-卷积权重复用2026-11-24)。
- 普通原生包与 Qt 桌面包仍不包含智能裁剪模型或 CUDA DNN。Windows x64 CUDA 智能裁剪补充包包含 CLI、Web UI、模型和 CPU 推理回退，不单独分发 CPU 智能裁剪包。HTTP API 仍为 1.9，图库格式不变。附件与验收状态见对应 GitHub Release 和包内 `BUILD_INFO.txt`。

## v1.15.16

- Windows x64 的 CUDA 智能裁剪源码构建默认让读图解码、单会话推理和写盘重叠。仅在 CUDA 启动预检通过、至少 8 张图且应用线程预算至少为 3 时启用。设 `MOSAICRAFT_SMART_CROP_PIPELINE=0` 可恢复串行。中心裁剪与 CPU 智能裁剪路径、推理模型、裁剪规则及编码参数不变。
- RTX 4060 Laptop 开发机对照中，真人 32 张的三轮墙钟中位数缩短 16.5%，HighLikes 动漫 200 张的单轮成对复验缩短 24.0%；各自与同后端串行输出逐字节一致。这是抽样结果，不是全库实测。见[流水线实测](../test_results/gpu/smart-crop-history.md#cuda-io-流水线开发机基准)。
- 普通原生包与 Qt 桌面包不含智能裁剪模型和 CUDA DNN。[GitHub Release](https://github.com/CialloKing/Mosaicraft/releases/tag/v1.15.16) 另提供 Windows x64 CUDA 智能裁剪补充包，包含 CLI、Web UI、模型与 CPU 回退。该包来自同一标签，在 RTX 4060 Laptop 上通过 Required GPU 检查、7/7 CTest 和独立解包验收；32 张真人与 200 张动漫的解包流水线输出与串行基准 SHA-256 一致。干净 Windows 离线 GPU 验收未运行，包内仍标为 `SmartCropOfflineValidation: not-run`。HTTP API 仍为 1.9，图库格式不变。[当时的验收方式](../test_results/verification/smart-crop-release-evidence.md)

## v1.15.15

已发布普通原生包。CLI / Web 的可选智能裁剪支持手动选择真人或动漫；中心裁剪仍为默认。包含 CUDA DNN 时，自动策略会优先用 CUDA，故障后用 CPU 继续并尝试恢复；显式 CUDA 不回退。HTTP API 为 1.9，图库格式不变。普通原生 CUDA 包不携带 cuDNN。v1.15.15 不发布单独的 CPU 智能裁剪包；追加的 Windows x64 CUDA 智能裁剪包同时包含 CPU 推理回退和模型。该包经开发机真实 GPU 与解包验证，干净系统离线 GPU 验收留待后续版本；模型来源与质量审核限制见[发布证据](../test_results/verification/smart-crop-release-evidence.md)。发布附件、校验值和验收状态以对应 GitHub Release 及包内 `BUILD_INFO.txt` 为准。

## v1.15.14

- Qt 生成预览按物理内存、系统余量和工程实际需要分配贴图缓存。多个格子引用同一张贴图只计一份，多个标签页共享预算，优先保留当前工程；在画布底部缩放框旁可查看用量。贴图和 worker 素材像素缓存合计最多占物理内存的四分之一，上限 8 GiB，不预分配。这不是整个进程的内存上限。[预览内存说明](../../user_guide/quick-start.md#qt-桌面预览的内存)
- Qt 桌面修复便携工程打开及 Windows 标题栏交互，阻塞任务增加进度提示。建库页可一键填入 CUDA 模板尺寸；生成页按图库宽高比设置默认匹配块。CUDA 新增横竖屏及 1024×1024 特征模板，其他合法尺寸仍走通用路径。[模板尺寸表](../../user_guide/gpu-backends.md)
- 素材归一化的自动线程策略与建库、追加一致；可读取含超大 `iTXt` 文本块的 PNG，不修改源图。正式包改用 CMake 构建、打包和独立验收。HTTP API 保持 1.7，v1.15.12 / v1.15.13 图库无需重建。

## v1.15.13

- CLI、Web UI 与 Qt 桌面的成品 PNG 默认压缩等级从 1 提高到 6，以减小常见输出的体积，解码像素不变。仍可显式选择 0–9；建库默认等级 9 和内部快速预览不变。
- 成品 PNG 的 1–9 级支持按图像行分块并行压缩。自动线程按进程可用的 CPU 线程、图像行数和内存预算尽量扩大并行度；0 级继续使用原有路径。CPU 与 GPU 匹配均可受益，具体耗时和体积随图片而异。
- HTTP API 仍为 1.7。v1.15.12 创建的图库和现有工程不需要迁移；v1.15.11 及更早的旧布局仍需在新目录[重建图库](../../user_guide/portable-libraries.md#从旧图库重建)。

## v1.15.12

- 图库特征统一存入 SQLite 的 `image_features`，不再生成 `.tiny`、`.lbp` 或 FeaturePack。图库及特征版本号仍为 1，但旧布局**不能打开或原地升级**。请按[重建步骤](../../user_guide/portable-libraries.md#从旧图库重建)建到新目录。
- HTTP API 升至 1.7（主版本 1）；purge 预览删除 `tinyPath`、`lbpPath`，服务版本信息删除 `featurePack`，路由与 CLI 命令不变。
- 素材仍是普通文件，ANN 移到可重建的 `index/`。增删按批次提交，追加时恢复未完成的素材发布，匹配按需要分批读取 BLOB。详见[本地验收与性能记录](../test_results/performance/sqlite-blob-1.15.12.md)。

## v1.15.11

提供三个 CPU 版 Qt 桌面包（Windows x64、Linux x64、macOS ARM64），以及两个 CUDA + Vulkan 双后端 Qt 桌面包（Windows x64、Linux x64）。原来的七个 Web UI / CLI 包保持不变。[下载与校验值](https://github.com/CialloKing/Mosaicraft/releases/tag/v1.15.11) · [Qt 桌面包说明](../../development/building/packaging.md#qt-桌面发布包)

- 桌面应用支持预览、逐格换图、保存及重开 `.mscproj` 工程后导出。桌面与 Web 共用换图校验和候选评分规则；已有桌面工程不需要迁移。
- 源码构建可启用 `MOSAICRAFT_BUILD_DESKTOP`，默认关闭。Qt 桌面包随附 Qt 运行库、平台插件与许可说明，不依赖系统 Qt。
- `--target-size` 支持像素、单轴 `auto` 和百分比；移除 `--target-upscale`。HTTP API 1.6 改用 `targetSize`，不再接受 `upscale`。已导出的旧两段缩放工程仍可离线浏览，但新版检查和回导要求重新生成。详见[命令行指南](../../user_guide/cli.md)及 [API 迁移说明](../../user_guide/reference/api.md)。

## v1.15.10

本版提供七个原生包：Windows x64 与 Linux x64 各提供 CPU、CUDA、Vulkan，macOS ARM64 提供 CPU。归档及 SHA-256 见 [GitHub Release](https://github.com/CialloKing/Mosaicraft/releases/tag/v1.15.10)。

- 建库和追加对同尺寸的 JPG/JPEG、PNG、WebP 逐字节直拷，保留原格式和后缀拼写。BMP 和 TIFF 输入统一转为 PNG，历史图库仍可使用。原地输入需要转换或缩放时，使用独立输出目录。
- CLI、API 和 Web UI 支持设置建库编码。JPG 质量默认 100，WebP 默认无损，PNG 压缩默认 9，范围为 0–9。编码设置只作用于重新编码的素材。见[命令行指南](../../user_guide/cli.md)。
- `--reuse-penalty` 默认 0。关闭时匹配跳过读取图库历史使用计数，生成仍更新使用统计。
- Web UI 显示预览的图库读取进度，改进建库到生成的操作流程、路径选择和手动换图撤销，并在 Deep Zoom 查看器加载失败时给出提示。
- x64 的 CPU `fast` 评分在 CPU 和操作系统支持时自动优先选择 AVX-512，不支持则继续尝试 AVX2 或标量；ARM64 的 NEON 策略不变。这不改变 `auto` 的设备选择顺序。
- `--threads 0` 对至少 14,400 格的普通 CPU `fast` 单图，在批次有足够并行工作且访问表内存预算允许时，为 ANN 和基础评分使用更多逻辑线程。手动线程设置、小图、预览和 GPU 路径沿用原线程策略。 详见[分派与线程配对验证](../test_results/performance/cpu-auto-7940h-20261119.md)。

## v1.15.9

本版共七个原生包：Windows x64 和 Linux x64 各提供 CPU、CUDA、Vulkan，macOS ARM64 继续提供 CPU。归档及 SHA-256 见 [GitHub Release](https://github.com/CialloKing/Mosaicraft/releases/tag/v1.15.9)。

- 新增 Vulkan 正式包：建库、匹配和 Web UI 预览默认优先使用可用的 Vulkan GPU；无合格设备或预备工作区失败时自动使用 CPU。显式 `--backend vulkan` 仍是强制要求，执行中的 GPU 错误不会静默重试。CUDA 包的 CUDA → CPU 策略不变，Metal 仍不随正式包发布。
- Windows CPU 快速预览按可用内存选择缓存档，最高 1664 MiB，按需分配并保留低内存回退。改 Top-N 可复用评分表，改权重可复用目标特征和 ANN 候选。详见[预览缓存](../../user_guide/web-ui.md#预览缓存)。
- Windows CPU 快速评分运行时优先选择支持的 AVX-512 路径；增加大图自动匹配并行度、同层 Deep Zoom 写出并行度与运行诊断。图库 PNG 归一化采用最高无损压缩等级；同尺寸 PNG 仅在副本更小时替换。
- Vulkan 包在无可用驱动的独立环境验证 CPU 回退；`BUILD_INFO.txt` 的包级 GPU 状态 `not-run` 不等同于硬件验收。图库、便携工程及 API 1.5 兼容性不变。

## v1.15.8

本版主要缩短普通单图生成时间。五个标准包仍为 Windows x64 CPU/CUDA、Linux x64 CPU/CUDA 和 macOS ARM64 CPU；不含 Vulkan/Metal。安装包和 SHA-256 校验值见 [GitHub Release](https://github.com/CialloKing/Mosaicraft/releases/tag/v1.15.8)。

- 新建 CLI、Web UI 与 API 请求默认使用 `fast` 评分；需要沿用原计算语义可显式选 `compatible`。缺少精度字段的旧 Web UI 历史仍按 `compatible` 恢复。`auto` 后端顺序不变；图库与 API 契约未变，现有有效 v1.15 图库无需重建。
- CPU 小图任务减少重复读库，大图任务减少匹配开销。大图跳过数学上不可能相似的邻居；在至少 57,600 格、180×320 原生特征的普通单图上精确合并 Grid/均值求和。已实现的 AVX-512 不作为默认选择。详见[实际 CLI 配对与适用范围](../test_results/performance/create-49bde5f5b.md)。
- 符合条件的 Ada CUDA 大图减少目标上传并在设备上计算 Canny；未测出墙钟收益的 CPU 邻域过滤不用于 CUDA。同种子 CUDA 大图仍可能出现既有的选图波动。[CUDA 与建库验收](../test_results/performance/create-182a41ebb.md)区分实测范围与未验证组合。
- 同一 Web UI 进程可重验并复用只读图库数据和索引，不复用过期使用次数。建库和追加在需要重新编码 PNG 时减少压缩开销，保持解码像素，代价是文件可能略大。固定排列输出及热会话的数据另见[生成、输出与热会话验收](../test_results/performance/create-29ac0f477.md)。Deep Zoom 不计入本轮优化。

Windows CUDA 正式附件须通过本机 GPU 验收；Linux CUDA 附件验证构建、CPU 回退与独立包，Linux GPU 实机状态为 `not-run`。其余 GPU 架构的编译覆盖不等于实机验收。

## v1.15.7

本版保持五个标准包：Windows x64 CPU/CUDA、Linux x64 CPU/CUDA、macOS ARM64 CPU。Vulkan 和 Metal 通过条件编译关闭，不另发新后端包；Vulkan 用户须[自行从源码启用编译](../../development/building/environment.md#backend-options)。下载与校验值见 [GitHub Release](https://github.com/CialloKing/Mosaicraft/releases/tag/v1.15.7)。

- 发布构建显式关闭可选后端，并检查缓存，避免开发者构建目录将 Vulkan 带入正式包。
- Web UI 实时显示任务和预览的实际后端、设备与评分路径。
- 命令生成支持 PowerShell 5.1、PowerShell 7.3+、CMD、Bash、Zsh 和 POSIX sh，并按平台选择默认 Shell。
- 文档按用户指南、接口参考、开发与历史记录整理，发布包保留完整导航。
- API 能力版本保持 1.5；CPU/CUDA 行为与现有有效图库格式保持不变。

源码仍保留 Vulkan/Metal 的特征提取、快速评分与双 1% 门槛，详见[四后端原验收记录](../test_results/gpu/portable-gpu-20261113.md)。auto 保留 CUDA → CPU。Intel、Linux GPU 和 Apple GPU 实机结果保留 not-run；编译覆盖不等于硬件验收。

图库、特征、ANN、FeaturePack、颜色顺序及 journal 契约均为 1。现有有效版本 1 图库无须重建；v1.15.0 之前不兼容图库仍需另目录重建，见[搬移图库](../../user_guide/portable-libraries.md)。

## 已撤下的 v1.16.0-rc.1

2026-11-13 已取消公开候选预发布并保留草稿，不作为当前发布或下载推荐。历史候选的实测结果继续保留，不能据此宣称 v1.15.7 标准包包含 Vulkan/Metal。

## v1.15.6

历史稳定版。下载和校验值见 [GitHub Release](https://github.com/CialloKing/Mosaicraft/releases/tag/v1.15.6)。稳定包不因当前分支文档更新而获得后续开发能力。

版本更新与附件验收流程见[发布清单](../../development/building/releasing.md)。
