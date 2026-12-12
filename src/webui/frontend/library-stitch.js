const libraryStitch = (() => {
  const field = suffix => document.getElementById('stitch-' + suffix);
  const canvas = field('canvas');
  const context = canvas.getContext('2d');
  const {geometry, visible, clamp} = MosaicraftViewport;
  let layout = null, overview = null, detail = null, requestedRegion = '';
  let layoutTimer, regionTimer, revision = 0, wantsPreview = false, exporting = false;
  let scale = 1, centerX = 0, centerY = 0, fitted = true, pointer = null;

  function update() {
    const mode = field('aspect').value;
    const format = field('format').value;
    field('custom-row').hidden = mode !== 'ratio';
    field('columns-row').hidden = mode !== 'columns';
    field('quality-row').hidden = format !== 'jpg' && format !== 'webp';
    field('png-row').hidden = format !== 'png';
    field('load').disabled = !serverAvailable || !val('stitch-db');
    field('fit').disabled = !layout;
    const formatError = layout?.formats?.[format] || '';
    field('format-error').textContent = formatError;
    field('export').disabled = exporting || !serverAvailable || !layout || !!formatError || !val('stitch-output');
  }

  function imageFor(sheet, key) {
    return new Promise((resolve, reject) => {
      const image = new Image();
      image.onload = () => resolve(image);
      image.onerror = reject;
      image.src = SERVER_URL + '/api/db/catalog/' + encodeURIComponent(sheet.id) + '/image/' + key;
    });
  }

  function invalidate() {
    ++revision;
    clearTimeout(layoutTimer);
    clearTimeout(regionTimer);
    layout = overview = detail = null;
    requestedRegion = '';
    field('info').textContent = '';
    field('status').textContent = '';
    update();
    draw();
  }

  function layoutOptions() {
    const selected = field('aspect').value;
    const request = {dbPath: requireValue('stitch-db', '图库')};
    if (selected === 'columns') {
      request.columns = field('columns').valueAsNumber;
      if (!Number.isInteger(request.columns) || !field('columns').checkValidity()) {
        throw uiFieldError('stitch-columns', '请输入正整数列数。');
      }
    } else {
      request.aspect = selected === 'ratio' ? field('custom').value.trim() : selected;
      if (!/^[0-9]+:[0-9]+$/.test(request.aspect) || request.aspect.split(':').some(n => !Number(n))) {
        throw uiFieldError('stitch-custom', '请输入宽:高格式的比例，例如 4:3。');
      }
    }
    return request;
  }

  function exportOptions() {
    const format = field('format').value;
    const options = {...layoutOptions(), outputPath: requireValue('stitch-output', '输出路径'), format,
      generatePreview: field('thumbnail').checked, overwrite: field('overwrite').checked};
    setIfNumber(options, 'threads', 'stitch-threads', '线程上限', {integer:true, min:0, max:256});
    if (format === 'png') setIfNumber(options, 'pngLevel', 'stitch-png', '压缩级别', {integer:true, min:1, max:9});
    if (format === 'jpg' || format === 'webp') setIfNumber(options, 'quality', 'stitch-quality', '质量', {integer:true, min:1, max:100});
    return options;
  }

  async function loadLayout() {
    wantsPreview = true;
    invalidate();
    if (!serverAvailable) return;
    let request;
    try { request = {...layoutOptions(), sort:'number'}; }
    catch (error) { field('status').textContent = error.message; return; }
    const current = revision;
    field('status').textContent = '正在读取图库…';
    const result = await postJson('/api/db/catalog', request);
    if (current !== revision) return;
    if (!result.ok || !result.catalog?.formats) {
      field('status').textContent = result.diagnostic?.message || result.message || '无法读取图库布局。';
      return;
    }
    layout = result.catalog;
    const {total, columns, rows, width, height} = layout;
    field('info').textContent = `${total.toLocaleString()} 张 · ${columns} 列 × ${rows} 行 · ${width.toLocaleString()} × ${height.toLocaleString()} 像素`;
    field('status').textContent = '正在生成整库预览…';
    fit();
    update();
    try {
      const image = await imageFor(layout, 'overview');
      if (current !== revision) return;
      overview = image;
      field('status').textContent = '';
      draw();
    } catch {
      if (current === revision) field('status').textContent = '无法加载预览图，请重新加载预览。';
    }
  }

  function fitScale() {
    return Math.min(1, canvas.clientWidth / layout.width, canvas.clientHeight / layout.height) * layout.tileHeight;
  }

  function fit() {
    if (!layout) return;
    fitted = true;
    centerX = layout.columns / 2;
    centerY = layout.rows / 2;
    draw();
  }

  function viewport() {
    return geometry(canvas.clientWidth, canvas.clientHeight, layout.columns, layout.rows,
      layout.tileWidth / layout.tileHeight, scale, centerX, centerY);
  }

  function draw() {
    clearTimeout(regionTimer);
    if (!canvas.clientWidth || !canvas.clientHeight) return;
    const density = Math.min(2, devicePixelRatio || 1);
    const w = Math.round(canvas.clientWidth * density), h = Math.round(canvas.clientHeight * density);
    if (canvas.width !== w) canvas.width = w;
    if (canvas.height !== h) canvas.height = h;
    context.setTransform(density, 0, 0, density, 0, 0);
    context.clearRect(0, 0, canvas.clientWidth, canvas.clientHeight);
    if (!layout) return;
    if (fitted) scale = fitScale();
    const g = viewport();
    const width = g.tw * layout.columns, height = g.th * layout.rows;
    const shade = layout.background;
    context.fillStyle = `rgb(${shade}, ${shade}, ${shade})`;
    context.fillRect(g.x, g.y, width, height);
    if (overview) context.drawImage(overview, g.x, g.y, width, height);
    if (detail) {
      const {image, x, y, columns, rows} = detail;
      context.drawImage(image, g.x + x * g.tw, g.y + y * g.th, columns * g.tw, rows * g.th);
    }
    if (!fitted && Math.max(width, height) * density > 1200) {
      const {firstCol, lastCol, firstRow, lastRow} = visible(g,
        {x0: 0, y0: 0, x1: g.width, y1: g.height}, layout.columns, layout.rows);
      const columns = lastCol - firstCol, rows = lastRow - firstRow;
      if (columns > 0 && rows > 0) {
        const edge = clamp(Math.ceil(Math.max(columns * g.tw, rows * g.th) * density / 128) * 128, 256, 1600);
        const key = [firstCol, firstRow, columns, rows, edge].join('-');
        if (requestedRegion !== key) {
          regionTimer = setTimeout(() => loadRegion(key, firstCol, firstRow, columns, rows), 120);
        }
      }
    }
  }

  async function loadRegion(key, x, y, columns, rows) {
    const sheet = layout;
    requestedRegion = key;
    try {
      const image = await imageFor(sheet, key);
      if (layout !== sheet || requestedRegion !== key) return;
      detail = {image, x, y, columns, rows};
      draw();
    } catch {
      if (layout === sheet && requestedRegion === key) requestedRegion = '';
    }
  }

  function zoom(factor, x, y) {
    if (!layout) return;
    const g = viewport();
    const next = clamp(scale * factor, fitScale(), layout.tileHeight * 8);
    const sourceX = (x - g.x) / g.tw, sourceY = (y - g.y) / g.th;
    centerX = sourceX + (g.width / 2 - x) / (next * layout.tileWidth / layout.tileHeight);
    centerY = sourceY + (g.height / 2 - y) / next;
    scale = next;
    fitted = false;
    draw();
  }

  canvas.addEventListener('wheel', event => {
    if (!layout) return;
    event.preventDefault();
    const unit = event.deltaMode ? 25 : 1;
    zoom(Math.exp(clamp(-event.deltaY * unit / 260, -2, 2)), event.offsetX, event.offsetY);
  }, {passive: false});
  canvas.addEventListener('keydown', event => {
    if (!layout || !['+', '=', '-', '0', '1'].includes(event.key)) return;
    event.preventDefault();
    if (event.key === '0') fit();
    else zoom(event.key === '1' ? layout.tileHeight / scale : event.key === '-' ? 0.8 : 1.25,
      canvas.clientWidth / 2, canvas.clientHeight / 2);
  });
  canvas.addEventListener('pointerdown', event => {
    if (!layout || event.button !== 0 || pointer) return;
    pointer = {id: event.pointerId, x: event.clientX, y: event.clientY};
    canvas.setPointerCapture(event.pointerId);
  });
  canvas.addEventListener('pointermove', event => {
    if (!layout || pointer?.id !== event.pointerId) return;
    const g = viewport();
    centerX = (g.width / 2 - g.x - event.clientX + pointer.x) / g.tw;
    centerY = (g.height / 2 - g.y - event.clientY + pointer.y) / g.th;
    pointer.x = event.clientX;
    pointer.y = event.clientY;
    draw();
  });
  canvas.addEventListener('lostpointercapture', () => { pointer = null; });
  new ResizeObserver(draw).observe(canvas);

  field('load').addEventListener('click', loadLayout);
  field('fit').addEventListener('click', fit);
  function changeLibrary() {
    wantsPreview = false;
    invalidate();
  }
  field('db').addEventListener('input', changeLibrary);
  field('db').addEventListener('change', changeLibrary);
  for (const key of ['aspect', 'custom', 'columns']) {
    field(key).addEventListener('input', () => {
      invalidate();
      if (wantsPreview) layoutTimer = setTimeout(loadLayout, 240);
    });
  }
  field('format').addEventListener('input', () => {
    field('output').value = field('output').value.replace(/[.](png|jpe?g|webp|tiff?)$/i, '.' + field('format').value);
    update();
  });
  field('output').addEventListener('input', update);
  field('export').addEventListener('click', async () => {
    if (!layout || exporting) return;
    let options;
    try { options = exportOptions(); }
    catch (error) { highlightDiagnostic(error); return; }
    const result = field('result');
    result.replaceChildren();
    exporting = true;
    update();
    try {
      rememberPath('stitch-output');
      const response = await runDatabaseJob('stitch', {
        catalogId: layout.id, outputPath: options.outputPath, format: options.format,
        quality: options.quality, pngLevel: options.pngLevel, threads: options.threads,
        thumbnail: options.generatePreview, overwrite: options.overwrite
      }, result);
      if (response.ok) {
        result.textContent = '已导出。在「任务与结果」中下载主图和所选的预览图。';
      } else {
        renderFailure(result, response);
      }
    } finally {
      exporting = false;
      update();
    }
  });
  return {update, exportOptions};
})();
