// 共用窗口几何和中心优先队列；离线工程默认只按窗口保留位图。
const MosaicraftViewport = (() => {
  const cacheBudget = 512 * 1024 * 1024;
  // 浏览器可能隐去硬件信息。此时仍保留一个加载位，不能让队列停住。
  const parallelLoads = Math.max(1, Math.floor(globalThis.navigator?.hardwareConcurrency || 1));
  // 初始浏览尺度独立于放大上限，避免提高上限后首次打开只显示素材局部。
  const initialTileHeight = 256;
  const maxTileHeight = 65536;
  const clamp = (value, low, high) => Math.min(high, Math.max(low, value));
  function clip(canvas) {
    if (document.hidden || !canvas.clientWidth || !canvas.clientHeight) return null;
    const rect = canvas.getBoundingClientRect(), visual = window.visualViewport;
    const left = visual?.offsetLeft ?? 0, top = visual?.offsetTop ?? 0;
    const right = left + (visual?.width ?? document.documentElement.clientWidth);
    const bottom = top + (visual?.height ?? document.documentElement.clientHeight);
    const x0 = Math.max(0, left - rect.left), y0 = Math.max(0, top - rect.top);
    const x1 = Math.min(rect.width, right - rect.left), y1 = Math.min(rect.height, bottom - rect.top);
    return x1 > x0 && y1 > y0 ? {x0, y0, x1, y1} : null;
  }
  function geometry(width, height, columns, rows, aspect, scale, centerX, centerY) {
    const tw = scale * aspect, th = scale;
    const worldW = tw * columns, worldH = th * rows;
    const x = worldW <= width ? (width - worldW) / 2 : clamp(width / 2 - centerX * tw, width - worldW, 0);
    const y = worldH <= height ? (height - worldH) / 2 : clamp(height / 2 - centerY * th, height - worldH, 0);
    return {width, height, tw, th, x, y};
  }
  function visible(g, clip, columns, rows) {
    return {
      firstCol: clamp(Math.floor((clip.x0 - g.x) / g.tw), 0, columns),
      lastCol: clamp(Math.ceil((clip.x1 - g.x) / g.tw), 0, columns),
      firstRow: clamp(Math.floor((clip.y0 - g.y) / g.th), 0, rows),
      lastRow: clamp(Math.ceil((clip.y1 - g.y) / g.th), 0, rows)
    };
  }
  function pixelBands(first, last, origin, step, ratio) {
    const bands = [];
    let start = Math.round((origin + first * step) * ratio);
    for (let index = first; index < last; ++index) {
      const end = Math.round((origin + (index + 1) * step) * ratio);
      // 相邻格共用物理像素边界，零像素格不请求图片。
      if (end > start) bands.push({index, start, end});
      start = end;
    }
    return bands;
  }
  function cellAt(point, origin, step, ratio, count) {
    // 反查 pixelBands 取整后的区间。多个边界可能落在同一像素，跳过零宽格。
    const pixel = Math.floor(point * ratio);
    let first = 0, last = count + 1;
    while (first < last) {
      const mid = Math.floor((first + last) / 2);
      if (Math.round((origin + mid * step) * ratio) <= pixel) first = mid + 1;
      else last = mid;
    }
    return first - 1;
  }
  function centerFirst(keys, slotsByAsset, visible, priorityKey = '') {
    const cx = (visible.x0 + visible.x1) / 2, cy = (visible.y0 + visible.y1) / 2;
    return Array.from(keys, key => {
      let distance = key === priorityKey ? -1 : Infinity;
      for (const slot of slotsByAsset.get(key) ?? []) {
        distance = Math.min(distance, (slot.x + slot.w / 2 - cx) ** 2 + (slot.y + slot.h / 2 - cy) ** 2);
      }
      return {key, distance};
    }).sort((a, b) => a.distance - b.distance).map(item => item.key);
  }
  function releaseBitmap(bitmap) {
    if (typeof bitmap.close === 'function') bitmap.close();
    else if (typeof bitmap.removeAttribute === 'function') bitmap.removeAttribute('src');
    else bitmap.src = '';
  }
  function targetBands(start, length, span, pixels) {
    if (span === 1) return [{offset:0, length, source:0, pixels, flip:false}];
    const bands = [], end = start + length;
    for (let at = start; at < end;) {
      const block = Math.floor(at / span), stop = Math.min(end, (block + 1) * span);
      const size = stop - at, flip = block % 2 === 1, local = at - block * span;
      bands.push({offset:at - start, length:size, source:(flip ? span - local - size : local) / span * pixels,
        pixels:size / span * pixels, flip});
      at = stop;
    }
    return bands;
  }
  function drawTarget(context, target, width, height, sx, sy, sw, sh, dx, dy, dw, dh) {
    if (sx + sw <= width && sy + sh <= height) {
      context.drawImage(target, sx / width * target.width, sy / height * target.height,
        sw / width * target.width, sh / height * target.height, dx, dy, dw, dh);
      return;
    }
    // 原目标按记录的工作尺寸映射；反射补边分段绘制，不分配整幅放大画布。
    const xs = targetBands(sx, sw, width, target.width), ys = targetBands(sy, sh, height, target.height);
    for (const y of ys) for (const x of xs) {
      const w = x.length / sw * dw, h = y.length / sh * dh;
      const left = dx + x.offset / sw * dw, top = dy + y.offset / sh * dh;
      context.save();
      if (x.flip || y.flip) {
        context.translate(x.flip ? left * 2 + w : 0, y.flip ? top * 2 + h : 0);
        context.scale(x.flip ? -1 : 1, y.flip ? -1 : 1);
      }
      context.drawImage(target, x.source, y.source, x.pixels, y.pixels, left, top, w, h);
      context.restore();
    }
  }
  class BitmapCache {
    constructor(budget = Infinity) { this.budget = budget; this.bytes = 0; this.entries = new Map(); }
    get(key) { return this.entries.get(key)?.image; }
    has(key) { return this.entries.has(key); }
    touch(key) {
      const item = this.entries.get(key);
      if (!item) return;
      this.entries.delete(key);
      this.entries.set(key, item);
    }
    delete(key) {
      const item = this.entries.get(key);
      if (!item) return;
      this.entries.delete(key); this.bytes -= item.bytes;
      releaseBitmap(item.image);
    }
    retain(keys) {
      for (const key of this.entries.keys()) if (!keys.has(key)) this.delete(key);
    }
    add(key, image) {
      const bytes = (image.naturalWidth ?? image.width) * (image.naturalHeight ?? image.height) * 4;
      const previous = this.entries.get(key);
      if (previous) {
        this.entries.delete(key); this.bytes -= previous.bytes;
        if (previous.image !== image) releaseBitmap(previous.image);
      }
      this.entries.set(key, {image, bytes}); this.bytes += bytes;
    }
    trim(wanted, referenceKey) {
      // 先画后回收：即使单幅位图大于预算，也不会在绘制前被释放。
      for (const offscreenOnly of [true, false]) {
        if (this.bytes <= this.budget) return;
        for (const key of this.entries.keys()) {
          if (this.bytes <= this.budget) return;
          if (key !== referenceKey && (!offscreenOnly || !wanted.has(key))) this.delete(key);
        }
      }
    }
  }
  function showAssetProgress(container, loaded, unavailable, total, retry) {
    container.hidden = !total;
    if (!total) return;
    const percent = loaded === total ? 100 : Math.floor(loaded / total * 1000) / 10;
    const caption = '当前画布素材 · ' + percent + '% · ' + loaded + ' / ' + total +
      (unavailable ? ' · ' + unavailable + ' 个加载失败' : '');
    const meter = container.lastElementChild;
    let button = container.querySelector('button');
    if (unavailable && retry && !button) {
      button = document.createElement('button');
      button.type = 'button';
      button.className = 'btn btn-secondary';
      button.textContent = '重试失败图片';
      button.onclick = retry;
      meter.before(button);
    }
    if (button) button.hidden = !unavailable || !retry;
    if (container.firstElementChild.textContent === caption) return;
    container.firstElementChild.textContent = caption;
    meter.max = total;
    meter.value = loaded;
  }

  return {cacheBudget, parallelLoads, initialTileHeight, maxTileHeight, clamp, clip, geometry, visible, pixelBands, cellAt, drawTarget, showAssetProgress,
    centerFirst, releaseBitmap, BitmapCache};
})();
