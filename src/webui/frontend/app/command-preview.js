function val(id) {
  const el = document.getElementById(id);
  if (!el) return '';
  if (el.type === 'checkbox') return el.checked;
  return PATH_FIELDS[id] ? normalizePath(el.value) : el.value.trim();
}

function generateCommand() {
  if (!restoringDraft) libraryTileDefaults.sync();
  clearFieldErrors();
  syncPreviewOption();
  const tab = document.querySelector('.tab.active').dataset.cmd;
  interactivePreview.sync(tab);
  const hasForm = tab !== 'help' && tab !== 'preview';
  const area = document.getElementById('command-area');
  area.hidden = !hasForm;
  document.getElementById('command-link').hidden = !hasForm;
  const mosaic = tab === 'mosaic';
  const actions = document.getElementById(mosaic ? 'mosaic-actions' : 'other-actions');
  const run = document.getElementById('btn-run');
  const status = document.getElementById('run-status');
  // A database report can finish after the user has switched back to the generation form.
  status.hidden = !!status.dataset.command && status.dataset.command !== tab;
  if (run.parentElement !== actions) {
    actions.prepend(run);
    document.getElementById(mosaic ? 'mosaic-run-status' : 'other-run-status').append(status);
  }
  document.getElementById('other-run').hidden = mosaic || !hasForm || tab === 'dbstitch';
  const validation = document.getElementById('m-form-validation');
  validation.hidden = true;
  validation.textContent = '';
  if (mosaic) updateMosaicSettings();
  if (!hasForm) {
    formModel = {valid:false, tab, payload:null};
    updateRunButton();
    persistDraft();
    return;
  }
  try {
    const payload = readFormPayload(tab);
    formModel = {valid:true, tab, payload};
    renderGeneratedCommand(tab, payload);
  } catch (error) {
    formModel = {valid:false, tab, payload:null};
    if (val('command-purpose') !== 'run') renderGeneratedCommand(tab, {
      appendMode:val('b-mode') === 'add', normalizeOnly:val('b-mode') === 'normalize', outputDir:val('u-export')
    });
    else {
      document.getElementById('cmd-output').textContent = '';
      document.getElementById('btn-copy-command').disabled = true;
    }
    const showError = !error.missing || editedPaths.has(error.field);
    if (val('command-purpose') === 'run') document.getElementById('command-validation').textContent = !mosaic && showError ? error.message : '';
    if (mosaic && showError) {
      validation.textContent = error.message;
      validation.hidden = false;
    }
    if (showError) highlightDiagnostic({code:'invalid_argument', field:error.field, message:error.message});
  }
  outputPlanning.sync();
  updateRunButton();
  persistDraft();
}

function updateCommandShellHint() {
  const help = val('command-purpose').startsWith('help');
  document.getElementById('command-json').disabled = help;
  document.getElementById('command-quiet').disabled = help;
  const shell = document.getElementById('command-shell').value;
  const hints = {
    powershell: '在 Windows PowerShell 5.1 中执行；用 $PSVersionTable.PSVersion 查看版本。程序在当前目录时填写 .\\mosaicraft.exe。',
    pwsh: '在 PowerShell 7.3+（pwsh）中执行；用 $PSVersionTable.PSVersion 查看版本。命令仅在本次调用内使用 Standard 参数传递。',
    cmd: '在 Windows 命令提示符 cmd.exe 中直接粘贴执行（不是 .bat 脚本）。程序在当前目录时可填写 .\\mosaicraft.exe。',
    bash: '在 Bash 中执行。Linux / WSL 当前目录的程序填写 ./mosaicraft；Git Bash 可用 ./mosaicraft.exe。',
    zsh: '在 Zsh 中执行。当前目录的程序填写 ./mosaicraft。',
    sh: '在 POSIX sh 中执行（如 dash、ash）。当前目录的程序填写 ./mosaicraft。'
  };
  document.getElementById('command-title').textContent = '生成的命令 · ' + commandShell.names[shell];
  document.getElementById('cmd-output').setAttribute('aria-label', '生成的 ' + commandShell.names[shell] + ' 命令');
  document.getElementById('command-shell-hint').textContent = hints[shell] +
    ' mosaicraft 表示从 PATH 查找；路径按所选 Shell 原样引用，不自动转换 Windows / WSL 路径。此选择只影响复制命令，“运行”仍由本地服务执行。';
}
function renderGeneratedCommand(tab, payload) {
  updateCommandShellHint();
  const output = document.getElementById('cmd-output');
  const validation = document.getElementById('command-validation');
  const button = document.getElementById('btn-copy-command');
  try {
    const commandPayload = tab === 'build' && payload.cropMode
      ? {...payload, cropDevice: val('b-crop-device')} : payload;
    output.textContent = commandFromPayload(tab, commandPayload);
    validation.textContent = '';
    button.disabled = false;
  } catch (error) {
    // Shell limitations must not disable an otherwise valid structured API request.
    output.textContent = '';
    validation.textContent = ({
      'unknown-shell': '请选择支持的命令行类型。',
      'missing-executable': '请填写 mosaicraft 程序路径。',
      'control-character': '命令参数包含换行或控制字符，无法复制为单行命令。',
      'cmd-argument': 'CMD 命令仅允许目标尺寸百分比中的 %，其他含 %、! 或双引号的参数请切换 PowerShell 或 Unix Shell；仍可点击“运行”。',
      'powershell-legacy-argument': 'PowerShell 5.1 无法可靠传递空参数或内嵌双引号，请切换 PowerShell 7.3+ 或 Unix Shell；仍可点击“运行”。'
    })[error.message] || error.message;
    button.disabled = true;
  }
}
function initializeCommandShell() {
  const saved = storedJson('mosaicraft-command-v1', {});
  const select = document.getElementById('command-shell');
  const executable = document.getElementById('command-executable');
  select.value = commandShell.supported(saved.shell) ? saved.shell :
    commandShell.defaultForPlatform(navigator.userAgentData?.platform || navigator.platform || '');
  if (typeof saved.executable === 'string') executable.value = saved.executable;
  const json = document.getElementById('command-json');
  const quiet = document.getElementById('command-quiet');
  json.checked = saved.json === true;
  quiet.checked = saved.quiet === true;
  const refresh = () => {
    saveJson('mosaicraft-command-v1', {shell:select.value, executable:executable.value, json:json.checked, quiet:quiet.checked});
    document.getElementById('copy-feedback').style.display = 'none';
    updateCommandShellHint();
    generateCommand();
  };
  select.addEventListener('change', refresh);
  for (const id of ['command-purpose','command-json','command-quiet']) document.getElementById(id).addEventListener('change', refresh);
  executable.addEventListener('input', refresh);
  updateCommandShellHint();
}

function copyCommand(trigger)
{
  if (document.getElementById('btn-copy-command').disabled) return;
  const cmd = document.getElementById('cmd-output').textContent;
  if (trigger) {
    copyTextFromButton(cmd, trigger);
    return;
  }
  copyTextToClipboard(cmd).then(() =>
  {
    const fb = document.getElementById('copy-feedback');
    fb.style.display = 'inline';
    setTimeout(() =>
    {
      fb.style.display = 'none';
    }, 2000);
  }).catch(() => { document.getElementById('command-validation').textContent = '复制失败，请手动选择命令复制。'; });
}

function copyTextToClipboard(text)
{
  if (navigator.clipboard && navigator.clipboard.writeText)
  {
    return navigator.clipboard.writeText(text).catch(() => fallbackCopyText(text));
  }
  return fallbackCopyText(text);
}

function fallbackCopyText(text)
{
  // Web UI can be opened from local files, where navigator.clipboard may be unavailable.
  return new Promise((resolve, reject) =>
  {
    const ta = document.createElement('textarea');
    ta.value = text;
    document.body.appendChild(ta);
    ta.select();
    const copied = document.execCommand('copy');
    document.body.removeChild(ta);
    if (copied) resolve(); else reject(new Error('clipboard unavailable'));
  });
}

function copyTextFromButton(text, btn)
{
  const original = btn.textContent;
  copyTextToClipboard(text).then(() =>
  {
    btn.textContent = '已复制';
    setTimeout(() =>
    {
      btn.textContent = original;
    }, 1400);
  }).catch(() => { btn.textContent = '复制失败'; });
}
