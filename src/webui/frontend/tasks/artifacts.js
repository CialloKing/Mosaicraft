function useTaskLibrary() {
  const job = taskStore.detail;
  const artifact = job && (job.artifacts || []).find(item => item.id === 'library');
  if (!artifact) return;
  for (const id of ['m-db','i-db','s-db','h-db','p-db','u-db','stitch-db']) {
    const field = document.getElementById(id);
    field.value = artifact.path;
    if (id === 'stitch-db') field.dispatchEvent(new Event('input'));
  }
  rememberPath('m-db');
  openTab('mosaic');
  document.getElementById('m-input').focus();
  taskStore.note = '已将此图库填入生成、查询和图库管理表单。'; renderTaskArea();
}
function artifactUrl(jobId, id) { return '/api/jobs/' + encodeURIComponent(jobId) + '/artifacts/' + encodeURIComponent(id); }
function renderTaskArtifacts(job) {
  if (!Array.isArray(job.artifacts)) return '';
  const main = job.artifacts.find(item => item.id === 'main');
  const preview = job.artifacts.find(item => item.id === 'preview');
  const library = job.artifacts.find(item => item.id === 'library');
  let html = '<section class="task-results"><h3>实际结果</h3>';
  if (main && job.state === 'failed') html += '<p class="saved-main">主图已保存；任务后续阶段失败，详情见上方诊断。</p>';
  if (job.runtime && job.runtime.width > 0) html += '<p>' + escapeHtml(job.runtime.format.toUpperCase()) + ' · ' + job.runtime.width + ' × ' + job.runtime.height + ' · 成功小块 ' + job.runtime.matched + ' · 缺失 ' + job.runtime.failed + '</p>';
  for (const item of job.artifacts) {
    if (item.kind === 'analysis-image') continue;
    const name = {main:'主图',preview:'预览',library:'图库',tiles:'输出目录',manifest:'DeepZoom 清单',viewer:'DeepZoom 查看页','library-directory':'图库目录',normalized:'归一化目录','analysis-text':'分析文本','analysis-html':'HTML 报告','analysis-data':'分析数据'}[item.id] || item.id;
    html += renderJobPath(name, item.path, '复制路径');
    if (!item.directory && !['project-entry','project-manifest'].includes(item.kind)) html += '<button class="btn btn-secondary btn-inline" data-artifact-id="' + escapeAttr(item.id) + '">下载' + escapeHtml(name) + '</button>';
  }
  const project = job.artifacts.find(item => item.id === 'project');
  if (project) html += '<p><button class="btn btn-secondary" data-use-project="' + escapeAttr(project.path) + '">回导此工程</button> <button class="btn btn-secondary" data-pack-project="' + escapeAttr(project.path) + '">打包完整工程</button></p><p class="hint">HTML 工程请下载完整 ZIP，解压后打开 index.html。</p>';
  if (library) html += '<p><button class="btn btn-secondary" onclick="useTaskLibrary()">使用此图库生成</button></p>';
  if (preview) html += '<img data-preview="true" class="result-preview" src="' + artifactUrl(job.id, preview.id) + '" alt="马赛克结果预览" onerror="this.hidden=true;this.nextElementSibling.hidden=false"><p class="hint" hidden>预览文件不可用，可能已删除或改写。</p>';
  else if (job.type === 'mosaic' && !['tiled','deepzoom','html'].includes(job.runtime && job.runtime.format)) {
    const requested = job.request && job.request.generatePreview;
    const message = requested && job.state === 'failed' ? '预览未成功保存，请查看失败诊断；主图不会自动加载。'
      : requested && ['running','queued'].includes(job.state) ? '预览生成后将在这里显示。'
      : '未生成预览。需要时请在提交前勾选“生成结果预览”；主图不会自动加载。';
    html += '<p class="hint">' + message + '</p>';
  }
  if (!job.artifacts.length) html += '<p class="hint">暂无已成功保存的产物。</p>';
  return html + '</section>';
}
async function downloadArtifact(id) {
  const job = taskStore.detail;
  if (!job) return;
  const generation = taskStore.generation;
  const path = artifactUrl(job.id, id);
  const response = await requestJson(path, {method:'HEAD'});
  if (generation !== taskStore.generation) return;
  if (!response.ok) {
    taskStore.note = response.status === 409 ? DIAGNOSTIC_HINTS.artifact_changed : response.status === 404
      ? '文件已被删除或任务记录已清理。' : '暂时无法下载文件，请检查服务连接。';
    renderTaskArea(); return;
  }
  const link = document.createElement('a'); link.href = SERVER_URL + path; link.download = ''; link.click();
}
document.addEventListener('click', event => {
  const button = event.target.closest && event.target.closest('[data-artifact-id]');
  if (button) downloadArtifact(button.dataset.artifactId);
});
