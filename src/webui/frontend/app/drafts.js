function persistDraft() {
  if (restoringDraft) return;
  const fields = {};
  document.querySelectorAll('.panel:not(#panel-preview) input[id], .panel select[id]').forEach(element => {
    fields[element.id] = element.type === 'checkbox' ? element.checked : element.value;
  });
  saveJson('mosaicraft-form-v1', {version:UI_STATE_VERSION, fields, tab:document.querySelector('.tab.active').dataset.cmd});
}
function updateRecentLists() {
  const recent = storedJson('mosaicraft-recent-paths-v1', {});
  for (const category of new Set(Object.values(PATH_FIELDS))) {
    const list = document.getElementById('recent-' + category);
    list.replaceChildren();
    for (const value of (Array.isArray(recent[category]) ? recent[category] : []).slice(0, 10)) {
      const option = document.createElement('option'); option.value = value; list.appendChild(option);
    }
  }
}
function rememberPath(id) {
  const category = PATH_FIELDS[id];
  const value = val(id);
  if (!category || !value) return;
  const recent = storedJson('mosaicraft-recent-paths-v1', {});
  recent[category] = [value, ...(Array.isArray(recent[category]) ? recent[category] : []).filter(item => item !== value)].slice(0, 10);
  saveJson('mosaicraft-recent-paths-v1', recent);
  updateRecentLists();
}
function clearRecentPaths() { saveJson('mosaicraft-recent-paths-v1', {}); updateRecentLists(); }
function initializeFormUi() {
  // Keep the existing select as the sole source for draft, history and command generation.
  const mode = document.getElementById('m-mode');
  for (const button of document.querySelectorAll('[data-mode]')) {
    button.addEventListener('click', () => {
      mode.value = button.dataset.mode;
      mode.dispatchEvent(new Event('change', {bubbles:true}));
    });
  }
  for (const category of new Set(Object.values(PATH_FIELDS))) {
    const list = document.createElement('datalist'); list.id = 'recent-' + category; document.body.appendChild(list);
  }
  for (const [id, category] of Object.entries(PATH_FIELDS)) document.getElementById(id).setAttribute('list', 'recent-' + category);
  document.querySelectorAll('.field').forEach(parent => {
    const label = parent.querySelector('label'); const input = parent.querySelector('input[id], select[id]');
    if (label && input) label.htmlFor = input.id;
  });
  restoringDraft = true;
  const draft = storedJson('mosaicraft-form-v1', {});
  const validDraft = draft?.version === UI_STATE_VERSION && draft.fields && typeof draft.fields === 'object' &&
    !Array.isArray(draft.fields);
  if (validDraft) {
    draft.fields['m-score-mode'] = savedScoreMode(draft.fields['m-score-mode']);
    if (!draft.fields['b-mode']) draft.fields['b-mode'] = draft.fields['b-normonly'] ? 'normalize' : draft.fields['b-append'] ? 'add' : 'build';
    delete draft.fields['b-append']; delete draft.fields['b-normonly'];
    if (draft.fields['b-db']) draft.fields['b-output'] = libraryDirectory(draft.fields['b-db']);
    delete draft.fields['b-db']; delete draft.fields['b-force'];
    if (!draft.fields['m-mode']) {
      draft.fields['m-mode'] = draft.fields['m-deepzoom'] ? 'deepzoom' : draft.fields['m-tiled'] ? 'tiles' : 'image';
      if (!draft.fields['m-backend']) draft.fields['m-backend'] = draft.fields['m-cpu'] ? 'cpu' : 'auto';
    }
    for (const [id, value] of Object.entries(draft.fields)) {
      const element = document.getElementById(id);
      if (!element || !element.closest('.panel')) continue;
      if (element.type === 'checkbox') {
        if (typeof value === 'boolean') element.checked = value;
      } else if (typeof value === 'string') {
        // 动态设备列表还没加载，待探测完成再标记设备是否可用。
        if (id === 'm-device' || id === 'b-device') restoreDevice(id, value);
        else if (element.tagName !== 'SELECT' || [...element.options].some(option => option.value === value)) element.value = value;
      }
    }
  }
  if (validDraft && !Object.hasOwn(draft.fields, 'm-target-size')) {
    restoreTargetSize(undefined, draft.fields['m-outw'], draft.fields['m-outh'], draft.fields['m-upscale']);
  }
  document.getElementById('m-target-size').addEventListener('input', () => {
    document.getElementById('m-target-size-migration').hidden = true;
  });
  const tab = validDraft && Array.from(document.querySelectorAll('.tab')).find(item => item.dataset.cmd === draft.tab);
  if (tab) tab.click();
  restoringDraft = false;
  if (validDraft) libraryTileDefaults.sync('m-tilew' in draft.fields || 'm-tileh' in draft.fields);
  updateRecentLists(); syncPreviewOption();
  document.querySelectorAll('.panel:not(#panel-preview) input, .panel select').forEach(element => {
    if (PATH_FIELDS[element.id]) element.addEventListener('input', () => editedPaths.add(element.id));
    element.addEventListener('input', generateCommand);
    element.addEventListener('change', () => {
      if (PATH_FIELDS[element.id]) { element.value = normalizePath(element.value); rememberPath(element.id); }
      syncPreviewOption(); generateCommand();
    });
  });
}
