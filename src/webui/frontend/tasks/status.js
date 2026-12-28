function renderJobStatus(job, title)
{
  const state = String(job && job.state ? job.state : 'queued');
  const color =
  {
    queued: 'var(--accent)',
    running: 'var(--accent)',
    succeeded: 'var(--success)',
    failed: 'var(--error)',
    canceled: 'var(--error)'
  }[state] || 'var(--fg2)';
  const label =
  {
    queued: '等待中',
    running: '运行中',
    succeeded: '已完成',
    failed: '失败',
    canceled: '已取消'
  }[state] || state;
  const heading = title || label;
  const meta = [
    'Job ' + (job && job.id ? job.id : '?'),
    label,
    renderJobTiming(job)
  ].filter(Boolean).join(' · ');

  let html = '<div class="job-card">';
  html += '<div class="job-title"><span style="color:' + color + '">' + escapeHtml(heading) + '</span>';
  html += '<span class="job-badge">' + escapeHtml(jobTypeLabel(job && job.type)) + '</span></div>';
  html += '<div class="job-meta">' + escapeHtml(meta) + '</div>';
  if (job && job.inputPath)
  {
    html += renderJobPath('输入', job.inputPath, '');
  }
  if (job && job.outputPath)
  {
    html += renderJobPath('请求输出', job.outputPath, '复制请求路径');
  }
  if (job && job.message && state === 'failed' && !job.diagnostic)
  {
    html += '<pre class="job-message">' + escapeHtml(job.message) + '</pre>';
  }
  html += '</div>';
  return html;
}

function jobTypeLabel(type)
{
  if (['render','project-check','project-pack'].includes(type)) return {render:'工程回导渲染','project-check':'工程检查','project-pack':'工程打包'}[type];
  const databaseLabels = {'db-stats':'图库统计','db-health':'图库完整性检查','db-usage':'素材使用统计',
    'db-export':'导出素材','db-purge':'检查或清理孤立记录','db-stitch':'导出图库拼接图'};
  if (Object.hasOwn(databaseLabels, type)) return databaseLabels[type];
  if (type === 'mosaic-coverage') return '目标与图库覆盖分析';
  if (type === 'mosaic')
  {
    return '生成马赛克';
  }
  if (type === 'build')
  {
    return '建库';
  }
  return type || '任务';
}

function renderJobPath(label, path, copyLabel)
{
  let html = '<div class="job-path"><span>' + escapeHtml(label) + '</span><code>' + escapeHtml(path) + '</code>';
  if (copyLabel)
  {
    html += '<button type="button" class="btn btn-secondary btn-inline" data-copy-text="' + escapeAttr(path) + '">' + escapeHtml(copyLabel) + '</button>';
  }
  html += '</div>';
  return html;
}

function renderJobTiming(job)
{
  if (!job)
  {
    return '';
  }
  const now = Math.floor(Date.now() / 1000);
  const created = Number(job.createdAt || 0);
  const started = Number(job.startedAt || 0);
  const finished = Number(job.finishedAt || 0);
  if (!started && finished >= created && created > 0)
  {
    return '等待 ' + formatDuration(finished - created);
  }
  if (started > 0 && finished > 0 && finished >= started)
  {
    return '耗时 ' + formatDuration(finished - started);
  }
  if (started > 0)
  {
    return '已运行 ' + formatDuration(Math.max(0, now - started));
  }
  if (created > 0)
  {
    return '已等待 ' + formatDuration(Math.max(0, now - created));
  }
  return '';
}

function formatDuration(seconds)
{
  const total = Math.max(0, Math.floor(Number(seconds) || 0));
  const mins = Math.floor(total / 60);
  const secs = total % 60;
  return mins > 0 ? (mins + 'm ' + secs + 's') : (secs + 's');
}
