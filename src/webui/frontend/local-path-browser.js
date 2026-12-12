const localPathBrowser = (() => {
  const byId = name => document.getElementById('local-path-' + name);
  const dialog = byId('dialog');
  const address = byId('address');
  const parent = byId('parent');
  const root = byId('root');
  const entries = byId('entries');
  const status = byId('status');
  const previous = byId('previous');
  const next = byId('next');
  const select = byId('select');
  const browseImage = document.querySelector('[data-browse-path="m-input"]');
  const picker = document.querySelector('.target-picker');
  const caption = picker.querySelector('span');
  picker.addEventListener('click', () => browseImage.click());

  // A small, local tile illustration, not a thumbnail of the user's file.
  const canvas = document.getElementById('m-landscape');
  const ctx = canvas.getContext('2d');
  const palette = ['#202945', '#263462', '#2d3c81', '#3b4e99', '#4876bd', '#4ea4ef', '#87bee9', '#a9cfee'];
  if (ctx) {
    for (let x = 0; x < canvas.width; x++) {
      for (let y = 0; y < canvas.height; y++) {
        const light = Math.hypot(x - 59, y - 6);
        const distance = y - (10 + 3 * Math.cos(x * .23) + 2 * Math.sin(x * .38));
        const texture = Math.sin(13 * x + 7 * y) * .6;
        let tone = light < 3 ? 7 : 5 - light * .12;
        if (distance > 0) tone = 4 - distance * .2 + texture;
        if (y > 17 + 3 * Math.cos(x * .17)) tone = 1 + texture;
        ctx.fillStyle = palette[Math.max(0, Math.round(tone))];
        ctx.fillRect(x, y, 1, 1);
      }
    }
  }
  // Use the same picker for library paths everywhere; the service accepts directories as well as .db files.
  for (const [id, category] of Object.entries(PATH_FIELDS)) {
    if (category !== 'databases' && !['b-output', 'b-input', 'i-input'].includes(id)) continue;
    const input = document.getElementById(id);
    const row = document.createElement('div');
    row.className = 'path-field';
    const button = browseImage.cloneNode(true);
    button.dataset.browsePath = id;
    const name = {'b-input':'素材目录', 'b-output':'输出目录', 'i-input':'查询图片'}[id] || '图库目录';
    button.setAttribute('aria-label', '浏览' + name);
    input.before(row);
    row.append(input, button);
  }
  const buttons = [...document.querySelectorAll('[data-browse-path]')];
  let target = null;
  let kind = '';
  let page = null;
  let revision = 0;

  function pick(path) {
    target.value = path;
    target.dispatchEvent(new Event('change', {bubbles: true}));
    dialog.close();
  }

  async function load(path, offset = 0) {
    const request = ++revision;
    const previousAddress = address.value;
    page = null;
    parent.disabled = true;
    previous.hidden = next.hidden = select.hidden = true;
    entries.replaceChildren();
    status.textContent = '正在读取目录…';
    const data = await postJson('/api/local/paths', {kind, path, offset});
    if (request !== revision || !dialog.open) return;
    if (!data.ok || !data.paths) {
      status.textContent = data.status === 400 ? '无法读取此目录。请检查路径或返回服务目录。' : data.message || '无法读取目录。';
      return;
    }
    page = data.paths;
    // Do not overwrite a path pasted while the directory listing was in flight.
    if (address.value === previousAddress) address.value = page.directory;
    parent.disabled = !page.parent;
    previous.hidden = !page.offset;
    next.hidden = !page.more;
    select.hidden = kind !== 'directory';
    const defaultRoot = new Option('切换磁盘', '');
    root.replaceChildren(defaultRoot, ...page.roots.map(path => new Option(path, path)));
    root.hidden = !page.roots.length;
    status.textContent = page.entries.length ? '' : (kind === 'image' ? '此目录没有可选图片。' : '此目录没有子目录。');
    for (const entry of page.entries) {
      const button = document.createElement('button');
      button.type = 'button';
      button.className = 'btn btn-secondary';
      button.textContent = entry.directory ? `目录 · ${entry.name}` : entry.name;
      button.addEventListener('click', () => {
        if (entry.directory) {
          address.focus();
          void load(entry.path);
        } else pick(entry.path);
      });
      entries.append(button);
    }
  }

  for (const button of buttons) {
    button.addEventListener('click', () => {
      target = document.getElementById(button.dataset.browsePath);
      const category = PATH_FIELDS[target.id];
      kind = category === 'images' ? 'image' : 'directory';
      byId('heading').textContent = button.getAttribute('aria-label').replace(/^浏览/, '选择');
      address.value = category === 'databases' ? libraryDirectory(val(target.id)) : val(target.id);
      root.hidden = true;
      dialog.showModal();
      void load(address.value);
    });
  }
  byId('form').addEventListener('submit', event => {
    event.preventDefault();
    void load(normalizePath(address.value));
  });
  root.addEventListener('change', () => {
    if (root.value) void load(root.value);
  });
  parent.addEventListener('click', () => { if (page?.parent) void load(page.parent); });
  byId('home').addEventListener('click', () => { void load(''); });
  previous.addEventListener('click', () => { if (page) void load(page.directory, Math.max(0, page.offset - 100)); });
  next.addEventListener('click', () => { if (page) void load(page.directory, page.offset + page.entries.length); });
  select.addEventListener('click', () => { if (page) pick(page.directory); });
  byId('cancel').addEventListener('click', () => dialog.close());

  return {
    update() {
      const available = serverAvailable && hasFeature('local-path-browser');
      for (const button of buttons) button.hidden = !available;
      picker.hidden = !available;
      const name = val('m-input').split(/[\\/]/).pop();
      const text = name || '选择目标图片';
      if (caption.lastChild.textContent !== text) caption.lastChild.textContent = text;
      picker.setAttribute('aria-label', name ? '更换目标图片：' + name : text);
    }
  };
})();
