const STAGE_LABELS = {
  queued: '等待执行', validating: '校验参数', scanning: '扫描素材',
  preparing_target: '准备目标图', reading_library: '读取图库', preparing_library: '准备图库特征',
  preparing_images: '归一化与特征提取', building_index: '读取或构建索引', saving_index: '保存索引',
  matching: '匹配选图', compositing: '拼贴素材', composing_preview: '拼贴预览',
  writing_output: '输出图片', writing_preview: '生成预览', analyzing: '分析数据',
  reordering_library: '颜色重排', checking_color_order: '检查素材颜色', sorting_library: '按颜色排序',
  renaming_library: '重排图库文件', building_pyramid: '构建金字塔',
  reading_metadata: '读取图库记录', reading_colors: '读取颜色记录', checking_features: '检查特征',
  checking_database: '检查数据库完整性', checking_files: '检查素材文件',
  summarizing_usage: '汇总素材使用情况', exporting_assets: '导出图库素材', scanning_orphans: '扫描孤立记录',
  committing_purge: '提交清理事务', reading_project: '读取工程', validating_project: '校验工程',
  checking_project: '检查工程', exporting_project: '导出工程', packing_project: '打包工程',
  hashing_project_assets: '计算工程素材哈希', copying_project_assets: '复制工程素材',
  collecting_project_layout: '生成工程格子布局并复制素材', writing_project: '保存工程清单与目标图',
  preparing_coverage: '准备颜色覆盖分析', analyzing_coverage: '比较目标与图库覆盖',
  comparing_previews: '比较预览', rendering_comparison: '生成对比缩略图',
  encoding_comparison: '编码对比缩略图', sampling_size: '采样估算体积',
  optimizing_avif_grid: '优化 AVIF Grid 分块',
  composing_output: '拼贴输出图', encoding_output: '编码输出图', finishing_encoding: '结束图像编码',
  finalizing: '收尾', canceled: '已取消'
};

function progressStageLabel(stage, fallback) {
  return Object.hasOwn(STAGE_LABELS, stage) ? STAGE_LABELS[stage] : stage || fallback;
}

const ACTIVITY_LABELS = {
  normalization: '归一化（含跳过）', features: '特征处理（含跳过）', database_write: '写入数据库',
  image_version: '校验目标图', image_decode: '解码图片', image_rows: '读取像素行', image_scale: '缩放目标图',
  jxl_pixels: 'JPEG XL 已解码像素', avif_items: 'AVIF 已读取块',
  avif_candidates: 'AVIF 合并方案',
  avif_tiles: 'AVIF 已完成块', avif_encodes: 'AV1 已编码', avif_reused: '素材编码已复用',
  source_files: '已发现素材', matching: '匹配', output_rows: '输出行', tiles: '图块', jxl_blocks: 'JPEG XL 已读取',
  index_entries: '索引条目', compared_tiles: '已比较格子', sample_regions: '样本区域',
  index_vectors: '索引向量', assets: '素材', resources: '资源文件',
  analyzed_colors: '已汇总颜色', exported_assets: '已处理素材', checked_orphans: '已检查素材',
  coverage_rows: '已分析目标行', comparison_rows: '已绘制行', analysis_examples: '已生成分析样例',
  thumbnails: '已加载'
};
const PROGRESS_UNITS = {images:'张', tiles:'格', rows:'行', files:'个文件', records:'条', assets:'份', regions:'个区域', jxl_blocks:'个 8×8 块'};

const progressClocks = new WeakMap();
function updateProgressTime(label, now) {
  if (!label.dataset.progressElapsed) label.dataset.progressElapsed = now;
  const elapsed = Math.floor(Math.max(0, now - Number(label.dataset.progressElapsed)) / 100) / 10;
  const text = '已耗时 ' + elapsed.toFixed(1) + ' 秒';
  if (label.textContent !== text) label.textContent = text;
}
function syncProgressTime(container, elapsed, key = '') {
  const label = container.querySelector('[data-progress-elapsed]');
  if (!label) {
    progressClocks.delete(container);
    return;
  }
  const now = performance.now();
  const estimate = now - (Number.isFinite(elapsed) ? Math.max(0, elapsed) * 1000 : 0);
  const previous = progressClocks.get(container);
  const start = previous?.key === key ? Math.min(previous.start, estimate) : estimate;
  progressClocks.set(container, {key, start});
  label.dataset.progressElapsed = start;
  updateProgressTime(label, now);
}
// 只刷新计时数字，保留进度状态、详情展开和网络轮询频率。
setInterval(() => {
  const now = performance.now();
  for (const label of document.querySelectorAll('[data-progress-elapsed]')) updateProgressTime(label, now);
}, 100);

function progressContent(progress, fallback, active = true) {
  const stage = progressStageLabel(progress?.stage, fallback);
  const summary = '<strong>' + escapeHtml(stage) + '</strong>';
  const clock = active ? '<span class="progress-elapsed" data-progress-elapsed>已耗时 0.0 秒</span>' : '';
  const activities = progress?.activities ?? [];
  if (!activities.length) {
    return summary + (active ? '<progress aria-label="' + escapeHtml(stage) + '"></progress>' : '') + clock;
  }
  return summary + activities.map(item => {
    const label = Object.hasOwn(ACTIVITY_LABELS, item.id) ? ACTIVITY_LABELS[item.id] : progressStageLabel(item.id, stage);
    const unit = Object.hasOwn(PROGRESS_UNITS, item.unit) ? PROGRESS_UNITS[item.unit] : item.unit || '';
    const completed = Number.isFinite(item.completed) ? Math.max(0, item.completed) : 0;
    const known = Number.isFinite(item.total) && item.total > 0;
    const value = known ? Math.min(completed, item.total) : completed;
    // Reserve 100% for a completed activity, even when rounding a large counter.
    const percent = known ? (value === item.total ? 100 : Math.floor(value / item.total * 1000) / 10) : null;
    let detail = value.toLocaleString('zh-CN') + (known ? ' / ' + item.total.toLocaleString('zh-CN') : '');
    if (unit) detail += ' ' + unit;
    if (known) detail = percent + '% · ' + detail;
    if (active && item.ratePerSecond > 0 && Number.isFinite(item.ratePerSecond)) {
      detail += ' · ' + item.ratePerSecond.toFixed(1) + ' ' + unit + '/秒';
      if (known && value < item.total && Number.isFinite(item.remainingSeconds)) {
        detail += ' · 约 ' + Math.ceil(item.remainingSeconds) + ' 秒';
      }
    }
    const meter = known ? '<progress max="' + item.total + '" value="' + value + '"'
      : active ? '<progress' : '';
    return '<div class="progress-caption"><span>' + escapeHtml(label) + '</span><span>' + escapeHtml(detail) +
      '</span></div>' + (meter ? meter + ' aria-label="' + escapeHtml(label) + '"></progress>' : '');
  }).join('') + clock;
}

function showProgress(element, progress, fallback = '', elapsed = progress?.elapsedSeconds, key = '') {
  const html = fallback ? progressContent(progress, fallback) : '';
  element.hidden = !html;
  if (element.progressHtml !== html) {
    element.innerHTML = html;
    element.progressHtml = html;
  }
  syncProgressTime(element, elapsed, key);
}
