// Task state is independent of the selected parameter tab.
const taskStore = {
  sessionId: '', selectedId: '', jobs: [], detail: null, events: [], cursor: 0,
  truncated: false, dropped: 0, timer: null, busy: false, generation: 0,
  failures: 0, note: '', rendered: ''
};
let submitting = false;

function storedJson(key, fallback) {
  try { return JSON.parse(localStorage.getItem(key)) || fallback; } catch (_) { return fallback; }
}
function saveJson(key, value) {
  try { localStorage.setItem(key, JSON.stringify(value)); } catch (_) {}
}
function hasFeature(name) {
  return !!(serviceInfo && Array.isArray(serviceInfo.features) && serviceInfo.features.includes(name));
}
function updateRunButton() {
  localPathBrowser.update();
  const state = document.getElementById('service-state');
  const label = serverAvailable ? '服务已连接' : location.protocol === 'file:' ? '独立模式' : '服务未连接';
  if (state.textContent !== label) state.textContent = label;
  state.classList.toggle('connected', serverAvailable);
  document.getElementById('tasks-link').hidden = document.getElementById('task-section').hidden;
  libraryStitch.update();
  document.getElementById('s-neutral-chroma').disabled = !serverAvailable || !apiEndpoints.some(endpoint =>
    endpoint.operation === 'databaseStats' && endpoint.queryKeys?.includes('neutralChroma'));
  const button = document.getElementById('btn-run');
  const mosaic = formModel.tab === 'mosaic';
  const offlineCopy = document.getElementById('m-copy-command');
  offlineCopy.hidden = serverAvailable;
  offlineCopy.disabled = !mosaic || document.getElementById('btn-copy-command').disabled;
  const preview = document.getElementById('m-preview-start');
  preview.hidden = !serverAvailable || !hasFeature('interactive-preview');
  preview.disabled = !mosaic || preview.hidden || !interactivePreview.canStart();
  const issue = formModel.tab === 'build' ? buildCapabilityIssue() : '';
  button.disabled = submitting || !serverAvailable || !formModel.valid || !!issue || interactivePreview.blocksRun(formModel.tab);
  button.title = issue;
  button.querySelector('span').textContent = submitting ? '处理中…' : mosaic ? (interactivePreview.hasManualEdits() ? '使用当前选图生成' : '生成马赛克') : '运行';
}
function setCurrentJob(id) {
  id = id || '';
  if (id !== taskStore.selectedId) {
    taskStore.generation++;
    taskStore.selectedId = id;
    taskStore.detail = null;
    taskStore.events = [];
    taskStore.cursor = 0;
    taskStore.truncated = false;
    taskStore.dropped = 0;
    taskStore.rendered = '';
  }
  currentJobId = id;
  if (taskStore.sessionId) saveJson('mosaicraft-task-selection-v1', { sessionId: taskStore.sessionId, id });
  renderTaskArea();
  scheduleTaskRefresh(0);
}
function applySession(id) {
  if (!id || id === taskStore.sessionId) return;
  const saved = storedJson('mosaicraft-task-selection-v1', {});
  const changed = !!taskStore.sessionId || (saved.sessionId && saved.sessionId !== id);
  taskStore.sessionId = id;
  taskStore.generation++;
  taskStore.jobs = [];
  taskStore.detail = null;
  taskStore.events = [];
  taskStore.cursor = 0;
  taskStore.truncated = false;
  taskStore.rendered = '';
  taskStore.selectedId = saved.sessionId === id ? saved.id || '' : '';
  currentJobId = taskStore.selectedId;
  if (changed) taskStore.note = '服务已重新启动，旧会话任务无法恢复；表单草稿仍保留。';
}
function startTaskMonitor() {
  document.getElementById('task-section').hidden = false;
  applySession(serviceInfo && serviceInfo.runtime && serviceInfo.runtime.sessionId);
  const cwd = serviceInfo && serviceInfo.runtime && serviceInfo.runtime.workingDirectory;
  document.getElementById('working-directory').textContent = cwd
    ? cwd : '相对路径以服务启动目录为准。';
  scheduleTaskRefresh(0);
}
function scheduleTaskRefresh(delay) {
  clearTimeout(taskStore.timer);
  taskStore.timer = setTimeout(refreshTasks, delay);
}
async function refreshTasks() {
  if (taskStore.busy) return;
  taskStore.busy = true;
  let delay = 1000;
  try {
    const list = await getJson('/api/jobs');
    if (!list.ok || !Array.isArray(list.jobs)) throw new Error(list.message || '任务列表不可用');
    const restarted = list.sessionId && taskStore.sessionId !== list.sessionId;
    const reconnected = !serverAvailable;
    if (restarted) {
      const discovery = await getJson('/api/info');
      if (!discovery.ok) throw new Error(discovery.message || '服务信息不可用');
      serviceInfo = discovery.info;
      applySession(list.sessionId);
      const cwd = serviceInfo.runtime && serviceInfo.runtime.workingDirectory;
      document.getElementById('working-directory').textContent = cwd || '相对路径以服务启动目录为准。';
    }
    serverAvailable = true;
    if (restarted || reconnected) interactivePreview.sync(formModel.tab);
    taskStore.failures = 0;
    taskStore.jobs = list.jobs;
    if (taskStore.selectedId && !list.jobs.some(job => job.id === taskStore.selectedId)) {
      taskStore.note = '所选任务记录已清理或超过保留范围；输出文件未被删除。';
      setCurrentJob('');
    }
    if (!taskStore.selectedId && list.jobs.length) {
      const active = list.jobs.find(job => job.state === 'running' || job.state === 'queued');
      setCurrentJob((active || list.jobs[0]).id);
    }
    const selected = taskStore.selectedId;
    const generation = taskStore.generation;
    if (selected) {
      const data = await getJson('/api/jobs/' + encodeURIComponent(selected));
      if (generation !== taskStore.generation || selected !== taskStore.selectedId) return;
      if (data.sessionId && data.sessionId !== taskStore.sessionId) return;
      if (!data.ok || !data.job) throw new Error(data.message || '任务详情不可用');
      taskStore.detail = data.job;
      if (hasFeature('job-diagnostics')) {
        const page = await getJson('/api/jobs/' + encodeURIComponent(selected) + '/events?after=' + taskStore.cursor + '&limit=100');
        if (generation !== taskStore.generation || selected !== taskStore.selectedId) return;
        if (page.sessionId && page.sessionId !== taskStore.sessionId) return;
        if (!page.ok) throw new Error(page.message || '诊断读取失败');
        taskStore.events.push(...(page.events || []).filter(event => event.sequence > taskStore.cursor));
        taskStore.cursor = page.nextCursor;
        taskStore.truncated = taskStore.truncated || !!page.truncated;
        taskStore.dropped = Math.max(taskStore.dropped, Number(page.dropped || 0));
        let bytes = new TextEncoder().encode(JSON.stringify(taskStore.events)).length;
        while (taskStore.events.length > 256 || bytes > 256 * 1024) {
          taskStore.events.shift();
          taskStore.truncated = true;
          bytes = new TextEncoder().encode(JSON.stringify(taskStore.events)).length;
        }
      }
    }
    renderTaskArea();
    document.getElementById('task-connection').textContent = list.jobs.length ? '当前会话保留最近 50 个完成任务。' : '当前会话暂无任务。';
    updateRunButton();
  } catch (error) {
    const disconnected = serverAvailable;
    serverAvailable = false;
    if (disconnected) interactivePreview.sync(formModel.tab);
    taskStore.failures++;
    delay = [2000, 5000, 10000][Math.min(taskStore.failures - 1, 2)];
    renderTaskArea();
    document.getElementById('task-connection').textContent = '服务连接异常，保留上次状态；' + (delay / 1000) + ' 秒后重试。' + (error.message || '');
    updateRunButton();
  } finally {
    taskStore.busy = false;
    scheduleTaskRefresh(delay);
  }
}
async function cancelCurrentJob() {
  const job = taskStore.detail;
  if (!job?.canCancel) return;
  const id = job.id;
  const generation = taskStore.generation;
  const data = await deleteJson('/api/jobs/' + encodeURIComponent(id));
  if (generation !== taskStore.generation) return;
  if (data.job) taskStore.detail = data.job;
  taskStore.note = data.ok ? '已请求取消，等待当前编码块退出。' : data.message || '取消请求失败。';
  renderTaskArea();
  scheduleTaskRefresh(0);
}
async function clearFinishedJobs() {
  const data = await deleteJson('/api/jobs');
  taskStore.note = data.ok ? '已清理 ' + Number(data.removed || 0) + ' 个完成任务记录，输出文件保留。' : data.message || '清理请求失败。';
  scheduleTaskRefresh(0);
  renderTaskArea();
}
