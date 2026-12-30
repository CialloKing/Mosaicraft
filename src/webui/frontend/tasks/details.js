const DIAGNOSTIC_HINTS = {
  invalid_argument: '检查标记的参数后重新提交。', input_unreadable: '检查输入路径、文件是否存在，以及是否可以读取。',
  library_unavailable: '无法读取图库数据库，请检查数据库路径和访问权限。',
  library_incompatible: '图库的尺寸或特征不兼容，请按提示检查或重建图库。',
  library_path_resolve_failed: '无法规范化图库数据库路径。请检查路径、盘符或网络共享。',
  library_path_inspect_failed: '无法检查图库数据库文件。请检查访问权限和存储位置。',
  library_lock_path_resolve_failed: '无法规范化图库锁文件的路径。请检查图库目录是否可访问。',
  library_lock_path_invalid: '图库锁文件的路径无效或不可达。请检查目录、盘符或网络共享。',
  library_lock_path_conflict: '图库锁文件的位置存在同名目录。请检查该路径。',
  library_lock_access_denied: '系统拒绝访问图库锁文件。请检查图库目录和锁文件的读写权限。',
  library_lock_sharing_violation: '图库锁文件发生共享冲突。请关闭限制该文件共享的程序后重试。',
  library_lock_read_only: '图库锁文件位于只读存储位置。请使用可写的图库目录。',
  library_lock_disk_full: '无法写入图库锁文件。请检查剩余磁盘空间和配额。',
  library_lock_open_failed: '无法创建或打开图库锁文件。',
  library_lock_failed: '图库锁文件已打开，但系统无法加锁。',
  library_lock_busy: '图库操作锁正在被其他任务占用。请等待该任务结束后重试。',
  no_candidates: '当前亮度范围没有可用候选，可调整亮度范围或检查图库覆盖。',
  cuda_unavailable: 'CUDA 不可用，本次已在计算开始前使用 CPU。', cuda_resource_fallback: 'CUDA 资源不足，相关阶段已使用 CPU。',
  vulkan_unavailable: 'Vulkan 不可用，本次已在计算开始前使用 CPU。', vulkan_resource_fallback: 'Vulkan 资源无法准备，本次已回退 CPU。',
  cuda_execution_failed: 'CUDA 执行失败。保留诊断信息，检查显卡状态后重试。', out_of_memory: '内存不足，可降低输出尺寸或使用流式写入。',
  output_write_failed: '检查输出位置、磁盘空间和访问权限。', preview_write_failed: '预览写入失败；若主图已保存，可从下方结果中下载。',
  preview_stale: '目标、图库或参数已变化，请在实时预览窗口刷新后重新生成。',
  analysis_write_failed: '分析报告未完整写出，请检查报告目录和访问权限。', usage_commit_failed: '使用统计未提交；已保存的主图仍可使用。',
  source_skipped: '部分素材无法处理，已按原规则跳过。', output_tile_missing: '部分素材无法贴入，相关位置保留背景。',
  feature_missing: '部分素材特征缺失，匹配继续沿用缺失特征惩罚。请通过建库刷新图库。',
  output_format_changed: '自动推导的格式尺寸超限，已改用 PNG，保留完整分辨率。',
  output_scaled: '显式选择的格式尺寸超限，已缩小输出 Tile；实际尺寸见输出计划。需要完整尺寸时选择 PNG/TIFF。',
  output_format_defaulted: '输入后缀无法推导输出格式，本次使用 PNG。',
  output_extension_adjusted: '实际文件后缀遵循显式选择的输出格式。',
  library_write_failed: '图库写入或事务提交失败，请检查磁盘空间和数据库访问权限。',
  artifact_changed: '文件已被其他操作改写，不能再作为此任务的原始结果下载。',
  feature_cache_failed: '特征缓存未能写入，请检查图库目录和访问权限。'
};
function diagnosticHint(diagnostic) {
  return diagnostic && DIAGNOSTIC_HINTS[diagnostic.code] || '查看技术详情中的具体原因、相关字段和路径。';
}
function isLibraryFileDiagnostic(diagnostic) {
  const code = diagnostic?.code || '';
  return code.startsWith('library_lock_') || code.startsWith('library_path_');
}
function apiFailureMessage(data, fallback) {
  const diagnostic = data?.diagnostic;
  if (!isLibraryFileDiagnostic(diagnostic)) return data?.message || fallback;
  // 紧凑状态栏没有技术详情区，直接保留后端报告的路径、等待时间和系统错误码。
  return [diagnosticHint(diagnostic), diagnostic.message || data.message].filter(Boolean).join(' ');
}
function renderTaskProgress(job) {
  const active = ['running', 'queued'].includes(job.state);
  if (!job.progress && !active) return '';
  return '<div class="task-progress">' + progressContent(job.progress, '等待执行', active) + '</div>';
}
function renderOutputPlan(job) {
  const plan = job.runtime && job.runtime.outputPlan;
  if (!plan) return '';
  const source = {explicit:'显式选择',output_extension:'输出文件后缀',input_extension:'输入文件后缀',fallback:'PNG 回退'}[plan.formatSource] || plan.formatSource;
  const size = (w,h) => Number(w) + ' × ' + Number(h);
  let html = '<section class="task-section output-plan"><h3>输出计划</h3><p>格式来源：' + escapeHtml(source) + '</p>';
  html += '<p>适配前：' + escapeHtml(String(plan.requestedFormat).toUpperCase()) + ' · ' + size(plan.originalWidth, plan.originalHeight) +
    ' · Tile ' + size(plan.originalTileWidth, plan.originalTileHeight) + '</p>';
  html += '<p>计划输出：' + escapeHtml(String(plan.format).toUpperCase()) + ' · ' + size(plan.width, plan.height) +
    ' · Tile ' + size(plan.tileWidth, plan.tileHeight) + '</p>';
  if (plan.formatChanged) html += '<p>自动模式尺寸超限，改存 PNG 并保留完整尺寸。</p>';
  if (plan.scaled) html += '<p>显式格式尺寸超限，已缩小输出 Tile；整数取整可能略微改变比例。</p>';
  html += '<p>计划路径：<code>' + escapeHtml(plan.path) + '</code></p><p class="hint">计划不代表文件已保存；下载和路径复制请使用下方实际结果。</p></section>';
  return html;
}
function matchingBackendName(value) {
  return {cpu: 'CPU', cuda: 'CUDA', template_cuda: 'CUDA（模板）', compatible_cuda: 'CUDA（兼容）',
    vulkan: 'Vulkan', metal: 'Metal', none: '不适用'}[value] || value || '待确认';
}
function computeStatusLabel(state) {
  return !serverAvailable ? '上次状态 · 已断开' :
    ({queued:'等待执行',running:'运行中',succeeded:'本次使用',failed:'失败时状态',canceled:'取消时状态',stale:'上次预览'}[state] || '本次使用');
}
function renderSmartCropStatus(metrics, device) {
  return '<p>裁剪推理 · ' + escapeHtml(device) + '</p><p>CUDA ' + Number(metrics.smartCropCudaImages || 0) +
    ' 张 · CPU ' + Number(metrics.smartCropCpuImages || 0) + ' 张 · 回退 ' + Number(metrics.smartCropCudaFallbacks || 0) +
    ' 次 · 恢复 ' + Number(metrics.smartCropCudaRecoveries || 0) + ' 次</p>';
}
function renderComputeStatusDetails(runtime, state) {
  if (state === 'queued') return '<p class="hint">等待任务开始，实际后端将在资源准备后确认。</p>';
  runtime = runtime || {};
  const metrics = runtime.metrics || {};
  if (runtime.kernelVersion === 'opencv-dnn') {
    const device = runtime.device === 'mixed' ? 'CUDA + CPU（混用）' : String(runtime.device || '待确认').toUpperCase();
    return renderSmartCropStatus(metrics, device) +
      (runtime.fallbackReason ? '<p class="hint">最近回退 · ' + escapeHtml(runtime.fallbackReason) + '</p>' : '');
  }
  const features = runtime.featureBackend, scoring = runtime.scoreBackend;
  let html = '<div class="compute-status-grid"><span>特征提取<strong>' + escapeHtml(matchingBackendName(features)) + '</strong></span>' +
    '<span>候选评分<strong>' + escapeHtml(matchingBackendName(scoring)) + '</strong></span></div>';
  const backends = [features, scoring].filter(value => value && value !== 'none');
  const cpuOnly = backends.length && backends.every(value => value === 'cpu');
  const deviceId = cpuOnly ? 'cpu' : runtime.device;
  const device = (serviceInfo?.devices || []).find(item => item.id === deviceId);
  if (deviceId) html += '<p>设备 · ' + escapeHtml(device?.name || deviceId) + (device && device.id !== 'cpu' ? ' <span class="hint">(' + escapeHtml(device.id) + ')</span>' : '') + '</p>';
  const mode = runtime.scoreMode === 'fast' && !runtime.kernelVersion?.includes(':fp32-v')
    ? '历史实现' : savedScoreMode(runtime.scoreMode);
  if (mode && scoring && scoring !== 'none') html += '<p>评分精度 · ' + escapeHtml(mode) + '</p>';
  if (!backends.length && !deviceId) html += '<p class="hint">正在确认执行设备与后端…</p>';
  if (runtime.fallbackReason) html += '<p class="hint">CPU 回退 · ' + escapeHtml(runtime.fallbackReason) + '</p>';
  if (metrics.smartCropCudaFallbacks !== undefined) {
    const devices = [metrics.smartCropCudaImages ? 'CUDA' : '', metrics.smartCropCpuImages ? 'CPU' : ''].filter(Boolean);
    html += renderSmartCropStatus(metrics, devices.join(' + ') || '暂无图片完成推理');
  }
  return html;
}
function renderComputeStatus(runtime, state = 'running') {
  return '<section class="compute-status" aria-label="实际计算后端"><div class="compute-status-heading"><strong>实际计算后端</strong><span class="compute-status-badge">' +
    computeStatusLabel(state) + '</span></div>' + renderComputeStatusDetails(runtime, state) + '</section>';
}
function renderTaskDiagnostic(job) {
  let html = '';
  if (job.diagnostic) {
    const d = job.diagnostic;
    html += '<div class="diagnostic-error"><strong>失败原因 · ' + escapeHtml(d.code) + '</strong><p>' + escapeHtml(diagnosticHint(d)) + '</p>' +
      '<details data-section="error"' + (isLibraryFileDiagnostic(d) ? ' open' : '') + '><summary>技术详情</summary><pre>' +
      escapeHtml([d.message, d.field ? '字段：' + d.field : '', d.path ? '路径：' + d.path : ''].filter(Boolean).join('\n')) + '</pre></details></div>';
  }
  if (job.warningCount) {
    html += '<div class="diagnostic-warning"><strong>警告 ' + Number(job.warningCount) + ' 项</strong>';
    for (const warning of job.warnings || []) {
      html += '<p>' + escapeHtml(diagnosticHint(warning)) + '（' + Number(warning.count) + '）</p><details data-section="warning-' + escapeAttr(warning.code) + '"><summary>' + escapeHtml(warning.code) + '</summary><pre>' +
        escapeHtml([warning.message, ...(warning.paths || [])].join('\n')) + '</pre></details>';
    }
    html += '</div>';
  }
  html += renderOutputPlan(job);
  if (job.runtime) {
    const runtime = job.runtime;
    html += taskMetrics.render(job);
    html += libraryVisuals.buildSummary(runtime.build);
    if (runtime.avif) {
      html += '<p>AVIF ' + escapeHtml(avifGridPolicyLabel(runtime.avif)) + '</p>';
      const metrics = runtime.metrics;
      if (runtime.avif.grid && metrics?.avifGridCells) {
        const number = key => Number(metrics[key] || 0).toLocaleString('zh-CN');
        if (runtime.avif.materialAligned && metrics.avifEquivalentMaterials) {
          html += '<p>每块 ' + Number(runtime.avif.materialsPerBlockX) + ' × ' + Number(runtime.avif.materialsPerBlockY) +
            ' 张素材 · 等效编码 ' + number('avifEquivalentMaterials') + ' 张 · 理论编码面积节省 ' +
            (100 * metrics.avifAreaSavedRatio).toFixed(2) + '%</p>';
        }
        html += '<p>已编码 ' + number('avifActualEncodes') + ' / ' + number('avifUniqueEncodeTasks') +
          ' 次 · 素材复用 ' + number('avifMaterialReuseHits') + ' 块 · 码流去重 ' + number('avifPayloadDedupHits') +
          ' 块 · 节省 ' + number('avifDedupSavedBytes') + ' 字节</p>';
      }
    }
    if (Object.keys(runtime.metrics || {}).length) html += '<details data-section="metrics"><summary>性能详情（并行阶段不可相加）</summary><pre>' + escapeHtml(JSON.stringify(runtime.metrics, null, 2)) + '</pre></details>';
  }
  if (hasFeature('job-diagnostics')) {
    const text = taskStore.events.map(item => '#' + item.sequence + ' [' + item.severity + '] ' + (STAGE_LABELS[item.stage] || item.stage || '') + ' · ' + item.code + '\n' + item.message).join('\n\n');
    html += '<details data-section="events"><summary>运行诊断记录' + (taskStore.truncated ? '（早期记录已截断）' : '') + '</summary><pre class="task-events">' + escapeHtml(text || '暂无诊断记录') + '</pre></details>';
  }
  return html;
}
function renderTaskArea() {
  const list = document.getElementById('task-list');
  if (!list) return;
  const count = document.getElementById('task-count');
  const active = taskStore.jobs.filter(job => ['running', 'queued'].includes(job.state)).length;
  count.textContent = active ? `${active} 进行中` : taskStore.jobs.length;
  count.hidden = !taskStore.jobs.length;
  document.getElementById('task-section').classList.toggle('has-jobs', !!taskStore.jobs.length || !!taskStore.detail);
  list.innerHTML = taskStore.jobs.length ? taskStore.jobs.map(job => '<button class="task-item' + (job.id === taskStore.selectedId ? ' selected' : '') + '" data-job-id="' + escapeAttr(job.id) + '"><strong>' +
    escapeHtml(jobTypeLabel(job.type)) + ' · ' + escapeHtml(job.id) + '</strong><br>' + escapeHtml(({queued:'等待中',running:'运行中',succeeded:'已完成',failed:'失败',canceled:'已取消'})[job.state] || job.state) +
    ' · ' + escapeHtml(renderJobTiming(job)) + (job.progress && job.progress.stage ? ' · ' + escapeHtml(STAGE_LABELS[job.progress.stage] || job.progress.stage) : '') + (job.warningCount ? ' · 警告 ' + Number(job.warningCount) : '') + '</button>').join('') : '<p class="hint">暂无任务。提交后可在这里持续跟踪。</p>';
  document.getElementById('task-note').textContent = taskStore.note;
  const job = taskStore.detail;
  const cancel = document.getElementById('btn-cancel-job');
  cancel.disabled = !job?.canCancel;
  cancel.title = '取消排队或正在编码的 AVIF Grid 任务';
  for (const id of ['btn-restore-task', 'btn-copy-diagnostics', 'btn-export-diagnostics']) document.getElementById(id).disabled = !job;
  const detail = document.getElementById('task-detail');
  let html = job ? renderJobStatus(job) + renderComputeStatus(job.runtime, job.state) + renderTaskProgress(job) + renderTaskDiagnostic(job) : '<p class="hint">选择任务查看进度和诊断。</p>';
  if (job && typeof renderTaskArtifacts === 'function') html += renderTaskArtifacts(job);
  if (html !== taskStore.rendered) {
    const opened = Array.from(detail.querySelectorAll('details[open]')).map(item => item.dataset.section);
    const log = detail.querySelector('.task-events');
    const top = log && log.scrollTop;
    const oldPreview = detail.querySelector('img[data-preview]');
    detail.innerHTML = html;
    libraryVisuals.paint(detail);
    const newPreview = detail.querySelector('img[data-preview]');
    if (oldPreview && newPreview && oldPreview.src === newPreview.src) newPreview.replaceWith(oldPreview);
    for (const item of detail.querySelectorAll('details')) if (opened.includes(item.dataset.section)) item.open = true;
    const nextLog = detail.querySelector('.task-events');
    if (nextLog && top !== null) nextLog.scrollTop = top;
    taskStore.rendered = html;
  }
  syncProgressTime(detail, job?.jobElapsedSeconds ?? job?.progress?.elapsedSeconds,
    job ? taskStore.sessionId + ':' + job.id + ':' + job.state : '');
  renderTaskAnalysis(job);
  taskHistory.update();
}
function diagnosticDocument() {
  return { exportedAt: new Date().toISOString(), sessionId: taskStore.sessionId, service: serviceInfo,
    job: taskStore.detail, events: taskStore.events, truncated: taskStore.truncated, dropped: taskStore.dropped };
}
async function copyDiagnostics() {
  try { await copyTextToClipboard(JSON.stringify(diagnosticDocument(), null, 2)); taskStore.note = '诊断已复制。'; }
  catch (_) { taskStore.note = '复制失败，请使用导出诊断。'; }
  renderTaskArea();
}
function exportDiagnostics() {
  const blob = new Blob([JSON.stringify(diagnosticDocument(), null, 2)], { type: 'application/json' });
  const url = URL.createObjectURL(blob);
  const link = document.createElement('a');
  link.href = url; link.download = (taskStore.selectedId || 'mosaicraft') + '-diagnostics.json'; link.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}
function restoreTaskParameters() {
  if (typeof restoreRequestParameters === 'function') restoreRequestParameters(taskStore.detail);
  else { taskStore.note = '此服务未提供可恢复的参数。'; renderTaskArea(); }
}
document.addEventListener('click', event => {
  const item = event.target.closest && event.target.closest('[data-job-id]');
  if (item) { taskStore.note = ''; setCurrentJob(item.dataset.jobId); }
});
