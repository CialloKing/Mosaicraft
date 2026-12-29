# 桌面端 GUI 设计规范

本文档记录 Mosaicraft Desktop 当前定型的 Adobe 风格界面规范，作为后续新增页面、调整控件样式与排查视觉回归的统一基准。

<a id="principles"></a>

## 1. 定位与总体原则

1. **视觉体系**：采用 **Photoshop / Illustrator 经典 `#535353` 中深灰** 作为面板、顶部栏与工具栏基准色，配合 **`#282828` 深色画布**，使操作界面与作品图像层次分明、长时间编辑不发闷。
2. **信息架构**：保留 **Premiere Pro 风格的顶部 `编辑 | 导出` 工作区栏** 以及 **导出页「左参数栏 + 右预览与摘要」布局**。
3. **实用优先**：图库管理窗口完整保留现有的大卡片布局（`LibraryCardWidget` 及其缩略图预览），以便快速辨识图库风格；仅统一强调色、圆角与侧栏图标语言。
4. **贴边满幅**：主窗口和首选项对话框去除外围留白与多余的大圆角卡片外框，面板之间以 `1px` 暗线或 `2px` 凹槽线划分。
5. **高信息密度且不局促**：以 Windows 桌面端实际比例为准，主字号保持 `13px`、辅助字号 `12px`，避免过小导致阅读费力或过宽导致内容被裁切。

<a id="color-tokens"></a>

## 2. 配色、主题与强调色 Token

全局配色方案与高亮色统一定义在 `src/desktop/app/DesktopTheme.cpp`（`DesktopTheme::schemes` 与 `DesktopTheme::accents`），通过 `QSettings` 键 `appearance/scheme` 与 `appearance/accent` 持久化。`MainWindow.qss`、`SettingsDialog.qss` 与 `LibraryWindow.qss` 全部通过 `DesktopTheme::bindStyle` 动态替换以下语义 token。

### 2.1 四套灰阶配色方案（`DesktopTheme::schemes`）

默认方案为 **`medium-dark`（中深灰色）**。

| Token | `dark`（深灰色） | `medium-dark`（中深灰色，默认） | `medium-light`（中浅灰色） | `light`（浅灰色） | 典型用途 |
| --- | --- | --- | --- | --- | --- |
| `@window` | `#323232` | `#535353` | `#b8b8b8` | `#f0f0f0` | 工作面板、顶部栏、菜单栏、原生对话框标题栏 |
| `@canvas` | `#191919` | `#282828` | `#6c6c6c` | `#939393` | 深色画布、导出预览背景 |
| `@panel` | `#2b2b2b` | `#4b4b4b` | `#b0b0b0` | `#e8e8e8` | 分组框、底条、`avifHandlerCard`、禁用控件底色 |
| `@well` | `#262626` | `#424242` | `#a4a4a4` | `#d9d9d9` | 文档标签槽、设置侧栏、弹出菜单、按钮按下态 |
| `@field` | `#292929` | `#454545` | `#d1d1d1` | `#fcfcfc` | 输入框、下拉框、列表框、深色模式行内按钮底色 |
| `@hover` | `#414141` | `#606060` | `#c7c7c7` | `#fafafa` | 常规悬停底色 |
| `@selected` | `#474747` | `#5c5c5c` | `#d6d6d6` | `#ffffff` | 选中标签、设置导航选中项、浅色模式按钮悬停 |
| `@border` | `#525252` | `#6e6e6e` | `#858585` | `#b7b7b7` | 控件边框、结构分隔线 |
| `@divider` | `#212121` | `#383838` | `#949494` | `#cccccc` | 面板暗槽分隔线 |
| `@text` | `#e1e1e1` | `#ececec` | `#191919` | `#292929` | 正文文字、原生对话框标题栏文字 |
| `@heading` | `#ffffff` | `#ffffff` | `#0f0f0f` | `#161616` | 分区标题、选中项文字 |
| `@muted` | `#b8b8b8` | `#c4c4c4` | `#383838` | `#545454` | 次要说明文字、路径、摘要 |
| `@disabled` | `#858585` | `#9a9a9a` | `#696969` | `#909090` | 禁用文字、胶囊描边 `@pillBorder` |

### 2.2 四种高亮强调色（`DesktopTheme::accents`）

默认强调色为 **`default`（默认值 · Adobe Spectrum 蓝）**。浅色方案（`medium-light`、`light`）下 `@outline` 自动回退为 `@pressed` 以保证对比度。

| 键 / 名称 | `@accent`（主填充） | `@pressed`（悬停/按下） | `@outline`（深色焦点/指示线） |
| --- | --- | --- | --- |
| `default`（默认值） | `#1473e6` | `#0d66d0` | `#45a6ff` |
| `teal`（青绿色） | `#00786e` | `#00645c` | `#45dbc2` |
| `violet`（紫色） | `#7450c7` | `#5939ab` | `#c3a0ff` |
| `orange`（橙色） | `#b9510c` | `#9a4208` | `#ffac62` |

### 2.3 语义衍生 Token 与状态色

| 用途 | Token | 深色方案取值 | 浅色方案取值 |
| --- | --- | --- | --- |
| 按钮底色 | `@buttonBg` | `@field` | `@window` |
| 按钮悬停底色 | `@buttonHover` | `@hover` | `@selected` |
| 按钮按下底色 | `@buttonPressed` | `@well` | `@well` |
| 胶囊描边 | `@pillBorder` | `@disabled` | `@disabled` |
| 成功状态 | `@success` | `#86edb2` | `#005638` |
| 警告状态 | `@warning` | `#ffce70` | `#683800` |
| 危险 / 错误状态 | `@danger` | `#ff9991` | `#8a1717` |

### 2.4 Windows 原生对话框标题栏同步

- `MainWindow` 与 `LibraryWindowDialog` 使用自绘客户区标题栏（底色为 `@window`）。
- 其余原生对话框（设置页、关于/确认弹窗、图库设置、AVIF 编码设置、输出规划、便携工程工具、任务历史、日志窗口、拼接预览弹窗等）在 Windows 平台下由 `DesktopTheme::eventFilter`（监听 `QEvent::Show` / `QEvent::WinIdChange`）及 `DesktopTheme::apply()` 调用 `DwmSetWindowAttribute` 同步：
  - `DWMWA_USE_IMMERSIVE_DARK_MODE`：深色方案置 `TRUE`，浅色方案置 `FALSE`；
  - `DWMWA_CAPTION_COLOR`：设为当前方案 `@window`；
  - `DWMWA_TEXT_COLOR`：设为当前方案 `@text`。
- 实现会跳过非 `windows` 平台（如 CTest `offscreen`）、`Popup`/`ToolTip`/`SplashScreen`/`SubWindow` 以及带 `FramelessWindowHint`/`CustomizeWindowHint` 的自绘窗口。

> 同步说明：
> - `aspectLockIcon` 与 `panelChevronIcon`（`src/desktop/pages/edit/MainWindowEditor.cpp`）和 `tab-close*.svg/.png`（`src/desktop/resources/`）已针对深/浅配色做明暗适配（浅色模式使用 `:/icons/light`），修改底色时须同步检查对比度。

<a id="metrics"></a>

## 3. 字号、控件尺寸与间距规格

在 `1440×900`（Windows 高 DPI 默认缩放）下验证后的基准值：

| 项目 | 规格 | 说明 |
| --- | --- | --- |
| 主字号 | `13px` | 主窗口、设置页及图库管理窗口全局 `QWidget` 字号（辅助元数据 `12px`，角标/徽章 `11px`） |
| 辅助 / 说明字号 | `12px` | `muted`、路径、`gridSummary`、图库卡片元数据 |
| 分区标题字号 | `13px` 加粗（设置页标题 `14px`） | `parameterHeading="true"`、`sectionTitle="true"` |
| 窗口标题栏控制按钮 | `46×28` | `WindowsTitleBar.cpp`；菜单栏左上角图标 `18×18`（容器宽 `28px`） |
| 顶部工作区栏 | 高 `36px` | `workspaceBar`（含 `编辑 | 导出` 按钮，最小 `56×34`） |
| 文档标签栏 | 高 `32px` | `tabsWell`；关闭图标 `14×14` |
| 新建工程 `+` 按钮 | `26×26` | 紧贴 `projectTabs` 右侧 |
| 左侧工具栏按钮 / 图标 | `34×34` / `22×22` | `modeRail`，按钮间距 `4px`，栏内边距 `4, 6, 4, 6` |
| 底部状态栏 | 高 `28px` | `canvasFooter` |
| 输入框 / 下拉 / 微调框 | `min-height: 18px` + `padding: 3px 7px` | 实际视觉高度约 `26px`，圆角 `4px`（`corner-radius-100`），下拉/微调箭头 `9×9` |
| 普通按钮（行内工具） | `min-height: 18px` + `padding: 3px 12px` | 实际视觉高度约 `26px`，圆角 `4px`，底色 `@buttonBg`（与 `QLineEdit` 对齐） |
| 主/次胶囊按钮（主窗口） | 高 `30px`（`min/max-height: 26px` + `2px` 边框） | `border-radius: 15px`、`padding: 0 13px`、`min-width: 38px`（外宽 ≥ `68px ≈ 2.25×30`）、粗体自适应文字宽；`generatePreviewButton`、`startExportButton`（实心 `@accent`），`outputPlanButton`、`taskCancel`（`pill="true"` 描边胶囊） |
| 对话框与图库胶囊按钮 | 高 `28px`（`min/max-height: 24px` + `2px` 边框） | `border-radius: 14px`、`padding: 0 12px`、`min-width: 36px`（外宽 ≥ `64px ≈ 2.25×28`）、粗体自适应文字宽；`QDialogButtonBox QPushButton` 及图库窗口 `[primary]`、`[pill]`、`[danger]` 操作按钮 |
| 方形图标按钮 | `26×26` | `ratioButton`（锁链图标 `15×15`）、`targetScale`（`%`）、`chooseLibraryButton`（`…`），圆角 `4px` |
| 复选框指示器 | `16×16`（`12×12` 内框 + `2px` 边框） | 圆角 `3px`，间距 `8px` |
| 滑块（`QSlider`） | `14×14` 空心描边圆环手柄 | `10×10` 内框 + `2px solid @pillBorder`，`margin: -5px 0`，居中于 `4px` 轨道 |
| 圆角阶梯 | `2px` / `4px` / `8px` / 全胶囊 | 徽章与进度条 `2px`；输入框、行内按钮、分组框与菜单 `4px`；外层卡片与弹窗 `8px`；主/次/危险操作为全胶囊 |
| 滚动条 | 宽 `8px` | 透明轨道，圆角滑块 `#6e6e6e`（悬停 `#858585`） |
| 分区卡片内边距 | `14, 11, 14, 12` | 编辑页右侧面板与导出页左侧参数栏各分区 |
| 表单间距 | 水平 `10px` / 垂直 `7px` | 设置页表单垂直间距 `8px` |
| 右侧收起按钮条 | 高 `22px` | `inspectorHeader`；`toggleInspectorButton` 为 `24×20`，图标 `13×13` |
| 导出页预览工具栏 | 高 `34px` | `exportPreviewBar`；缩放加减按钮最小宽 `26px` |
| 默认分栏比例 | 编辑页 `{1080, 360}` / 导出页 `{355, 1085}` | `inspectorTabs` 最小宽 `336px`；`exportControls` 最小宽 `340px` |

<a id="layout-conventions"></a>

## 4. 核心界面结构约定

### 主窗口 · 顶部栏
- Windows 平台下 `menuBar()` 左上角已显示应用图标，`setupWindowsTitleBar()` 会隐藏 `ui->brandMark`，避免菜单栏与 `workspaceBar` 出现重复 Logo。
- `编辑 | 导出` 按钮采用无背景扁平文字 + 仅选中项底部 `2px` `#2680eb` 指示线。

### 主窗口 · 编辑页
- 文档标签区右侧紧挨 `newTabButton`（`+`）；收起面板后，`toggleInspectorButton`（`<<`）移至 `tabsRow` 最右侧。
- 右侧 `inspectorTabs`（`参数 | 候选图`）采用 PS 风格**无蓝线融合标签**：选中标签与面板内容同为 `#535353`，无顶部彩色边条。
- 参数面板上方可滚动区依次为：`素材图库`（下拉 + `…` 按钮 + 单行中间省略路径，完整路径放 `toolTip`）→ `基础设置` → `匹配策略` → `权重与去重`，区段之间用 `2px` 凹槽线分隔；底部固定操作栏 `previewActions`（与导出页 `exportActionsFooter` 对称：内边距 `14, 10, 14, 10`，右侧放 `30px` `生成预览图` 主胶囊）。
- 表单标签统一**右对齐**在一条垂直中轴线上；`候选数` 与 `TopN 随机` 同样采用左标签、右输入框的 `QFormLayout` 行，不在表单中穿插上下堆叠布局。
- 宽高比锁定按钮使用 `QPainter` 绘制的多 DPI 链条图标，未锁定时叠加斜线，确保状态一眼可辨。

### 主窗口 · 导出页
- 左侧 `exportControls` 为外层容器（保证 `ui->exportControls->setEnabled(...)` 整体控制有效），内部包含可滚动的扁平分区（`输出与位置`、`图片编码`、仅单张 AVIF 时显示的 `AVIF 编码设置` 折叠区 `avifOptionsCard`（默认收起）、`报告与诊断`，以 `2px` 凹槽线分隔）与底部停靠栏 `exportActionsFooter`。
- 底部 `exportActionsFooter` 为**单行靠右并排布局**：左侧横向弹簧，右侧依次为 `输出规划详情…` 与 `开始导出` 主按钮（按文字宽度自适应、不拉满、间距 `12px`，主操作在最右），两者等高 `30px`。
- 右侧上下分栏为无外框的预览图区（含 `34px` 贴边工具栏）与导出摘要区。

### 设置页（首选项）
- 尺寸默认 `800×520`（最小 `720×440`），无顶部大标题栏，直接由左侧导航（`152–160px`，`#424242` + 左侧 `2px` `#2680eb` 选中竖条）与右侧内容区组成。
- 使用底部紧凑按钮栏 `settingsFooter`（经 `styleDialogButtons()` 统一为 `12px` 间距、`28px` 高胶囊，`保存` 为 `primary="true"` 默认实心胶囊，`取消` 为描边胶囊并关闭 `autoDefault`）。
- 组框 `QGroupBox::title` 须设置 `background: #535353`，以便干净遮挡顶边框线。
- Windows 的 `AVIF 属性处理器` 卡片（`WindowsAvifSettings.cpp`）保持紧凑单段说明，高度与上方 `文件与导出` 组框协调。

### 按钮双层体系（Adobe Spectrum / PS / Pr）
1. **胶囊按钮（Tier 1）**：用于主 CTA、底部成对操作、`QDialogButtonBox` 与图库管理主/次/危险操作，遵循 Adobe Spectrum 比例规则：
   - **圆角与边框**：边框固定 `2px`，圆角等于外高一半（`30px` 用 `15px`，`28px` 用 `14px`）。
   - **留白与最小宽度**：左右留白约为高度的一半；最小外宽为 `2.25 × 高度`。由于 Qt QSS 的 `min-width` 仅计算内容区，须扣除左右 `padding` 与双侧边框（如 `30px` 高：`68 - 2×13 - 2×2 = 38px`；`28px` 高：`64 - 2×12 - 2×2 = 36px`）。
   - **字重与宽度**：所有胶囊（主、次、危险）统一使用粗体（`font-weight: bold`），并按文字宽度自适应，不拉满整行。
   - **按钮组排版**：组内按钮间距 `12px`；对话框、底栏等容器内靠右对齐，主操作放在最右侧；空状态居中。
   - **语义变体**：主操作（`primary="true"` 或 `:default`）实心 `@accent` 底、白字；次要操作（`pill="true"` 或默认 `QDialogButtonBox` 按钮）透明底 + `2px solid @pillBorder` 描边；危险操作（`danger="true"`）透明底 + `2px solid @danger` 描边；禁用态统一透明底 + `@border` 描边 + `@disabled` 文字。
2. **行内工具按钮（Tier 2）**：`浏览…`、`打开输出位置`、`禁用 AVIF 属性处理器`、预览缩放按钮等使用 `@buttonBg` 底、`1px solid @border` 细边与 `4px` 小圆角，保持与相邻输入框齐平且克制不抢视觉重心。
3. **动态属性与 `styleDialogButtons()`**：所有含 `QDialogButtonBox` 的对话框统一调用 `styleDialogButtons()`（`src/desktop/dialogs/Dialogs.h`），设置 `12px` 按钮间距、清空全部按钮的 `autoDefault`/`default`，仅为主操作启用 `primary="true"`、`setDefault(true)` 与 `setAutoDefault(true)`；行内 `浏览…` 按钮须关闭 `autoDefault`。样式表中 `QDialogButtonBox QPushButton` 规则须置于通用 `QPushButton:focus` / `:disabled` 之后。

### 图库管理窗口
- 保留 `LibraryCardWidget` 大卡片布局与缩略图展示，不压缩为单行列表。
- 侧栏收起 / 展开按钮统一使用 `<<` / `>>` 双箭头图标（`LibraryIcons.cpp`）。

<a id="qt-pitfalls"></a>

## 5. Qt / QSS 避坑与测试契约

### 常见 QSS 坑
1. **`QFormLayout` 标签右对齐失效**：当 `QLabel` 设置了 `min-width` 时，`QFormLayout::labelAlignment` 只对齐控件外框，文字仍可能左对齐。必须在样式表中同时写 `qproperty-alignment: 'AlignRight | AlignVCenter';`，并在 `.ui` 的每个标签上设置 `alignment=AlignRight|AlignVCenter`。
2. **顶部工作区按钮双蓝线**：全局 `QPushButton:focus, QToolButton:focus { border-color: #2680eb; }` 会把“未选中但仍保留焦点”的 `workspaceButton` 透明底边染成蓝色。必须保留更高优先级的 `QToolButton[workspaceButton="true"]:focus` 与 `:checked:focus` 覆盖规则，保证只有 `:checked` 项显示蓝线。
3. **标签栏间距与橙色关闭块**：`QTabBar#projectTabs` 必须关闭 `usesScrollButtons`（防止右侧出现大段空白把 `+` 推远），并显式指定 `::close-button` 图标，避免 Qt Fusion 默认渲染亮橙色方块。
4. **新增 PNG 图标资源**：仓库 `.gitignore` 默认忽略 `*.png`，新增 4x PNG 图标（须配同源 `.svg`）时，需同步加入 `.gitignore` 白名单和 `src/desktop/CMakeLists.txt` 的 `qt_add_resources(MosaicraftDesktopLogic mosaicraft_icons ...)`。
5. **字体回退与颜色采样**：样式表写 `px` 字号可保持跨控件视觉高度一致；后续如需微调颜色，建议直接对比目标 Adobe 应用实机截图采样，而不是凭感觉调暗。

### 桌面端自动化测试依赖的契约
修改 `.ui` 结构时须保留以下 `objectName` 和交互行为：
- `tests/desktop/Preview.cpp`：`inspectorTabs`、`toggleInspectorButton`、`editorCanvasPanel`、`editorSplitter`（收起后画布须占满分栏宽度，展开后恢复原面板宽度）。
- `tests/desktop/Workspace.cpp`：`encodingCard`（HTML 模式下须隐藏）、`exportControls`（整体启停）、`settingsPages`、`avifHandlerButton`（必须 `autoDefault=false`）、`defaultDevice`、`defaultBackend`、`useGpu`、`detectedGpuValue`、`programMemoryPercent`、`programMemorySlider`、`memoryBudgetValue`、`projectTabs`、`parameterContent`、`summaryLibrary`。
- `MainWindowExport.cpp`：切换 HTML 模式时须同步控制 `encodingCardSeparator` 的显隐。

<a id="verification"></a>

## 6. 修改与视觉验收流程

每次调整桌面端 GUI 后，建议按以下顺序验证：

1. **检查 `.ui` XML 合法性**（PowerShell）：
   ```powershell
   [void][xml](Get-Content -Raw -Encoding UTF8 src/desktop/ui/MainWindow.ui)
   [void][xml](Get-Content -Raw -Encoding UTF8 src/desktop/ui/SettingsDialog.ui)
   ```
2. **构建桌面端与测试目标**（在仓库根目录执行，示例为 Windows Release）：
   ```powershell
   cmake --build build/my-windows-x64-desktop --config Release --target mosaicraft_test_targets --parallel
   ```
   > `MosaicraftDesktopSmoke` 属于 `EXCLUDE_FROM_ALL` 目标，不会随默认 `ALL_BUILD` 编译，运行 CTest 前务必构建 `mosaicraft_test_targets`（或单独构建 `MosaicraftDesktopSmoke`）。
3. **运行桌面端测试套件**：
   ```powershell
   ctest --test-dir build/my-windows-x64-desktop -C Release -L desktop --output-on-failure
   ```
4. **抓拍实机界面截图进行视觉核对**：
   ```powershell
   build/my-windows-x64-desktop/Release/bin/MosaicraftDesktopSmoke.exe --suite workspace --capture-dir <输出目录>
   ```
   重点核对 `00-empty.png`、`01-editor.png`、`02-export.png`、`03-general.png`、`04-performance.png` 的灰阶层次、控件高度、右对齐轴线、标签关闭按钮与焦点指示线。
