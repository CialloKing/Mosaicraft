function setIfValue(payload, key, id, mapper) {
  const raw = val(id);
  if (raw === '' || raw === false) return;
  payload[key] = mapper ? mapper(raw) : raw;
}

function requireValue(id, label) {
  const raw = val(id);
  if (raw === '') throw Object.assign(uiFieldError(id, label + ' 不能为空'), {missing:true});
  return raw;
}

function parseUiNumber(id, label, options) {
  const raw = val(id);
  if (raw === '') return null;
  const opts = options || {};
  const num = Number(raw);
  if (!Number.isFinite(num)) throw uiFieldError(id, label + ' 必须是数字');
  if (opts.integer && !Number.isInteger(num)) throw uiFieldError(id, label + ' 必须是整数');
  if (opts.min !== undefined && num < opts.min) throw uiFieldError(id, label + ' 不能小于 ' + opts.min);
  if (opts.max !== undefined && num > opts.max) throw uiFieldError(id, label + ' 不能大于 ' + opts.max);
  return num;
}

function setIfNumber(payload, key, id, label, options) {
  const num = parseUiNumber(id, label, options);
  if (num !== null) payload[key] = num;
}

function setIfSize(payload, key, id, label) {
  const raw = val(id);
  if (raw === '') return null;
  const match = raw.match(/^(\d+)x(\d+)$/i);
  if (!match) throw uiFieldError(id, label + ' 必须使用 WxH 格式');
  const w = Number(match[1]);
  const h = Number(match[2]);
  if (!Number.isSafeInteger(w) || !Number.isSafeInteger(h) || w <= 0 || h <= 0) {
    throw uiFieldError(id, label + ' 必须使用正整数 WxH 格式');
  }
  const maximum = id === 'b-normsize' ? 8192 : 1000000;
  if (w > maximum || h > maximum || w * h > 100000000) throw uiFieldError(id, label + ' 超过支持的尺寸范围');
  return { w, h };
}

function setIfChecked(payload, key, id) {
  if (val(id)) payload[key] = true;
}

function addGridFields(payload, prefix) {
  setIfNumber(payload, 'tileW', prefix + '-tilew', 'Tile 宽度', { integer: true, min: 4 });
  setIfNumber(payload, 'tileH', prefix + '-tileh', 'Tile 高度', { integer: true, min: 4 });
  // CLI 的尺寸参数必须成对；两种入口共用补齐后的宽高。
  if (payload.tileW !== undefined || payload.tileH !== undefined) {
    payload.tileW ??= CLI_DEFAULTS.mosaic.tileW;
    payload.tileH ??= CLI_DEFAULTS.mosaic.tileH;
  }
  setIfNumber(payload, 'lRange', prefix + '-lrange', 'L 亮度范围', {min:0,max:255});
  const targetSize = val(prefix + '-target-size');
  if (targetSize) {
    if (!commandShell.isTargetPercentage(targetSize)) {
      const pixels = targetSize.match(/^(\d+|auto)[xX](\d+|auto)$/)?.slice(1).filter(axis => axis !== 'auto').map(Number);
      if (!pixels?.length || pixels.some(axis => axis < 1 || axis > 1000000)) {
        throw uiFieldError(prefix + '-target-size', '须填写有效的像素尺寸（如 1200xauto），或最多三位小数的正百分比');
      }
      if (pixels.length === 2 && pixels[0] * pixels[1] > 10_000_000_000) {
        throw uiFieldError(prefix + '-target-size', '匹配前目标尺寸不能超过 100 亿像素');
      }
    }
    payload.targetSize = targetSize;
  }
}

function buildMosaicPayload(previewOnly = false) {
  const payload = {};
  payload.inputPath = requireValue('m-input', '目标图片');
  setIfValue(payload, 'dbPath', 'm-db');
  addGridFields(payload, 'm');
  setIfNumber(payload, 'candidates', 'm-candidates', '候选数', { integer: true, min: 10, max:10000 });
  setIfNumber(payload, 'topNRandom', 'm-topn', 'TopN 随机', { integer: true, min: 1, max:10000 });
  setIfNumber(payload, 'neighborWindow', 'm-nwin', '邻域窗口', { integer: true, min: 0, max:1000000 });
  setIfNumber(payload, 'neighborPenalty', 'm-npen', '邻域惩罚', {min:0});
  const outTile = setIfSize(payload, 'outputTile', 'm-otile', '输出 Tile 尺寸');
  setIfNumber(payload, 'labWeight', 'm-labw', 'LAB 权重', {min:0});
  setIfNumber(payload, 'gridWeight', 'm-gridw', 'Grid 权重', {min:0});
  setIfNumber(payload, 'tinyWeight', 'm-tinyw', 'Tiny 权重', {min:0});
  setIfNumber(payload, 'edgeWeight', 'm-edgew', 'Edge 权重', {min:0});
  setIfNumber(payload, 'lbpWeight', 'm-lbpw', 'LBP 权重', {min:0});
  setIfNumber(payload, 'usePenalty', 'm-penalty', '复用惩罚', {min:0});
  setIfChecked(payload, 'analyze', 'm-analyze');
  setIfChecked(payload, 'adaptiveWeights', 'm-adaptive');
  if (!previewOnly) {
    payload.outputPath = val('m-output') || 'output/output';
    payload.outputMode = val('m-mode');
    setIfChecked(payload, 'overwrite', 'm-overwrite');
    if (payload.outputMode === 'image') {
      setIfValue(payload, 'format', 'm-format');
      setIfValue(payload, 'writeMode', 'm-writemode');
      addAvifFields(payload, 'm');
      if (usesJxl('m')) setIfNumber(payload, 'jxlEffort', 'm-jxl-effort', 'JPEG XL 编码力度', {integer:true,min:1,max:10});
      setIfNumber(payload, 'pngLevel', 'm-pnglevel', 'PNG 压缩级别', { integer: true, min: 1, max: 9 });
      if (!document.getElementById('m-preview').disabled) setIfChecked(payload, 'generatePreview', 'm-preview');
    }
    if (payload.outputMode !== 'html') {
      setIfNumber(payload, 'quality', 'm-quality', '编码质量', { integer: true, min: 1, max: 100 });
    }
    setIfNumber(payload, 'overlayStrength', 'm-overlaystr', '基础图叠加强度', { min: 0, max: 1 });

    setIfChecked(payload, 'benchmark', 'm-benchmark');
    if (!serverAvailable || hasFeature('task-resources')) setIfChecked(payload, 'resourceMonitor', 'm-monitor');
  }
  payload.backend = val('m-backend');
  payload.device = val('m-device');
  payload.scoreMode = val('m-score-mode');
  setIfNumber(payload, 'threads', 'm-threads', '线程上限', {integer:true,min:0,max:256});
  setIfNumber(payload, 'seed', 'm-seed', '种子', {integer:true,min:0,max:4294967295});

  const weights = ['labWeight','gridWeight','tinyWeight','edgeWeight','lbpWeight'];
  if (weights.reduce((sum,key) => sum + (payload[key] === undefined ? CLI_DEFAULTS.mosaic[key] : payload[key]), 0) <= 0)
    throw uiFieldError('m-labw', '特征权重之和必须大于 0');
  if (outTile) {
    payload.nativeTileW = outTile.w;
    payload.nativeTileH = outTile.h;
  }
  return payload;
}

const avifFormFields = [["avifQuality","avif-quality","int","质量",100],["avifSpeed","avif-speed","int","编码速度",10],["avifDepth","avif-depth","int","位深",0],["avifLossless","avif-lossless","bool","RGB 像素级无损",0],["avifChroma","avif-chroma","string","色度采样",0],["avifGrid","avif-grid","string","Grid",0],["avifGridMaxBlocks","avif-grid-max-blocks","int","Grid 块数上限",65280],["avifCodec","avif-codec","string","编码器",0],["avifRange","avif-range","string","色彩范围",0],["avifMatrix","avif-matrix","string","色彩矩阵",0],["avifTileWidth","avif-tile-width","int","块宽",8192],["avifTileHeight","avif-tile-height","int","块高",8192],["avifWorkers","avif-workers","int","并发块数",256],["avifThreadsPerWorker","avif-threads-per-worker","int","每块线程数",256],["avifTileRowsLog2","avif-tile-rows-log2","int","AV1 内部行 log₂",6],["avifTileColsLog2","avif-tile-cols-log2","int","AV1 内部列 log₂",6],["avifMemoryMiB","avif-memory-mib","int","写出预算 MiB",2147483647]];
function addAvifFields(payload, prefix) {
  if (effectiveImageFormat(prefix) !== 'avif') return;
  setIfValue(payload, 'avifGridPolicy', prefix + '-avif-grid-policy');
  setIfValue(payload, 'avifDedup', prefix + '-avif-dedup');
  for (const [key, name, type, label, max] of avifFormFields) {
    const id = prefix + '-' + name;
    if (type === 'bool') {
      if (val(id)) payload[key] = true;
    } else if (type === 'int' || key === 'avifDepth') {
      setIfNumber(payload, key, id, label, {integer:true,min:0,max:max || 12});
    } else {
      setIfValue(payload, key, id);
    }
  }
}
function effectiveImageFormat(prefix) {
  const suffix = id => /\.(jxl|avif|png|jpe?g|webp|tiff?)$/i.exec(val(id))?.[1].toLowerCase();
  return val(prefix + '-format') || suffix(prefix + '-output') || (prefix === 'm' && suffix('m-input'));
}

function usesJxl(prefix) {
  return effectiveImageFormat(prefix) === 'jxl';
}

function buildProjectPayload() {
  const payload = {projectPath:requireValue('r-project', '工程路径')};
  const action = val('r-action');
  if (action === 'info') return payload;
  if (action === 'check') { payload.deep = !!val('r-deep'); return payload; }
  payload.outputPath = requireValue('r-output', '输出路径');
  setIfChecked(payload, 'overwrite', 'r-overwrite');
  if (action === 'pack') return payload;
  payload.outputMode = val('r-mode');
  setIfChecked(payload, 'benchmark', 'r-benchmark');
  if (hasFeature('task-resources')) setIfChecked(payload, 'resourceMonitor', 'r-monitor');
  const size = setIfSize(payload, 'outputTile', 'r-tile', '输出图块');
  if (size) { payload.nativeTileW = size.w; payload.nativeTileH = size.h; }
  setIfNumber(payload, 'overlayStrength', 'r-blend', '目标叠加', {min:0,max:1});
  setIfNumber(payload, 'threads', 'r-threads', '线程上限', {integer:true,min:0,max:256});
  if (payload.outputMode !== 'html') {
    setIfNumber(payload, 'quality', 'r-quality', '编码质量', {integer:true,min:1,max:100});
    if (payload.outputMode === 'image') {
      setIfValue(payload, 'format', 'r-format'); setIfValue(payload, 'writeMode', 'r-write');
      addAvifFields(payload, 'r');
      if (usesJxl('r')) setIfNumber(payload, 'jxlEffort', 'r-jxl-effort', 'JPEG XL 编码力度', {integer:true,min:1,max:10});
      setIfNumber(payload, 'pngLevel', 'r-png', 'PNG 压缩', {integer:true,min:1,max:9});
      setIfChecked(payload, 'generatePreview', 'r-thumbnail');
    }
  }
  return payload;
}
function showProjectInfo(project) {
  document.getElementById('r-info-result').innerHTML = '<pre>' + escapeHtml(JSON.stringify(project, null, 2)) + '</pre>';
}
async function readProjectInfo() {
  const status = document.getElementById('r-info-result');
  try {
    const data = await postJson('/api/project/info', {projectPath:requireValue('r-project', '工程路径')});
    if (!data.ok) { renderFailure(status, data); return; }
    showProjectInfo(data.project);
  } catch (error) { status.textContent = error.message; }
}
function selectProject(path, action = 'render') {
  document.getElementById('r-project').value = path;
  document.getElementById('r-action').value = action;
  if (action === 'pack') document.getElementById('r-output').value = path.replace(/[\\/]+$/, '') + '.zip';
  document.querySelector('.tab[data-cmd="project"]').click();
  rememberPath('r-project'); generateCommand(); readProjectInfo();
}
document.getElementById('r-info').addEventListener('click', readProjectInfo);
document.addEventListener('click', event => {
  const use = event.target.closest('[data-use-project]');
  const pack = event.target.closest('[data-pack-project]');
  if (use) selectProject(use.dataset.useProject);
  if (pack) selectProject(pack.dataset.packProject, 'pack');
});

function supportsSmartCrop(mode) {
  return !serverAvailable || hasFeature(mode === 'normalize' ? 'smart-crop' : 'smart-crop-build');
}

function cropDeviceIssue(device) {
  if (device === 'cuda' && serverAvailable && !hasFeature('smart-crop-cuda')) {
    return '当前服务不支持 CUDA 智能裁剪，请明确选择 CPU 或更换发布包。';
  }
  const feature = device === 'vulkan' ? 'smart-crop-vulkan'
    : device === 'cuda+vulkan' ? 'smart-crop-cuda-vulkan' : '';
  if (!feature) return '';
  if (serverAvailable && !hasFeature(feature)) return '当前服务构建未启用此推理设备。';
  return '';
}

// The copied CLI command may target a different build than the connected service.
function buildCapabilityIssue() {
  if (!serverAvailable || val('b-crop') === 'center') return '';
  if (!supportsSmartCrop(val('b-mode'))) return '当前服务仅支持中心裁剪';
  const device = val('b-crop-device');
  if (['auto', 'cuda'].includes(device) && (val('b-cuda-sessions') || val('b-cuda-retune')) &&
      !hasFeature('smart-crop-cuda-sessions')) return '当前服务不支持 CUDA 会话调优';
  return cropDeviceIssue(device);
}

function buildBuildPayload() {
  const payload = {};
  const mode = val('b-mode');
  payload.inputDir = requireValue('b-input', '图片目录');
  setIfValue(payload, 'outputDir', 'b-output');
  setIfNumber(payload, 'threads', 'b-threads', '线程数', { integer: true, min: 0, max:256 });
  payload.appendMode = mode === 'add';
  const normSize = payload.appendMode ? null : setIfSize(payload, 'normalizeSize', 'b-normsize', '归一化尺寸');
  if (payload.appendMode) setIfChecked(payload, 'benchmark', 'b-benchmark');
  setIfChecked(payload, 'recursive', 'b-recursive');
  payload.normalizeOnly = mode === 'normalize';
  const cropMode = val('b-crop');
  if (cropMode !== 'center') {
    payload.cropMode = cropMode;
    const cropDevice = val('b-crop-device');
    if (!['auto', 'cpu'].includes(cropDevice) || !serverAvailable || hasFeature('smart-crop-device-auto')) {
      payload.cropDevice = cropDevice;
    }
    // Keep omission distinct from explicit auto: the former also honors the service configuration.
    if (['auto', 'cuda'].includes(cropDevice)) {
      const sessions = val('b-cuda-sessions');
      if (sessions) payload.cudaSessions = sessions === 'auto' ? sessions : Number(sessions);
      if (!sessions || sessions === 'auto') setIfChecked(payload, 'cudaRetune', 'b-cuda-retune');
    }
  }
  if (!payload.normalizeOnly) {
    payload.backend = val('b-backend');
    payload.device = val('b-device');
    setIfNumber(payload, 'jpgQuality', 'b-jpg-quality', 'JPG 质量', {integer:true,min:1,max:100});
    setIfNumber(payload, 'webpQuality', 'b-webp-quality', 'WebP 质量', {integer:true,min:1,max:100});
    setIfNumber(payload, 'pngLevel', 'b-png-level', 'PNG 压缩', {integer:true,min:0,max:9});
  }

  if (!payload.normalizeOnly && (!serverAvailable || hasFeature('task-resources'))) setIfChecked(payload, 'resourceMonitor', 'b-monitor');

  if (normSize) {
    payload.normalizeWidth = normSize.w;
    payload.normalizeHeight = normSize.h;
  }
  return payload;
}

function libraryDirectory(path) {
  if (!/\.db$/i.test(path)) return path;
  const separator = Math.max(path.lastIndexOf('/'), path.lastIndexOf('\\'));
  return separator < 0 ? '.' : path.slice(0, separator + 1);
}

function escapeHtml(text) {
  return String(text).replace(/[&<>"']/g, ch => ({
    '&': '&amp;',
    '<': '&lt;',
    '>': '&gt;',
    '"': '&quot;',
    "'": '&#39;'
  }[ch]));
}

function escapeAttr(text)
{
  return escapeHtml(text);
}
