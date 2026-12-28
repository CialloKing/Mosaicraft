function runDatabaseJob(action, request, status) {
  return runResultJob('/api/jobs/database', {action, request}, 'db-' + action, status);
}

async function runResultJob(endpoint, request, type, status) {
  const progress = document.createElement('div');
  progress.className = 'task-progress';
  status.append(progress);
  const label = jobTypeLabel(type);
  showProgress(progress, null, '正在提交' + label);
  try {
    const data = await postJson(endpoint, request);
    if (!data.ok || !data.job) {
      if (data.status === 0) data.message = '提交结果未知，请先查看任务列表。' + data.message;
      return data;
    }
    const id = data.job.id;
    const path = '/api/jobs/' + encodeURIComponent(id);
    setCurrentJob(id);
    let job = data.job;
    let failures = 0;
    while (job.state === 'queued' || job.state === 'running') {
      showProgress(progress, failures ? null : job.progress, failures ? '正在重新连接 · ' + label : label,
        job.jobElapsedSeconds ?? job.progress?.elapsedSeconds, job.state);
      await new Promise(resolve => setTimeout(resolve, failures ? 1000 : 350));
      const next = await getJson(path);
      if (!next.ok || !next.job) {
        if (next.status === 0 && ++failures <= 3) {
          continue;
        }
        return next;
      }
      failures = 0;
      job = next.job;
    }
    return {...job.database, coverage: job.coverage, ok: job.state === 'succeeded', diagnostic: job.diagnostic,
      exitCode: job.exitCode, message: job.state === 'canceled' ? '排队任务已取消。' : job.message};
  } finally {
    progress.remove();
  }
}

function showSubmittedJob(status, job) {
  const link = document.createElement('a');
  link.href = '#task-section';
  link.textContent = '查看任务进度';
  status.replaceChildren(`已提交 ${job.id} · `, link);
  taskStore.note = '';
  setCurrentJob(job.id);
}

async function runCommand() {
  const tab = document.querySelector('.tab.active').dataset.cmd;
  if (tab === 'build' && buildCapabilityIssue()) return;
  if (tab === 'help' || tab === 'preview' || tab === 'dbstitch') return;
  const status = document.getElementById('run-status');
  if (submitting) return;
  status.dataset.command = tab;
  status.hidden = false;
  status.style.display = '';
  status.textContent = '正在提交任务...';
  submitting = true;
  updateRunButton();
  try {
    if (!serverAvailable) {
      throw new Error('请通过 MosaicraftWebUI.exe 打开页面后再运行');
    }
    const payload = readFormPayload(tab);
    for (const id of Object.keys(PATH_FIELDS)) rememberPath(id);
    if (tab === 'mosaic') {
      interactivePreview.bind(payload);
      const data = await postJson('/api/jobs/mosaic', payload);
      if (!data.ok || !data.job) {
        if (data.diagnostic?.code === 'preview_stale') interactivePreview.refresh();
        if (data.status === 0) data.message = '提交结果未知，请先查看任务列表，避免重复提交。' + data.message;
        renderFailure(status, data);
        return;
      }
      showSubmittedJob(status, data.job);
      return;
    }
    if (tab === 'project') {
      const action = val('r-action');
      const endpoint = action === 'info' ? '/api/project/info' : '/api/jobs/' + (action === 'render' ? 'render' : 'project-' + action);
      if (action === 'info') {
        status.innerHTML = '<div class="task-progress">' + progressContent(null, '读取工程信息') + '</div>';
      }
      const data = await postJson(endpoint, payload);
      if (!data.ok) { renderFailure(status, data); return; }
      if (action === 'info') { showProjectInfo(data.project); status.textContent = '工程信息已读取。'; return; }
      showSubmittedJob(status, data.job);
      return;
    }
    if (tab === 'build') {
      const data = await postJson('/api/jobs/build', payload);
      if (!data.ok || !data.job) {
        if (data.status === 0) data.message = '提交结果未知，请先查看任务列表，避免重复提交。' + data.message;
        renderFailure(status, data);
        return;
      }
      showSubmittedJob(status, data.job);
      return;
    }
    if (tab === 'dbstats') {
      const deep = !!val('s-deep');
      const check = !!val('s-check') || deep;
      status.replaceChildren();
      const data = await runDatabaseJob('stats', payload, status);
      if (!data.ok) {
        renderFailure(status, data);
        return;
      }
      status.innerHTML = renderDbStats(data.stats, check);
      libraryVisuals.paint(status);
      if (check) {
        const health = await runDatabaseJob('health', {dbPath: payload.dbPath, deep}, status);
        const integrity = status.querySelector('[data-library-integrity]');
        if (integrity) {
          const issues = health.diagnostic?.code === 'library_integrity_failed';
          integrity.textContent = health.ok ? '正常' : issues ? '发现异常' : '检查失败';
        }
        if (health.health) status.insertAdjacentHTML('beforeend', renderDbHealth(health.health));
        if (!health.ok) status.insertAdjacentHTML('beforeend', '<p class="hint">完整性检查 · ' +
          escapeHtml(apiFailureMessage(health, '检查失败。')) + '</p>');
      }
      libraryVisuals.mountCatalog(status, payload.dbPath);
      return;
    }
    if (tab === 'dbhealth') {
      status.replaceChildren();
      const data = await runDatabaseJob('health', payload, status);
      if (!data.ok) {
        renderFailure(status, data);
        if (data.health) status.insertAdjacentHTML('beforeend', renderDbHealth(data.health));
        return;
      }
      status.innerHTML = '<span style="color:var(--success)">✅ Done</span>' + renderDbHealth(data.health);
      return;
    }
    if (tab === 'inspect') {
      // CLI inspect calculates image features on the original and applies sizing only to grid coverage.
      const {imagePath, dbPath, ...grid} = payload;
      const data = await postJson('/api/inspect', {imagePath, dbPath});
      if (!data.ok) {
        renderFailure(status, data);
        return;
      }
      status.innerHTML = renderInspect(data.inspect);
      if (data.inspect?.databaseAvailable && hasFeature('library-visuals')) {
        const result = document.createElement('section');
        result.className = 'db-result';
        status.append(result);
        const response = await runResultJob('/api/jobs/mosaic-coverage', {inputPath:imagePath, dbPath, ...grid}, 'mosaic-coverage', result);
        libraryVisuals.renderCoverage(result, response);
      } else if (Object.keys(grid).length) {
        status.insertAdjacentHTML('beforeend', '<p class="hint">图库或覆盖分析服务不可用，仅显示原图特征。</p>');
      }
      return;
    }
    if (tab === 'dbusage') {
      const exportDir = val('u-export');
      if (exportDir && !confirm('确认导出已用图片到：' + exportDir + ' ?')) {
        status.innerHTML = '<span style="color:var(--accent)">已取消导出</span>';
        return;
      }
      status.replaceChildren();
      const data = await runDatabaseJob(exportDir ? 'export' : 'usage', payload, status);
      if (!data.ok) {
        renderFailure(status, data);
        if (data.export) status.innerHTML += renderDbUsageExport(data.export);
        return;
      }
      status.innerHTML = '<span style="color:var(--success)">✅ Done</span>' + (exportDir ? renderDbUsageExport(data.export) : renderDbUsage(data.usage));
      if (!exportDir) libraryVisuals.mountCatalog(status, payload.dbPath, 'usage');
      return;
    }
    if (tab === 'dbpurge') {
      const execute = !!val('p-force');
      if (execute && !confirm('确认实际清理孤立数据库记录？建议先取消勾选执行一次预览。')) {
        status.innerHTML = '<span style="color:var(--accent)">已取消清理</span>';
        return;
      }
      status.replaceChildren();
      const data = await runDatabaseJob('purge', payload, status);
      if (!data.ok) {
        renderFailure(status, data);
        if (data.purge) status.innerHTML += renderDbPurge(data.purge);
        return;
      }
      status.innerHTML = '<span style="color:var(--success)">✅ Done</span>' + renderDbPurge(data.purge);
      return;
    }

    throw new Error('未知功能页：' + tab);
  } catch(e) {
    renderFailure(status, { message: e.message || '请求失败', diagnostic: {code:'invalid_argument',field:e.field || '',message:e.message || '请求失败'} }, '⚠ 请求失败');
  } finally {
    submitting = false;
    updateRunButton();
  }
}
