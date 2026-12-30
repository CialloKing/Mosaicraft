# 命令行指南

> 本指南对应当前源码。已安装版本的可用参数以程序 --help-all 和包内 `BUILD_INFO.txt` 为准；源码开发能力不等于稳定包已发布。

在解压目录运行以下命令。`photos` 是素材目录，`target.jpg` 是目标图。示例生成 `result.png` 和便于查看的 `result_preview.jpg`。Windows PowerShell 也可运行 `./mosaicraft.exe`。

```sh
./mosaicraft library build photos -o library --size 180x320 -r
./mosaicraft create target.jpg -l library -o result.png --output-tile 18x32 --thumbnail
```

每个命令支持 `--help`，完整选项用 `--help-all`。维护旧版脚本时可按命令对照表迁移。[旧命令映射](portable-projects.md#command-migration)
`--json` 使 stdout 只输出一个 JSON 结果，进度和诊断写入 stderr；`--quiet` 隐藏普通进度，保留结果和错误。

## 性能诊断

```sh
./mosaicraft create target.jpg -l library -o result.png --benchmark --json
./mosaicraft render project.json -o result.png --write-mode stream --benchmark --json
./mosaicraft library add new_photos -l private_library --benchmark --json
```

`--benchmark` 默认关闭。`create` 与 `render` 使用相同的图片写出指标名；`library add` 额外报告编码、去重与提交，`library build` 和 `library normalize` 不接受该开关。JSON 指标位于 `runtime.metrics`；结构化错误仍应看 `diagnostic`。线程槽位和 AVX 分派的含义、耗时边界与查重占比的算法见[性能指标说明](reference/benchmark-metrics.md)。正式比较整条命令的性能时请关闭诊断，用外部计时。

## 建库与图库管理

```sh
./mosaicraft library build photos -o library/270x480 --size 270x480 -r
./mosaicraft library add new_photos -l library/270x480 -r
./mosaicraft library report library/270x480 --check
./mosaicraft library report library/270x480 --deep
./mosaicraft library usage library/270x480 --sort tiles --limit 0 --unused
./mosaicraft library export library/270x480 -o used_photos --selection used
./mosaicraft library stitch library/270x480 -o gallery.png --aspect 16:9 --thumbnail
./mosaicraft library purge library/270x480
./mosaicraft library purge library/270x480 --apply
./mosaicraft library normalize photos -o normalized --size 180x320
```

`library stitch` 按图库文件编号，从左到右、从上到下拼接全部素材。默认选最接近 `1:1` 的整格布局，也可用 `--aspect W:H` 或 `--columns N`。每格保留图库素材的像素尺寸，末行未占用的格位留空。支持 PNG、JPEG、WebP、TIFF。选择超限格式时，请按提示改选兼容格式。`--thumbnail` 随主图保存一张 `<成品名>_preview.jpg`。

`library build`、`library add` 和 `library normalize` 支持 `--crop center|smart-real|smart-anime`，默认中心裁剪。建库和追加时，裁剪后的素材按图库编码设置保存，再提取特征并入库。

```sh
./mosaicraft library build photos -o library/180x320 --crop smart-real --crop-device auto
./mosaicraft library add new_photos -l library/180x320 --crop smart-anime --crop-device auto
```

两种智能模式都使用 U²-NetP 保留主体，并分别以原图尺寸检测真人或动漫脸。每批选择一种裁剪模式。大图会增加耗时和内存用量。同尺寸快路径仍然适用。固定比例容不下主体时，裁剪框仍可能切掉部分内容。智能模式需要支持该功能的构建及本地模型。

先检查裁剪效果时，使用 `library normalize photos -o normalized --size 180x320 --crop smart-anime` 生成图片副本。确认结果后，再按同样尺寸建库，或用归一化结果作为建库输入。

`--crop-mode` 也是裁剪模式选项。`--crop-device` 用于智能裁剪推理，建库特征提取设备由 `--backend` 和 `--device` 控制。追加继承图库尺寸，输入与图库目录相同时要求素材已归一化，此路径不会再次裁剪。[推理设备、同卡会话与双 GPU](smart-crop.md#inference-device)

建库归一化尺寸默认 180×320，每轴 1～8192。`library build` 和 `library add` 保留 JPG/JPEG、PNG、WebP 的格式及后缀拼写，将 BMP、TIFF/TIF、JXL 和 AVIF 转为 PNG。同尺寸的 JPG/JPEG、PNG、WebP 通常直接复制原字节。若 PNG 含超过解码器上限的 `iTXt` 文本块，建库、追加或单独归一化时会先在内存中的副本移除这些块；移除文本不改变像素，原图不改动；此类素材需要使用独立输出目录。原地建库要求新素材已经符合目标尺寸及格式，需要转换或缩放时请使用独立输出目录。历史图库素材继续可读。

建库和追加时，文件头与扩展名不符的图片会被跳过，程序不会猜测格式入库。`source_skipped` 记录单张图片的失败原因和路径。递归扫描遇到不可读的子目录或失效条目时会报告 `source_scan_skipped` 并继续。输入根目录不可读、写盘失败或新库没有有效图片时，任务失败。

下列参数用于建库和追加时的重新编码。压缩和质量设置不影响直接复制的素材。

| 参数 | 取值和默认值 |
| --- | --- |
| `--jpg-quality` | `1–100`，默认 `100` |
| `--webp-quality` | 省略时无损，指定 `1–100` 时有损 |
| `--png-compression` | `0–9`，默认 `9`，`0` 为不压缩 |

独立 `library normalize` 使用原有编码策略，包括在输出更小时采用同尺寸 PNG 的无损重压结果。成品 `create` / `render` 的 `--png-compression` 范围为 `1–9`，默认 `6`。

`build` 只创建新图库，`add` 继承已有规格，保持素材 ID 和统计，并沿用颜色排序。改变规格请新建目录。`normalize` 只复制和归一化，不创建数据库，输入输出目录不得重叠。JXL 和 AVIF 转成 PNG 时追加后缀（如 `a.jxl.png`），遇到同名输入会继续追加 `.png`。其他格式保留源文件名及扩展名的大小写，启用 `--recursive` 后也保留相对子目录。三条命令默认按可用 CPU 和图片数量分配归一化线程。并行处理多张图片时，单张图片的解码器不会再申请一整组工作线程。

`report` 默认快速统计，`--check` 检查资源和特征，`--deep` 再解码并核对像素摘要。LAB 亮度使用 OpenCV 8 位口径，分段为 50/150。覆盖不足和使用不均属于提示；缺失、不可读和损坏属于完整性失败。`purge --apply` 仅删除确认缺失的记录，权限错误和未使用状态不属于自动清理依据。

遇到 `unfinished color reorder` 时，保留重排日志和暂存目录，运行 `library add <素材目录> -l <图库>`。追加持有独占锁并先恢复；无新素材时可传入一个已有的空目录。恢复前 `purge` 不预览或删除记录；用旧版本程序时请勿执行 `purge --apply`。

成功 `create` 自动记录最终排列的使用情况，无需 `--analyze`。`usage --sort targets` 按每张素材使用过的独立目标数排名，同尺寸且解码像素完全相同的目标只计一次；`--sort tiles` 按累计格数。升级后独立目标数从零开始精确计数，旧统计保留在库中，格数继续累加。浏览、检查、打包和工程回导不会增加图库统计。

## 超大目标图与素材导入

CLI、Qt 和 Web UI 可打开 JPEG XL（含 Level 10）、普通 AVIF 和 AVIF Grid。无需安装 Qt 图片插件。先用 `inspect` 检查工作尺寸和格数。下例把匹配宽度设为 5000 像素，保持原图比例。

```sh
./mosaicraft inspect giant.avif -l library --target-size 5000xauto
./mosaicraft create giant.avif -l library -o result.png --target-size 5000xauto --output-tile 18x32
```

- PNG、JPEG、TIFF 等普通格式由 OpenCV 整图解码，采用 OpenCV 自身的像素限制（`OPENCV_IO_MAX_IMAGE_PIXELS` 默认 `2^30`，即 1,073,741,824 像素）。Mosaicraft 不按文件大小拒绝解码。实际能否读取仍取决于格式、解码器和可用内存；缩小匹配尺寸不会免去原图解码。
- AVIF Grid 按区域读取相交的图块。指向同一段数据且解码属性相同的图像项可复用缓存。普通 AVIF 及 Grid 中的单块仍受 libavif 尺寸和可用内存限制。
- JXL 首次取像素需要解码完整首帧，帧内分组可并行处理。内存不足时，程序在系统临时目录保存分块像素，约需宽 × 高 × 3 字节。解码器内部大缓冲区还可能占用数倍于此的临时空间。请预留磁盘余量，关闭相关会话后临时文件自动释放。
- Qt 预览默认按可用 CPU、图像大小和内存余量分配解码线程。AVIF Grid 优先加载可见区域，普通 AVIF 在并行解码所需内存不足时退回串行。需要手动限制时，在启动客户端前设置环境变量 `MOSAICRAFT_PREVIEW_DECODE_THREADS` 为正整数，设为 `0` 或不设置即恢复自动。
- 预览可按视口读取。生成时为保持图库使用统计一致，即使指定了较小的工作尺寸，首次计算目标摘要仍要读取完整原图的像素。
- 匹配和素材归一化使用首帧的 8 位三通道颜色。透明度不参与匹配，高位深、动画和 ICC 配置不会原样保存在归一化结果中。已有图库无需迁移。

## 尺寸与输出

| 参数 | 行为 |
| --- | --- |
| `--match-tile WxH` | 目标每格覆盖像素，默认 9×16。 |
| `--output-tile WxH` | 输出每格像素，默认 180×320；横向图库默认取 320×180。放大仅重采样包内素材。 |
| `--target-size WxH 或 P%` | 匹配前缩放一次。像素写法允许单轴 `auto`，双轴指定可改变比例；百分比按原图等比计算。不指定则用原尺寸。 |
| `--mode image\|html\|deepzoom\|tiles` | 决定单图或完整目录结构。已知图片后缀可推导 image，其他路径必须指定模式。 |
| `--format jpg\|png\|webp\|tiff\|jxl\|avif` | 单图编码。JXL 与 AVIF 可用于 `create` 和 `render`，分块和 Deep Zoom 使用 JPEG。 |
| `--target-blend 0..1` | 目标叠加，默认 0。 |
| `--seed N` | 仅 `create`：无符号 32 位种子；未指定时生成并记录。`render` 始终沿用工程种子。 |
| `--backend auto\|cpu\|cuda\|vulkan\|metal` | 建库和匹配后端；显式 GPU 请求不可用时失败；自动优先级由[发布包](gpu-backends.md#select-backend-and-device)决定。 |
| `--device auto\|<设备标识>` | 建库、追加和生成使用同一 GPU；运行 `mosaicraft devices --json` 查看实际设备与不可用原因。 |
| `--score-mode FP32\|FP64` | 仅用于 `create`，取值区分大小写。默认 `FP32`，可选 `FP64` 双精度评分。不同精度可能选出不同素材。 |
| `--threads N` | 默认 `0`，按进程可用的逻辑 CPU 数自动分配，考虑系统可检测的亲和性和 CPU 配额。正数指定更低的并发上限。各阶段还会按任务量和内存余量收缩；不是进程的总线程数。 |

```sh
./mosaicraft create target.jpg -l library -o result.png --target-size 1200xauto --write-mode stream --thumbnail
./mosaicraft create target.jpg -l library -o smaller.png --target-size '50%'
./mosaicraft inspect target.jpg -l library --target-size '200%'
./mosaicraft create target.jpg -l library -o blended.png --target-blend 0.2 --analyze
./mosaicraft create target.jpg -l library -o zoom-view --mode deepzoom
./mosaicraft create target.jpg -l library -o tiles --mode tiles
```

百分比必须为正数，最多三位小数；宽高分别四舍五入，最小 1 像素。原图和切块前工作图单轴最多 100 万像素。切块前工作图总面积最多 100 亿像素。更大的 JXL 或 AVIF Grid 需用 `--target-size` 缩小工作图。`--target-size` 改变匹配网格；只想改变成品分辨率、保留格数时，请调 `--output-tile`。

旧 `--target-upscale` 已移除。以前只用 `--target-upscale 2` 的命令可改为 `--target-size 200%` 以获得同样的工作图尺寸，但缩放后的像素或选图可能不同。如果旧命令还指定了中间尺寸，请改用最终工作图的像素尺寸，或重新选择百分比；不再模拟先缩放再放大的效果。

单图 `--format` 优先于后缀。`--avif-*` 只适用于解析为 AVIF 的单图；例如 `-o result.png --avif-speed 7` 会报错，不会忽略该选项。JPG/WebP 超限时，推导格式转等尺寸 PNG，显式格式缩小输出图块。JXL 按编码器请求直接合成矩形，保留原尺寸。AVIF 保留原尺寸。自动模式优先对普通尺寸使用原生单图编码，较大输出使用 AVIF Grid。

`--quality` 范围为 1～100。JXL 和 AVIF 默认 70，JPEG 和 WebP 默认 100。JXL 的 100 为逐像素无损。普通 AVIF 的旧配置仍可用通用质量 100 获得无损，大幅面和自定义选项请显式使用 `--avif-lossless`。`--thumbnail` 可另外保存 JPEG 预览。`--png-compression` 默认 6、范围 1～9。`--overwrite` 允许替换已有文件，目录只允许覆盖可识别且没有额外文件的 Mosaicraft 输出。工程与 ZIP 先暂存后发布，失败保留旧输出。

#### AVIF Grid

```text
mosaicraft create target.png --library library --output result.avif --write-mode stream --avif-lossless
```

- `--write-mode stream` 强制 Grid，`batch` 强制单图，`--avif-grid auto|on|off` 可控制 Grid 选择。Grid 将压缩块连续写进一个 AVIF 文件，支持超过 4 GiB。查看器可能限制解码尺寸、像素或块数。
- `--avif-quality` 为 0～100，默认继承 `--quality`。`--avif-lossless` 使用 AOM、8 位、全范围 4:4:4 和恒等矩阵。`--avif-depth` 支持 8、10 或 12，`--avif-chroma` 支持 auto、420、422 或 444。奇数尺寸的 Grid 可选 auto 或 444。
- `--avif-grid-policy auto|material|large` 选择 Grid 分块策略。`auto` 根据素材重复情况、尺寸和内存选择，`material` 优先按素材边界分块并在超限时合并，`large` 使用普通大块。手动块尺寸优先。目标图叠加时使用普通分块，手动尺寸与单张素材相同会报冲突。
- 素材 Grid 优先按单张素材分块。必须合并时，程序根据最终素材排列选择独立编码面积最小的合法矩形，补边也计入面积。同分时优先保留编码并行度，再减少块数。搜索不读取素材像素，也不做试编码。实际文件大小取决于编码内容。
- `--avif-grid-max-blocks` 限制逻辑块数，范围为 1～65,280，默认 0 使用最大合法网格。每轴最多 256 块，256×255 和 255×256 可用，256×256 必须合并。查看器处理大量块较慢时可尝试 4096。上限过低且预算无法容纳更大的块时，导出会报错，分辨率保持不变。
- `--avif-dedup on|off` 默认开启。素材 Grid 共用重复素材的编码结果，所有 Grid 都可以共享字节完全一致的 AV1 码流。使用 `--json` 可查看实际策略、编码次数与节省字节数。
- 开启素材复用时，右边、底边和右下角只需与另一个块左上方的可见素材排列完全一致，就能共用该块。比如右边只显示一列时，程序会核对这一整列。找不到匹配时仍延伸边缘像素补齐。无损导出保持可见像素一致，有损导出可能因块内相邻内容变化而出现像素差异。
- `--avif-speed` 为 0～10，默认 6。`--avif-tile-width`、`--avif-tile-height`、`--avif-workers`、`--avif-threads-per-worker` 和 `--avif-memory-mib` 的 0 表示自动。可用内存不足时会减少并发或缩小自动选定的块。
- `create --help-all` 列出编码器、色彩范围、矩阵和 AV1 内部划分等参数。Ctrl+C 可在搜索过程中或当前编码块结束后停止，未完成的文件会被清理。

JXL 的 `--write-mode auto` 会按可用内存选择策略。`stream` 直接写出并回填成品文件，`batch` 由编码器缓冲压缩数据。两种策略都按矩形合成输入。使用 `--jxl-effort 1..10` 调整编码力度，默认 3。

成品 PNG 的压缩等级 1～9 都支持多线程，适用于 `create` / `render` 的流式和整图写出。`--threads 0` 默认以进程可用的逻辑 CPU 数为上限，优先分配尽可能多的压缩工作线程，再按行数和缓冲预算确定分块大小。显式 `--threads N` 设上限；没有足够行数、数据量或内存支撑两个压缩块时使用单线程，`--threads 1` 可强制单线程。并行分块不改变解码像素，但文件字节和大小可能与单线程不同。

`--random-top` 默认 10。`--reuse-penalty` 默认 0（关闭），匹配不读取图库的历史使用计数；设为正数才启用历史复用惩罚。邻域惩罚与生成后的使用统计不受影响。`--candidates`、`--l-range`、邻域与权重参数仍可用。`inspect <target> -l library` 分别提供整图特征和按正式预处理计算的网格覆盖。

`--neighbor-window` 和 `--neighbor-penalty` 控制近期选图的频次惩罚。若同一素材已出现在距当前瓦片不超过 3 格的二维邻域内，该候选的排序分额外加 500 分。它仍参与排序，即使只有一个候选也能正常选用。距离按二维格坐标计算，跨行两端不会因扫描顺序相邻而触发这项惩罚。

完整选项以 `cli-options.json` 生成的 --help-all 为准。设备与精度见[GPU 后端](gpu-backends.md)，离线 HTML 和回导见[便携工程](portable-projects.md)，图库复制见[搬移图库](portable-libraries.md)。
