function renderFailure(status, data, title) {
  const diagnostic = data && data.diagnostic;
  status.innerHTML = '<span style="color:var(--error)">' + escapeHtml(title || '操作失败') + '</span>';
  if (diagnostic) {
    status.innerHTML += '<p>' + escapeHtml(diagnosticHint(diagnostic)) + '</p><details' +
      (isLibraryFileDiagnostic(diagnostic) ? ' open' : '') + '><summary>技术详情</summary>' +
      renderMessageBlock([diagnostic.code, diagnostic.message, diagnostic.field, diagnostic.path].filter(Boolean).join('\n')) + '</details>';
    if (typeof highlightDiagnostic === 'function') highlightDiagnostic(diagnostic);
    return;
  }
  status.innerHTML += renderApiErrorDetails(data);
  if (data && data.message) status.innerHTML += renderMessageBlock(data.message);
  const suggestion = renderApiErrorSuggestion(data);
  if (suggestion) status.innerHTML += '<p>' + escapeHtml(suggestion) + '</p>';
}

function renderMessageBlock(message) {
  return '<pre style="font-size:0.7rem;margin-top:4px;max-height:200px;overflow:auto">' + escapeHtml(message) + '</pre>';
}

function renderApiErrorDetails(data) {
  if (!data) return '';
  const items = [];
  if (data.status !== undefined) items.push('HTTP ' + data.status);
  if (data.path) items.push(data.path);
  if (data.exitCode !== undefined) items.push('exitCode=' + data.exitCode);
  const field = apiErrorField(data.message || '');
  if (field) items.push('field=' + field);
  if (!items.length) return '';
  return '<br><span style="font-size:0.72rem;color:var(--fg2)">' + escapeHtml(items.join(' · ')) + '</span>';
}

function apiErrorField(message) {
  const text = String(message || '');
  const match = text.match(/^([A-Za-z][A-Za-z0-9]*)\s+(must|is)\b/);
  return match ? match[1] : '';
}

function renderApiErrorSuggestion(data) {
  if (!data) return '';
  const message = String(data.message || '');
  const field = apiErrorField(message);
  const fieldHints = {
    tileW: 'Tile 宽度不能小于 4。',
    tileH: 'Tile 高度不能小于 4。',
    candidates: '候选数不能小于 10。',
    quality: '编码质量必须在 1 到 100 之间。',
    pngLevel: 'PNG 成品压缩级别为 1～9，建库和追加为 0～9。',
    overlayStrength: '基础图叠加强度必须在 0 到 1 之间。',
    threads: '线程数必须为 0～256 的整数，0 表示自动。',
    limit: '排行数量必须为非负整数，0 表示全部。',
    imagePath: '请检查图片路径是否为空或类型错误。',
    inputPath: '请检查目标图片路径是否为空或类型错误。',
    inputDir: '请检查图库目录路径是否为空或类型错误。',
    dbPath: '请检查数据库路径是否为空或类型错误。'
  };
  if (field && fieldHints[field]) return fieldHints[field];
  if (message.indexOf('invalid JSON body') === 0) return '请求体不是合法 JSON，请重新提交。';
  if (message.indexOf('无法连接 Web UI/API') === 0) return '请确认当前页面由 MosaicraftWebUI.exe 打开，且服务仍在运行。';
  if (data.status === 404) return '请确认接口、任务 ID 或 服务版本。';
  if (data.status === 409) return '当前任务状态不允许执行该操作。';
  if (data.status >= 500) return '服务端处理失败，请查看 MosaicraftWebUI 控制台日志。';
  return '';
}

async function readJsonResponse(res) {
  const text = await res.text();
  if (!text) return { ok: res.ok };
  try {
    const data = JSON.parse(text);
    if (!res.ok && data.ok !== false) data.ok = false;
    return data;
  } catch(e) {
    return { ok: false, message: text || ('HTTP ' + res.status) };
  }
}

async function requestJson(path, options) {
  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), options && options.method === 'POST' ? 30000 : 10000);
  try {
    const res = await fetch(SERVER_URL + path, { ...(options || {}), signal: controller.signal });
    const data = await readJsonResponse(res);
    data.status = res.status;
    data.path = path;
    if (!res.ok && !data.message) data.message = 'HTTP ' + res.status;
    return data;
  } catch(e) {
    return { ok: false, status: 0, path,
      message: e.name === 'AbortError' ? '请求超时' : '无法连接 Web UI/API: ' + (e.message || 'network error') };
  } finally { clearTimeout(timer); }
}

async function getJson(path) {
  return await requestJson(path);
}

async function postJson(path, payload) {
  return await requestJson(path, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(payload)
  });
}

async function deleteJson(path) {
  return await requestJson(path, { method: 'DELETE' });
}
