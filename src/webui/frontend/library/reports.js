function renderDbStats(stats, checking) {
  if (!stats || stats.empty) return '<p class="hint">数据库为空</p>';
  const size = stats.featureWidth && stats.featureHeight ? `${stats.featureWidth} × ${stats.featureHeight}` : '未知';
  return `<section class="db-result">
    <h3>图库覆盖分析</h3>
    <dl class="library-summary">
      <div><dt>素材总数</dt><dd>${escapeHtml(Number(stats.total).toLocaleString('zh-CN'))}</dd></div>
      <div><dt>归一化尺寸</dt><dd>${escapeHtml(size)}</dd></div>
      <div><dt>完整性</dt><dd data-library-integrity>${checking ? '检查中…' : '未检查'}</dd></div>
    </dl>
    ${stats.colors?.total ? libraryVisuals.colorCharts(stats.colors, '', stats.lab) :
      libraryVisuals.brightnessChart((stats.lHistogram || []).map(bin => bin.count), stats.lab)}
  </section>`;
}

function renderDbHealth(health) {
  if (!health || health.empty) return '<p class="hint">数据库为空</p>';
  const b = health.brightness || {};
  const u = health.usage || {};
  const hotspot = health.hotspot || {};
  const warnings = health.warnings || [];
  const recommendations = health.recommendations || [];
  const usedPct = Number(u.usedPct || 0);
  return `<section class="db-result">
    <p>素材 ${escapeHtml(health.total)} 张 · 缺失素材文件 ${escapeHtml(health.missingFiles || 0)} 个</p>
    <p>亮度分布 · 暗 ${Number(b.darkPct || 0).toFixed(1)}% / 中 ${Number(b.midPct || 0).toFixed(1)}% / 亮 ${Number(b.brightPct || 0).toFixed(1)}%</p>
    <div class="db-usage-track" aria-hidden="true"><span class="db-usage-fill" style="width:${usedPct}%"></span></div>
    <p>已用 ${escapeHtml(u.usedCount || 0)} 张（${usedPct.toFixed(1)}%） · 未用 ${escapeHtml(u.unusedCount || 0)} 张（${Number(u.unusedPct || 0).toFixed(1)}%）</p>
    <p>${hotspot.topHotspotCount ? `按使用次数排名前 ${escapeHtml(hotspot.topHotspotCount)} 的素材占累计格数的 ${Number(hotspot.topHotspotTilePct || 0).toFixed(1)}%` : '暂无高频素材统计'}</p>
    ${warnings.length ? `<details><summary>检查警告（${warnings.length}）</summary><ul>${warnings.map(item => `<li>${escapeHtml(item)}</li>`).join('')}</ul></details>` : '<p>未发现检查警告</p>'}
    ${recommendations.length ? `<details><summary>处理建议（${recommendations.length}）</summary><ul>${recommendations.map(item => `<li>${escapeHtml(item)}</li>`).join('')}</ul></details>` : ''}
  </section>`;
}

function renderInspect(info) {
  if (!info) return '';
  let text = 'Image: ' + info.imagePath + ' (' + info.width + 'x' + info.height + ')\n' +
    'AvgLAB: L=' + Number(info.avgL || 0).toFixed(1) + ' A=' + Number(info.avgA || 0).toFixed(1) + ' B=' + Number(info.avgB || 0).toFixed(1) + '\n' +
    'Edge density: ' + Number(info.edgeDensity || 0).toFixed(4) + '\n' +
    'LBP entropy: ' + Number(info.lbpEntropy || 0).toFixed(4);
  if (info.databaseAvailable) {
    const pct = info.databaseTotal > 0 ? Math.floor(100 * info.candidateCount / info.databaseTotal) : 0;
    text += '\n\nDatabase: ' + info.databaseTotal + ' images\n' +
      'L-range [' + Number(info.candidateMinL || 0).toFixed(1) + ', ' + Number(info.candidateMaxL || 0).toFixed(1) + ']: ' + info.candidateCount + ' candidates (' + pct + '%)\n' +
      'Library L range: [' + Number(info.libraryMinL || 0).toFixed(1) + ', ' + Number(info.libraryMaxL || 0).toFixed(1) + '] avg=' + Number(info.libraryAvgL || 0).toFixed(1) + '\n' +
      'Distribution: dark=' + info.libraryDark + ' mid=' + info.libraryMid + ' bright=' + info.libraryBright;
  }
  return '<br><pre style="font-size:0.7rem;margin-top:4px;max-height:260px;overflow:auto">' + escapeHtml(text) + '</pre>';
}

function renderDbUsage(usage) {
  if (!usage || usage.empty) return '<p class="hint">暂无使用统计</p>';
  const metric = val('u-sort') === 'tiles' ? 'tiles' : 'runs';
  const peak = Math.max(1, ...usage.top.map(item => item[metric] || 0));
  const rows = usage.top.map((item, index) => `<tr><td>${index + 1}</td><th scope="row">${escapeHtml(item.id)}</th>
    <td>${escapeHtml(item.runs)}</td><td>${escapeHtml(item.tiles)}</td>
    <td>${index < 10 ? `<span class="db-rank-track" aria-hidden="true"><span class="db-rank-fill" style="width:${100 * item[metric] / peak}%"></span></span>` : ''}</td></tr>`).join('');
  return `<section class="db-result"><table class="db-result-table"><caption>按${metric === 'tiles' ? '累计格数' : '独立目标数'}排序（同一目标只记录首次）</caption>
    <thead><tr><th scope="col">排名</th><th scope="col">素材 ID</th><th scope="col">独立目标数</th><th scope="col">累计格数</th><th scope="col">前 10 名</th></tr></thead>
    <tbody>${rows}</tbody></table></section>`;
}

function renderDbUsageExport(info) {
  if (!info) return '';
  let text = 'Exported usage images\n' +
    'Output: ' + info.outputDir + '\n' +
    'Used images: ' + info.usedCount + '\n' +
    'Exported: ' + info.exportedCount + '\n' +
    'Skipped: ' + info.skippedCount + '\n' +
    'Failed: ' + info.failedCount;
  if (info.exportedPreview && info.exportedPreview.length) {
    text += '\n\nPreview';
    info.exportedPreview.forEach(item => {
      text += '\n  id=' + item.id + ' tiles=' + item.tiles + ' -> ' + item.outputPath;
    });
  }
  if (info.errors && info.errors.length) {
    text += '\n\nWarnings';
    info.errors.forEach(item => { text += '\n  ' + item; });
  }
  return '<br><pre style="font-size:0.7rem;margin-top:4px;max-height:260px;overflow:auto">' + escapeHtml(text) + '</pre>';
}

function renderDbPurge(purge) {
  if (!purge) return '';
  let text = purge.dryRun ? 'Preview only\n' : 'Purged\n';
  text += 'Total records: ' + purge.total + '\n' +
    'Orphan records: ' + purge.orphanCount + '\n' +
    'Removed: ' + purge.removedCount + '\n' +
    'Failed: ' + purge.failedCount;
  if (purge.orphanPreview && purge.orphanPreview.length) {
    text += '\n\nPreview';
    purge.orphanPreview.forEach(item => {
      text += '\n  id=' + item.id + '  ' + item.filePath;
    });
  }
  if (purge.recommendations && purge.recommendations.length) {
    text += '\n\nRecommendations';
    purge.recommendations.forEach(item => { text += '\n  ' + item; });
  }
  if (purge.errors && purge.errors.length) {
    text += '\n\nErrors';
    purge.errors.forEach(item => { text += '\n  ' + item; });
  }
  return '<br><pre style="font-size:0.7rem;margin-top:4px;max-height:260px;overflow:auto">' + escapeHtml(text) + '</pre>';
}
