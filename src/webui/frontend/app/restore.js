const FORM_FIELDS = {"mosaic": {"inputPath": "m-input", "dbPath": "m-db", "outputPath": "m-output", "format": "m-format", "writeMode": "m-writemode", "tileW": "m-tilew", "tileH": "m-tileh", "candidates": "m-candidates", "topNRandom": "m-topn", "lRange": "m-lrange", "neighborWindow": "m-nwin", "neighborPenalty": "m-npen", "labWeight": "m-labw", "gridWeight": "m-gridw", "tinyWeight": "m-tinyw", "edgeWeight": "m-edgew", "lbpWeight": "m-lbpw", "usePenalty": "m-penalty", "quality": "m-quality", "pngLevel": "m-pnglevel", "overlayStrength": "m-overlaystr", "tiled": "m-tiled", "deepZoom": "m-deepzoom", "analyze": "m-analyze", "adaptiveWeights": "m-adaptive", "benchmark": "m-benchmark", "resourceMonitor": "m-monitor", "generatePreview": "m-preview"}, "build": {"inputDir": "b-input", "outputDir": "b-output", "threads": "b-threads", "appendMode": "b-append", "recursive": "b-recursive", "normalizeOnly": "b-normonly", "cropMode": "b-crop", "cropDevice": "b-crop-device"}};

Object.assign(FORM_FIELDS.mosaic, {outputMode:'m-mode',backend:'m-backend',device:'m-device',scoreMode:'m-score-mode',threads:'m-threads',seed:'m-seed',overwrite:'m-overwrite'});
Object.assign(FORM_FIELDS.build, {backend:'b-backend',device:'b-device',jpgQuality:'b-jpg-quality',
  cudaSessions:'b-cuda-sessions',cudaRetune:'b-cuda-retune',
  webpQuality:'b-webp-quality',pngLevel:'b-png-level'});
delete FORM_FIELDS.build.appendMode;
delete FORM_FIELDS.build.normalizeOnly;
FORM_FIELDS.mosaic.jxlEffort = 'm-jxl-effort';
FORM_FIELDS.project = {projectPath:'r-project',outputPath:'r-output',outputMode:'r-mode',format:'r-format',overlayStrength:'r-blend',threads:'r-threads',quality:'r-quality',jxlEffort:'r-jxl-effort',pngLevel:'r-png',writeMode:'r-write',generatePreview:'r-thumbnail',overwrite:'r-overwrite',deep:'r-deep'};
Object.assign(FORM_FIELDS.project, {benchmark:'r-benchmark', resourceMonitor:'r-monitor'});
for (const [tab, prefix] of [['mosaic', 'm'], ['project', 'r']]) {
  FORM_FIELDS[tab].avifGridPolicy = prefix + '-avif-grid-policy';
  FORM_FIELDS[tab].avifDedup = prefix + '-avif-dedup';
}
function restoreDevice(id, value) {
  const selector = document.getElementById(id);
  if (typeof value !== 'string' || !/^(auto|cpu|(cuda|vulkan|metal):[0-9]+)$/.test(value)) value = 'auto';
  if (![...selector.options].some(option => option.value === value)) {
    const option = new Option(value === 'cpu' ? 'CPU' : value + (serviceInfo ? '（当前不可用）' : '（等待设备探测）'), value);
    option.disabled = value !== 'cpu' && !!serviceInfo;
    selector.add(option);
  }
  selector.value = value;
}

for (const prefix of ['m', 'b']) {
  const backend = document.getElementById(prefix + '-backend');
  const device = document.getElementById(prefix + '-device');
  backend.addEventListener('change', () => {
    if (backend.value !== 'auto' && device.value !== 'auto' && device.value.split(':')[0] !== backend.value) device.value = 'auto';
  });
  device.addEventListener('change', () => {
    if (device.value !== 'auto') backend.value = device.value.split(':')[0];
  });
}

function restoreTargetSize(size, width, height, upscale) {
  const input = document.getElementById('m-target-size');
  const obsolete = Number(upscale) > 1;
  width = Number(width) || 0;
  height = Number(height) || 0;
  input.value = obsolete ? '' : size ?? (width || height ? (width || 'auto') + 'x' + (height || 'auto') : '');
  document.getElementById('m-target-size-migration').hidden = !obsolete;
  if (obsolete) input.closest('details').open = true;
}

// Only migrate saved UI state. Commands and new requests use the precision names directly.
function savedScoreMode(value) {
  return value === 'fast' ? 'FP32' : value === 'compatible' ? 'FP64' : value;
}
function restoreRequestParameters(job) {
  const project = ['render','project-check','project-pack'].includes(job && job.type);
  const tab = project ? 'project' : job && job.type;
  if (!job || !job.request || !FORM_FIELDS[tab]) {
    taskStore.note = '此任务没有可恢复的参数。'; renderTaskArea(); return;
  }
  const request = job.request;
  for (const [key, id] of Object.entries(FORM_FIELDS[tab])) {
    const element = document.getElementById(id);
    if (!element) continue;
    if (element.type === 'checkbox') element.checked = !!request[key];
    else element.value = request[key] === undefined ? '' : request[key];
  }
  if (tab === 'mosaic') {
    libraryTileDefaults.sync(request.tileW != null || request.tileH != null);
    restoreTargetSize(request.targetSize, request.outW, request.outH, request.upscale);
    document.getElementById('m-otile').value = request.nativeTileW || request.nativeTileH
      ? (request.nativeTileW || 180) + 'x' + (request.nativeTileH || 320) : '';
    document.getElementById('m-mode').value = request.outputMode || (request.deepZoom ? 'deepzoom' : request.tiled ? 'tiles' : 'image');
    document.getElementById('m-backend').value = request.backend || (request.useGpu === false ? 'cpu' : 'auto');
    restoreDevice('m-device', request.device);
    // Missing scoreMode identifies a legacy saved request; preserve its original ranking path.
    document.getElementById('m-score-mode').value = savedScoreMode(request.scoreMode) || 'FP64';
  } else if (project) {
    document.getElementById('r-action').value = job.type === 'render' ? 'render' : job.type.replace('project-','');
    document.getElementById('r-tile').value = request.nativeTileW ? request.nativeTileW + 'x' + request.nativeTileH : '';
  } else {
    document.getElementById('b-normsize').value = (request.normalizeWidth || 180) + 'x' + (request.normalizeHeight || 320);
    document.getElementById('b-monitor').checked = !!request.resourceMonitor;
    document.getElementById('b-benchmark').checked = !!request.benchmark;
    if (request.appendMode && request.dbPath)
      document.getElementById('b-output').value = libraryDirectory(request.dbPath);
    document.getElementById('b-mode').value = request.normalizeOnly ? 'normalize' : request.appendMode ? 'add' : 'build';
    document.getElementById('b-crop').value =
      ['smart-real', 'smart-anime'].includes(request.cropMode) ? request.cropMode : 'center';
    const cropDevice = document.getElementById('b-crop-device');
    cropDevice.value = [...cropDevice.options].some(option => option.value === request.cropDevice)
      ? request.cropDevice : (request.cropMode && request.cropMode !== 'center' ? 'cpu' : 'auto');
    document.getElementById('b-backend').value = request.backend || 'auto';
    restoreDevice('b-device', request.device);
  }
  document.querySelector('.tab[data-cmd="' + tab + '"]').click();
  syncPreviewOption(); generateCommand();
  taskStore.note = '参数已恢复，请检查后点击运行。'; renderTaskArea();
}

for (const [key, name] of avifFormFields) {
  FORM_FIELDS.mosaic[key] = 'm-' + name;
  FORM_FIELDS.project[key] = 'r-' + name;
}
