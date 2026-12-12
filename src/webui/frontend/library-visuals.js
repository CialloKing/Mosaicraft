const libraryVisuals = (() => {
  const rendered = new WeakSet();
  const coverageButton = document.getElementById('m-coverage-run');
  const coverageResult = document.getElementById('m-coverage-result');
  const formatCount = new Intl.NumberFormat('zh-CN').format;
  const formatShare = new Intl.NumberFormat('zh-CN', {style: 'percent', maximumFractionDigits: 2}).format;
  const rareCellShare = 0.001;
  // 以显示色命名连续的 LAB 色相桶。各颜色在 LAB 色相环上占据的角度不同。
  const hueGroups = [
    ['红色', [1, 2]], ['橙色', [3, 4, 5]], ['黄色', [6]], ['黄绿色', [7, 8]],
    ['绿色', [9, 10]], ['青绿色', [11, 12]], ['青色', [13, 14, 15]], ['蓝色', [16, 17, 18]],
    ['蓝紫色', [19]], ['紫色', [20]], ['品红色', [21, 22]], ['玫红色', [23, 0]],
  ];

  function labColor(lightness, a, b) {
    // 图库为 OpenCV 的 D65 LAB，直接转到 D65 sRGB，超色域分量裁剪到可显示范围。
    const inverse = t => t > 6 / 29 ? t ** 3 : 3 * (6 / 29) ** 2 * (t - 4 / 29);
    const f = (lightness + 16) / 116;
    const x = 0.95047 * inverse(f + a / 500);
    const y = inverse(f);
    const z = 1.08883 * inverse(f - b / 200);
    const linear = [
      3.2404542 * x - 1.5371385 * y - 0.4985314 * z,
      -0.9692660 * x + 1.8760108 * y + 0.0415560 * z,
      0.0556434 * x - 0.2040259 * y + 1.0572252 * z,
    ];
    const channels = linear.map(channel => {
      const c = Math.min(1, Math.max(0, channel));
      return Math.round(255 * (c <= 0.0031308 ? 12.92 * c : 1.055 * c ** (1 / 2.4) - 0.055));
    });
    return `rgb(${channels.join(',')})`;
  }

  function referenceColor(row, lightness = 65, chroma = 36) {
    if (!row.bins.length) return labColor(lightness, 0, 0);
    const angle = (row.bins[0] + row.bins.length / 2) * Math.PI / 12;
    return labColor(lightness, chroma * Math.cos(angle), chroma * Math.sin(angle));
  }

  function lightnessRange(index, bands) {
    const boundary = step => Math.min(100, step * (256 / bands) * 100 / 255).toFixed(1);
    return `${index ? boundary(index) : '0'}–${index === bands - 1 ? '100' : boundary(index + 1)}`;
  }

  function brightnessChart(counts, lab = null) {
    if (!counts.length) return '';
    const peak = Math.max(1, ...counts);
    const stat = key => (Number(lab[key]) * 100 / 255).toFixed(1);
    return `<figure class="library-plot"><figcaption>亮度分布（L*）</figcaption>
      <ul class="db-histogram">${counts.map((count, i) => `<li><span>${formatCount(count)}</span>
        <span class="db-histogram-track" aria-hidden="true"><span class="db-histogram-fill" style="--portion:${100 * count / peak}%;--color:${labColor((i + .5) * 100 / counts.length, 0, 0)}"></span></span>
        <span>${lightnessRange(i, counts.length)}</span></li>`).join('')}</ul>
      ${lab ? `<p class="hint">亮度范围 ${stat('minL')}–${stat('maxL')} · 平均 ${stat('avgL')}</p>` : ''}</figure>`;
  }

  function countChart(rows, colors) {
    const peak = Math.max(1, ...rows.map(row => row.count));
    return `<figure class="library-plot"><figcaption>颜色分布</figcaption><ul class="library-colors">${rows.map(row => `
      <li style="--color:${referenceColor(row)}"><span class="library-swatch" aria-hidden="true"></span>
      <span>${row.name}</span><span class="library-color-track" aria-hidden="true"><span style="width:${100 * row.count / peak}%"></span></span>
      <strong>${formatCount(row.count)}</strong><span class="library-share">${formatShare(row.count / colors.total)}</span></li>`).join('')}</ul>
      <p class="hint">按样本的平均色分类。C* &lt; ${colors.neutralChroma ?? .5} 计为中性色。</p></figure>`;
  }

  function coverageMatrix(rows, colors) {
    const bands = colors.lightness.length;
    if (!bands || colors.hueLightness?.length !== colors.hue.length * bands || colors.grayLightness?.length !== bands) return {};
    const nonzeroIsRare = count => count > 0 && count < colors.total * rareCellShare;
    const counts = rows.map(row => row.bins.length ? colors.lightness.map((_, i) =>
      row.bins.reduce((sum, bin) => sum + colors.hueLightness[bin * bands + i], 0)) : colors.grayLightness);
    const cells = counts.flat();
    const empty = cells.filter(count => count === 0).length;
    const rare = cells.filter(nonzeroIsRare).length;
    const covered = cells.length - empty;
    const darkShare = (colors.lightness[0] + colors.lightness[1]) / colors.total;
    const least = rows.filter(row => row.bins.length).sort((a, b) => a.count - b.count).slice(0, 3)
      .map(row => `${row.name} ${formatShare(row.count / colors.total)}`).join('、');
    return {matrix: `<figure class="library-plot"><figcaption>颜色 × 亮度覆盖</figcaption>
      <p class="library-matrix-legend"><span>每格为素材数量</span><span class="library-matrix-key">0 张</span>
        <span class="library-matrix-key is-rare">少量（占全部样本 &lt;${formatShare(rareCellShare)}）</span></p>
      <div class="library-matrix-scroll" role="region" aria-label="颜色与亮度覆盖矩阵，可横向滚动" tabindex="0">
        <table class="library-matrix" aria-label="颜色与亮度覆盖矩阵"><thead><tr><th scope="col">颜色 / L*</th>
        ${colors.lightness.map((_, i) => `<th scope="col">${lightnessRange(i, bands)}</th>`).join('')}</tr></thead>
        <tbody>${rows.map((row, index) => `<tr><th scope="row">${row.name}</th>${counts[index].map((count, i) => {
          const status = count === 0 ? ' is-empty' : nonzeroIsRare(count) ? ' is-rare' : '';
          return `<td><span class="library-matrix-cell${status}" style="--color:${referenceColor(row, (i + .5) * 100 / bands)}"><span>${formatCount(count)}</span></span></td>`;
        }).join('')}</tr>`).join('')}</tbody></table>
      </div>
      <p class="hint"><span class="library-matrix-mobile">左右滚动可查看全部亮度档。 </span>色块示意各色相与亮度区间的代表色，亮度分界值取近似显示。</p></figure>`,
      note: `<section class="library-plot library-coverage-note"><h5>覆盖不足分析</h5>
        <p>已覆盖 ${covered} / ${cells.length} 个区间，${empty} 个无样本，${rare} 个样本较少。</p>
        <p>占比最少的三个色系为 ${least}。最低两档亮度合计占 ${formatShare(darkShare)}。</p></section>`};
  }

  function chromaChart(rows, colors) {
    const limits = colors.chromaLimits;
    if (!limits || colors.hueChroma?.length !== colors.hue.length * (limits.length + 1)) return '';
    const labels = [`低色度（C* &lt; ${limits[0]}）`, `中色度（${limits[0]} ≤ C* &lt; ${limits[1]}）`,
      `高色度（C* ≥ ${limits[1]}）`];
    const chromatic = rows.filter(row => row.bins.length);
    const peak = Math.max(1, ...chromatic.map(row => row.count));
    return `<figure class="library-plot"><figcaption>各颜色的色度分布</figcaption>
      <div class="library-chroma-scroll"><table class="library-chroma" aria-label="各颜色的色度分布">
        <thead><tr><th scope="col">颜色</th><th scope="col">数量分布</th>
        ${labels.map(label => `<th scope="col">${label}</th>`).join('')}</tr></thead>
        <tbody>${chromatic.map(row => {
          const counts = labels.map((_, i) => row.bins.reduce((sum, bin) => sum + colors.hueChroma[bin * labels.length + i], 0));
          const bar = counts.map((count, i) => `<span style="--color:${referenceColor(row, 65, [12, 32, 60][i])};width:${100 * count / peak}%"></span>`).join('');
          return `<tr><th scope="row">${row.name}</th><td><div class="library-color-track" aria-hidden="true">${bar}</div></td>
            ${counts.map(count => `<td>${formatCount(count)}</td>`).join('')}</tr>`;
        }).join('')}</tbody></table></div>
      <p class="hint">中性色（C* &lt; ${colors.neutralChroma}）共 ${formatCount(colors.gray)} 个。</p></figure>`;
  }

  function colorCharts(colors, title = '', lab = null) {
    if (!colors?.total) return `<p class="hint">${title || '图库'}暂无色彩样本。</p>`;
    const rows = hueGroups.map(([name, bins]) => ({
      name, bins, count: bins.reduce((sum, bin) => sum + colors.hue[bin], 0),
    }));
    rows.push({name: '中性色', bins: [], count: colors.gray});
    const {matrix = '', note = ''} = coverageMatrix(rows, colors);
    return `<section class="library-charts">${title ? `<h4>${title} · ${formatCount(colors.total)} 个样本</h4>` : ''}
      ${countChart(rows, colors)}
      ${matrix}
      ${brightnessChart(colors.lightness, lab)}
      ${note}
      <details class="library-advanced"><summary>高级分析 · LAB a/b 与色度</summary>
        <figure class="library-plot"><figcaption>平均 LAB a/b 气泡分布</figcaption>
          <label class="library-bubble-controls">参考亮度 L* <input type="range" min="0" max="100" value="65"><output>65</output></label>
          <p class="hint">气泡面积表示数量。参考亮度只改变显示颜色，超出 sRGB 色域的颜色近似显示。</p>
          <label><input type="checkbox" class="library-bubble-full"> 显示完整 a/b 范围</label>
          <div class="library-bubble-plot"><span>b* ↑</span><canvas width="384" height="384" role="img"
          aria-label="LAB a 向右、b 向上，气泡面积代表样本数量" data-axes="${colors.axes}" data-colors="${escapeAttr(JSON.stringify(colors.ab))}"></canvas>
          <span>a* →</span></div><p class="hint"><span class="library-bubble-range"></span> ·
          <span class="library-bubble-bin">移到图上查看分桶数量。</span></p></figure>
        ${chromaChart(rows, colors)}
      </details></section>`;
  }

  function canvasPixels(canvas, values, color) {
    const context = canvas.getContext('2d');
    if (!context) return;
    const pixels = context.createImageData(canvas.width, canvas.height);
    values.forEach((value, index) => pixels.data.set(color(value), index * 4));
    context.putImageData(pixels, 0, 0);
  }

  function paint(root) {
    root.querySelectorAll('canvas[data-colors]').forEach(canvas => {
      if (rendered.has(canvas)) return;
      rendered.add(canvas);
      const context = canvas.getContext('2d');
      if (!context) return;
      const values = JSON.parse(canvas.dataset.colors);
      const peak = Math.max(1, ...values);
      const axes = Number(canvas.dataset.axes);
      const size = canvas.width;
      const center = axes / 2;
      const binWidth = 256 / axes;
      // 平均色常挤在中性点附近。默认放大到有样本的范围，并保留可比较的全量坐标。
      const occupied = values.reduce((extent, count, index) => {
        if (!count) return extent;
        const a = index % axes + .5 - center;
        const b = Math.floor(index / axes) + .5 - center;
        return Math.max(extent, Math.max(Math.abs(a), Math.abs(b)) + .5);
      }, axes / 8);
      const figure = canvas.closest('figure');
      const controls = figure.querySelector('.library-bubble-controls');
      const full = figure.querySelector('.library-bubble-full');
      const extentLabel = figure.querySelector('.library-bubble-range');
      const bin = figure.querySelector('.library-bubble-bin');
      const binHint = bin.textContent;
      const slider = controls.querySelector('input');
      const output = controls.querySelector('output');
      const visible = () => full.checked ? center : occupied;
      const draw = () => {
        const lightness = slider.valueAsNumber;
        const extent = visible();
        const step = size / (2 * extent);
        output.value = lightness;
        extentLabel.textContent = `坐标 ±${extent * binWidth}`;
        context.clearRect(0, 0, size, size);
        context.strokeStyle = '#64718a';
        context.beginPath();
        context.moveTo(0, size / 2);
        context.lineTo(size, size / 2);
        context.moveTo(size / 2, 0);
        context.lineTo(size / 2, size);
        context.stroke();
        values.forEach((count, index) => {
          if (!count) return;
          const aBin = index % axes + .5 - center;
          const bBin = Math.floor(index / axes) + .5 - center;
          const radius = .46 * step * Math.sqrt(count / peak);
          context.fillStyle = labColor(lightness, aBin * binWidth, bBin * binWidth);
          context.beginPath();
          context.arc(size / 2 + aBin * step, size / 2 - bBin * step, radius, 0, 2 * Math.PI);
          context.fill();
        });
      };
      canvas.addEventListener('pointermove', event => {
        const extent = visible();
        const a = center - extent + Math.floor(2 * extent * event.offsetX / canvas.clientWidth);
        const b = center + extent - 1 - Math.floor(2 * extent * event.offsetY / canvas.clientHeight);
        if (a < 0 || a >= axes || b < 0 || b >= axes) return;
        const range = index => `${(index - center) * binWidth} 至 ${(index + 1 - center) * binWidth}`;
        bin.textContent = `a* ${range(a)} · b* ${range(b)} · ${formatCount(values[b * axes + a])} 个样本`;
      });
      canvas.addEventListener('pointerleave', () => { bin.textContent = binHint; });
      slider.addEventListener('input', draw);
      full.addEventListener('change', draw);
      draw();
    });
  }

  function buildSummary(build) {
    if (!build) return '';
    return `<section class="db-result"><p>扫描 ${build.scanned} 张 · 归一化处理 ${build.normalized} 张 · 去重 ${build.duplicates} 张 · 入库 ${build.inserted} 张</p>
      ${build.after ? `<div class="library-comparison">${colorCharts(build.before, '建库前')}${colorCharts(build.after, '建库后')}</div>` : ''}</section>`;
  }

  function mountCatalog(host, dbPath, defaultSort = 'color') {
    if (!hasFeature('library-visuals')) return;
    const section = document.createElement('details');
    section.className = 'db-result';
    section.innerHTML = `<summary>浏览素材缩略图</summary><div class="preview-toolbar">
      <label>排序 <select><option value="color">颜色</option><option value="usage">累计使用格数</option><option value="similarity">相似度</option></select></label>
      <label>参考素材 ID <input type="number" min="1" step="1"></label>
      <button type="button" class="btn btn-secondary" data-load>查看</button>
      <button type="button" class="btn btn-secondary" data-prev disabled>上一页</button>
      <button type="button" class="btn btn-secondary" data-next disabled>下一页</button></div>
      <p class="hint" role="status"></p><div class="catalog-grid"></div>`;
    const select = section.querySelector('select');
    const anchor = section.querySelector('input');
    const status = section.querySelector('[role=status]');
    const list = section.querySelector('.catalog-grid');
    const previous = section.querySelector('[data-prev]');
    const next = section.querySelector('[data-next]');
    select.value = defaultSort;
    let current = null;
    let revision = 0;

    async function load(offset = null) {
      const version = ++revision;
      status.innerHTML = '<span class="task-progress">' + progressContent(null,
        select.value === 'similarity' ? '搜索相似素材' : '读取图库目录') + '</span>';
      previous.disabled = next.disabled = true;
      const payload = {dbPath: dbPath || 'library/mosaicraft.db', sort: select.value};
      if (select.value === 'similarity') {
        if (!anchor.valueAsNumber || !anchor.checkValidity()) {
          status.textContent = '请选择或输入一张参考素材的 ID。';
          return;
        }
        payload.anchor = anchor.valueAsNumber;
      }
      const data = offset === null ? await postJson('/api/db/catalog', payload)
        : await getJson(`/api/db/catalog/${encodeURIComponent(current.id)}?offset=${offset}`);
      if (version !== revision || !section.isConnected) return;
      list.replaceChildren();
      current = data.catalog;
      if (!data.ok || !current) {
        status.textContent = apiFailureMessage(data, '无法读取素材。');
        return;
      }
      status.textContent = current.total ? `${current.offset + 1}–${current.offset + current.items.length} / ${current.total} 张` : '图库为空';
      previous.disabled = current.offset === 0;
      next.disabled = current.offset + current.items.length >= current.total;
      for (const item of current.items) {
        const button = document.createElement('button');
        button.type = 'button';
        button.className = 'btn btn-secondary';
        button.title = `以 ${item.name} 为参考查找相似素材`;
        if (item.available) {
          const image = document.createElement('img');
          image.loading = 'lazy';
          image.alt = '';
          image.src = `${SERVER_URL}/api/db/catalog/${encodeURIComponent(current.id)}/image/${item.id}-${encodeURIComponent(item.version.replaceAll(':', '-'))}`;
          button.append(image);
        }
        const extra = item.distance === undefined ? (item.tiles === undefined ? '' : ` · ${item.tiles} 格`) : ` · ${item.distance.toFixed(4)}`;
        button.append(`#${item.id}${extra}${item.available ? '' : ' · 缺失'}`);
        button.addEventListener('click', () => {
          anchor.value = item.id;
          select.value = 'similarity';
          void load();
        });
        list.append(button);
      }
    }
    section.querySelector('[data-load]').addEventListener('click', () => void load());
    previous.addEventListener('click', () => void load(Math.max(0, current.offset - 24)));
    next.addEventListener('click', () => void load(current.offset + 24));
    select.addEventListener('change', () => void load());
    section.addEventListener('toggle', () => { if (section.open && !current) void load(); });
    host.append(section);
  }

  coverageButton.addEventListener('click', async () => {
    if (!formModel.valid || formModel.tab !== 'mosaic' || !hasFeature('library-visuals')) return;
    const key = JSON.stringify(formModel.payload);
    coverageResult.replaceChildren();
    coverageButton.disabled = true;
    const data = await runResultJob('/api/jobs/mosaic-coverage', formModel.payload, 'mosaic-coverage', coverageResult);
    coverageButton.disabled = false;
    if (key !== JSON.stringify(formModel.payload)) {
      coverageResult.textContent = '';
      return;
    }
    renderCoverage(coverageResult, data);
  });

  function renderCoverage(coverageResult, data) {
    const item = data.coverage;
    if (!data.ok || !item) {
      coverageResult.textContent = apiFailureMessage(data, '无法计算覆盖。');
      return;
    }
    coverageResult.innerHTML = `<p class="hint">${item.columns} × ${item.rows} 格 · 目标工作图块平均 LAB L ±${item.lRange} · ${item.noCandidates} 格无候选 · ${item.fewCandidates} 格少于 ${item.threshold} 个候选</p>
      <figure><figcaption>亮度候选覆盖 · 红色无候选，黄色偏少，蓝色达到阈值</figcaption><canvas class="color-map" width="${item.mapColumns}" height="${item.mapRows}" role="img" aria-label="目标亮度候选覆盖图"></canvas></figure>
      <div class="library-comparison">${colorCharts(item.target, '目标格子')}${colorCharts(item.library, '图库素材')}</div>`;
    canvasPixels(coverageResult.querySelector('canvas'), item.minimumCandidates,
      count => count === 0 ? [205, 94, 108, 255] : count < item.threshold ? [222, 177, 83, 255] : [78, 136, 194, 255]);
    paint(coverageResult);
  }

  return {colorCharts, brightnessChart, paint, buildSummary, mountCatalog, renderCoverage, clearCoverage() { coverageResult.replaceChildren(); }};
})();
