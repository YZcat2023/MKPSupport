/* MKPSupport Orca - calibration dialog (XY / Z).
 *
 * Two pages share the head and the plate on the left; only the right panel and the
 * plate interactivity swap:
 *   page 1: left = static plate preview (labels follow the step being typed),
 *           right = step inputs, footer = start slice.
 *   page 2: left = interactive plate (pick a line / plane),
 *           right = readings + 1/2/3 tips, footer = print / back / save.
 *
 * Plate geometry comes from plate-data.js (window.MKP_PLATES.z / .xy); the ladder and
 * plane spacing are not baked in: they are recomputed from the step values the host
 * passes in the query string.
 *
 * Query: ?kind=z|xy&stepx=0.2&stepy=0.2&stepz=0.1&count=11&x=0&y=0&z=0
 * page -> host: window.wx.postMessage(JSON.stringify({mkp:'calib', kind, action, ...}))
 * host -> page: window.mkpCalib.setSaved / onSaved / onSaveFailed / onSliced / onSliceFailed
 */
(function () {
  'use strict';

  var NS = 'http://www.w3.org/2000/svg';
  var qs = new URLSearchParams(location.search);
  var KIND = (qs.get('kind') || 'xy').toLowerCase() === 'z' ? 'z' : 'xy';
  var THEME = qs.get('theme') || '\u6d45\u8272';
  var AXES = KIND === 'z' ? ['z'] : ['x', 'y'];
  function numParam(key, fallback) {
    var v = parseFloat(qs.get(key));
    return isFinite(v) && v > 0 ? v : fallback;
  }
  var STEP_X = numParam('stepx', 0.2);
  var STEP_Y = numParam('stepy', STEP_X);
  var STEP_Z = numParam('stepz', 0.1);
  var STEP_MM = KIND === 'z' ? STEP_Z : STEP_X;
  var COUNT = Math.max(2, Math.min(41, parseInt(qs.get('count') || '11', 10) || 11));
  var STEP_VALUE = Math.min(0.05, STEP_MM / 10);
  var STEP = { x: STEP_X, y: STEP_Y, z: STEP_Z };
  var LIMIT = 50;
  var TOL = 0.001;

  var plate = (window.MKP_PLATES || {})[KIND];
  var LADDER = {};
  var ZSPOT = {};

  var state = {
    saved: { x: 0, y: 0, z: 0 },
    draft: { x: 0, y: 0, z: 0 },
    sel: null,
    pick: null,
    saving: false,
    page: 'setup'
  };

  /* ---------- helpers ---------- */

  function el(tag, attrs, text) {
    var node = document.createElement(tag);
    if (attrs) {
      for (var k in attrs) {
        if (Object.prototype.hasOwnProperty.call(attrs, k)) node.setAttribute(k, attrs[k]);
      }
    }
    if (text !== undefined && text !== null) node.textContent = text;
    return node;
  }

  function svgEl(tag, attrs) {
    var node = document.createElementNS(NS, tag);
    if (attrs) {
      for (var k in attrs) {
        if (Object.prototype.hasOwnProperty.call(attrs, k)) node.setAttribute(k, attrs[k]);
      }
    }
    return node;
  }

  function fmt(v) { return (Math.round(v * 100) / 100).toFixed(2); }
  function clamp(v) {
    if (!isFinite(v)) return 0;
    return Math.min(LIMIT, Math.max(-LIMIT, v));
  }
  function round2(v) { return Math.round(v * 100) / 100; }
  function signed(v) { return (v > 0 ? '+' : '') + fmt(v); }

  function pathBBox(d) {
    var nums = d.match(/-?\d*\.?\d+(?:[eE][-+]?\d+)?/g);
    if (!nums || nums.length < 2) return null;
    var x0 = Infinity, x1 = -Infinity, y0 = Infinity, y1 = -Infinity;
    for (var i = 0; i + 1 < nums.length; i += 2) {
      var x = parseFloat(nums[i]), y = parseFloat(nums[i + 1]);
      if (x < x0) x0 = x;
      if (x > x1) x1 = x;
      if (y < y0) y0 = y;
      if (y > y1) y1 = y;
    }
    return { x0: x0, x1: x1, y0: y0, y1: y1 };
  }

  /* the old printed instruction block in the XY plate's upper right field */
  function isInstructionGlyph(p) {
    var b = pathBBox(p.d);
    return b !== null && b.x0 >= 20.5 && b.y0 >= 5 && b.y1 <= 30;
  }

  /* ---------- geometry ---------- */

  function refreshGeometry() {
    STEP_X = STEP.x;
    STEP_Y = STEP.y;
    STEP_Z = STEP.z;
    LADDER = {};
    ZSPOT = {};
    if (KIND === 'z') buildZSpots(); else buildLadder();
  }

  function buildLadder() {
    var vertical = [], horizontal = [];
    (plate.HOTSPOTS || []).forEach(function (h) {
      var w = h.bbox[2] - h.bbox[0];
      var t = h.bbox[3] - h.bbox[1];
      (t > w ? vertical : horizontal).push(h);
    });
    vertical.sort(function (a, b) { return a.center[0] - b.center[0]; });
    horizontal.sort(function (a, b) { return a.center[1] - b.center[1]; });
    var midV = (vertical.length - 1) / 2;
    vertical.forEach(function (h, i) {
      LADDER[h.id] = { axis: 'x', delta: round2((i - midV) * STEP_X) };
    });
    var midH = (horizontal.length - 1) / 2;
    horizontal.forEach(function (h, i) {
      LADDER[h.id] = { axis: 'y', delta: round2((midH - i) * STEP_Y) };
    });
  }

  function buildZSpots() {
    var pads = (plate.HOTSPOTS || []).slice().sort(function (a, b) {
      if (typeof a.index === 'number' && typeof b.index === 'number') return a.index - b.index;
      return a.center[0] - b.center[0];
    });
    var mid = (pads.length - 1) / 2;
    pads.forEach(function (h, i) {
      var row = typeof h.index === 'number' ? h.index : i;
      ZSPOT[h.id] = round2((mid - row) * STEP_Z);
    });
  }

  function deltaOf(id) {
    if (KIND === 'z') {
      return typeof ZSPOT[id] === 'number' ? { axis: 'z', delta: ZSPOT[id] } : null;
    }
    return LADDER[id] || null;
  }

  function applyTheme() {
    var themes = (plate && plate.THEMES) || {};
    var th = themes[THEME] || themes['\u6d45\u8272'] || null;
    if (!th) return;
    var root = document.documentElement;
    for (var k in th) {
      if (Object.prototype.hasOwnProperty.call(th, k)) root.style.setProperty(k, th[k]);
    }
  }

  /* ---------- plate ---------- */

  function appendPaths(parent, list, role) {
    if (!list) return;
    for (var i = 0; i < list.length; i++) {
      var p = list[i];
      var attrs = { d: p.d, 'class': 'p role-' + (p.role || role) };
      if (p.id) attrs['data-id'] = p.id;
      parent.appendChild(svgEl('path', attrs));
    }
  }

  function appendHits(parent) {
    var grow = typeof plate.HIT_GROW === 'number' ? plate.HIT_GROW : 0;
    (plate.HOTSPOTS || []).forEach(function (h) {
      var b = h.bbox;
      var rect = svgEl('rect', {
        x: b[0] - grow, y: b[1] - grow,
        width: (b[2] - b[0]) + grow * 2, height: (b[3] - b[1]) + grow * 2,
        'class': 'hit', 'data-id': h.id, 'data-on': '0'
      });
      var d = deltaOf(h.id);
      if (d) {
        var title = svgEl('title');
        title.textContent = (KIND === 'z' ? 'Z ' : (d.axis === 'x' ? 'X ' : 'Y ')) + signed(d.delta) + ' mm';
        rect.appendChild(title);
      }
      rect.addEventListener('pointerenter', function () { setHover(h.id, true); });
      rect.addEventListener('pointerleave', function () { setHover(h.id, false); });
      parent.appendChild(rect);
    });
  }

  function setHover(id, on) {
    var nodes = document.querySelectorAll('#plate .role-mark[data-id], #plate .role-pad[data-id]');
    for (var i = 0; i < nodes.length; i++) {
      if (nodes[i].getAttribute('data-id') !== id) continue;
      if (on) nodes[i].classList.add('hov');
      else nodes[i].classList.remove('hov');
    }
  }

  function renderPlate(interactive) {
    var svg = document.getElementById('plate');
    while (svg.firstChild) svg.removeChild(svg.firstChild);
    svg.classList.toggle('static', !interactive);
    if (!interactive) {
      var stale = svg.querySelectorAll('.sel, .hov');
      for (var si = 0; si < stale.length; si++) stale[si].classList.remove('sel', 'hov');
    }

    if (!plate) {
      svg.setAttribute('viewBox', '0 0 100 40');
      var msg = svgEl('text', { x: 50, y: 21, 'text-anchor': 'middle', 'font-size': 4, fill: '#c00' });
      msg.textContent = 'plate-data.js \u672a\u52a0\u8f7d';
      svg.appendChild(msg);
      return;
    }

    svg.setAttribute('viewBox', (plate.VIEW_BOX || [0, 0, 100, 40]).join(' '));

    var byRole = { plate: [], pad: [], mark: [], glyph: [] };
    (plate.PATHS || []).forEach(function (p) {
      (byRole[p.role] || (byRole[p.role] = [])).push(p);
    });

    appendPaths(svg, byRole.plate, 'plate');
    appendPaths(svg, byRole.pad, 'pad');
    appendPaths(svg, byRole.mark, 'mark');
    if (interactive) appendHits(svg);
    var glyphs = byRole.glyph || [];
    if (KIND === 'xy') {
      glyphs = glyphs.filter(function (p) { return !isInstructionGlyph(p); });
    } else {
      glyphs = glyphs.filter(function (p) {
        var b = pathBBox(p.d);
        return !(b !== null && b.y0 >= 22.4 && b.y1 <= 25.6);
      });
    }
    appendPaths(svg, glyphs, 'glyph');
    if (KIND === 'z') drawZLabels(svg);
  }

  function drawZLabels(svg) {
    (plate.HOTSPOTS || []).forEach(function (h) {
      var d = ZSPOT[h.id];
      if (typeof d !== 'number') return;
      var t = svgEl('text', {
        x: h.center[0], y: 25.4, 'text-anchor': 'middle',
        'font-size': 2.1, 'font-weight': 600, 'class': 'zlabel', 'data-id': h.id,
        fill: 'var(--calib-sel-fill, #0a84ff)'
      });
      t.textContent = signed(d);
      svg.appendChild(t);
    });
  }

  function updateLegend() {
    var isZ = KIND === 'z';
    document.getElementById('legend').textContent = isZ
      ? '\u6bcf\u4e00\u683c = ' + fmt(STEP_Z) + ' mm\uff0c\u4e2d\u95f4\u4e3a 0\uff1b\u70b9\u4e00\u6b21\u9009\u4e2d\uff0c\u518d\u70b9\u4e00\u6b21\u53d6\u6d88\u3002'
      : '\u7eb5\u7ebf = X \u504f\u79fb\uff0c\u6bcf\u9694 ' + fmt(STEP_X) + ' mm\uff1b\u6a2a\u7ebf = Y \u504f\u79fb\uff0c\u6bcf\u9694 ' + fmt(STEP_Y) + ' mm\u3002\u70b9\u4e00\u6b21\u9009\u4e2d\uff0c\u518d\u70b9\u4e00\u6b21\u53d6\u6d88\u3002';
  }

  /* Preview page: only the labels/legend depend on the typed step, so redraw just those
   * instead of rebuilding the whole artwork on every keystroke. */
  function refreshPreviewLabels() {
    if (KIND === 'z') {
      var svg = document.getElementById('plate');
      var olds = svg.querySelectorAll('.zlabel');
      for (var i = 0; i < olds.length; i++) olds[i].parentNode.removeChild(olds[i]);
      drawZLabels(svg);
    }
    updateLegend();
  }

  /* ---------- readings (page 2) ---------- */

  function rowOf(axis) {
    return document.querySelector('.axis[data-axis="' + axis + '"]');
  }

  function buildReadings() {
    var dl = document.getElementById('readings');
    dl.innerHTML = '';
    AXES.forEach(function (axis) {
      var row = el('div', { 'class': 'axis', 'data-axis': axis, 'data-changed': '0' });

      var label = el('dt', { 'class': 'axis-label' });
      label.appendChild(el('b', null, axis.toUpperCase()));
      label.appendChild(el('i', { 'class': 'dot' }));
      var from = el('button', { type: 'button', 'class': 'from' }, '\u539f 0.00');
      from.addEventListener('click', function () {
        state.draft[axis] = state.saved[axis];
        syncSelection();
        refresh(true);
      });
      label.appendChild(from);

      var dd = el('dd', { 'class': 'field' });
      var input = el('input', {
        type: 'number', step: String(STEP_VALUE), min: String(-LIMIT), max: String(LIMIT),
        inputmode: 'decimal', 'data-axis': axis,
        'aria-label': axis.toUpperCase() + ' \u504f\u79fb'
      });
      dd.appendChild(input);
      dd.appendChild(el('span', { 'class': 'unit' }, 'mm'));

      row.appendChild(label);
      row.appendChild(dd);
      dl.appendChild(row);

      input.addEventListener('input', function () {
        var v = parseFloat(input.value);
        if (!isFinite(v)) return;
        state.draft[axis] = clamp(v);
        syncSelection();
        refresh(false);
      });
      input.addEventListener('blur', function () {
        input.value = fmt(state.draft[axis]);
        refresh(true);
      });
      input.addEventListener('keydown', function (e) {
        if (e.key === 'Escape') {
          state.draft[axis] = state.saved[axis];
          input.value = fmt(state.draft[axis]);
          syncSelection();
          refresh(true);
          input.blur();
        } else if (e.key === 'Enter') {
          input.blur();
        }
      });
      input.addEventListener('wheel', function (e) {
        if (document.activeElement !== input) return;
        e.preventDefault();
        var cur = parseFloat(input.value);
        if (!isFinite(cur)) cur = state.draft[axis];
        var next = clamp(cur + (e.deltaY < 0 ? STEP_VALUE : -STEP_VALUE));
        state.draft[axis] = round2(next);
        input.value = fmt(state.draft[axis]);
        syncSelection();
        refresh(false);
      }, { passive: false });
    });
  }

  /* Only an actual change maps to a line/plane. A zero delta means the current value
   * matches the preset, which is the "nothing picked yet" state - matching it would
   * paint the centre line/pad black from the very first frame. */
  function syncSelection() {
    // 用户点过的那一条优先：中间那条线 / 那个平面的偏移差就是 0，也照样算选中；
    // 只有当他改输入改成别的值、对不上这一条时才让位给下面的按差值匹配。
    if (state.pick !== null) {
      var pd = deltaOf(state.pick);
      if (pd && Math.abs(state.draft[pd.axis] - state.saved[pd.axis] - pd.delta) < TOL) {
        state.sel = state.pick;
        return;
      }
      state.pick = null;
    }
    var hit = null;
    var ids = Object.keys(KIND === 'z' ? ZSPOT : LADDER);
    for (var i = 0; i < ids.length && !hit; i++) {
      var d = deltaOf(ids[i]);
      if (!d) continue;
      var diff = state.draft[d.axis] - state.saved[d.axis];
      // 偏移差为 0 的那条线（值不变）只认显式点击，不参与按数值自动匹配：
      // 这样进入第二页时不会先替用户选中中心线，但点它照样能选，只是存不了。
      if (Math.abs(d.delta) < TOL) continue;
      if (Math.abs(diff - d.delta) < TOL) hit = ids[i];
    }
    state.sel = hit;
  }

  function refresh(syncInputs) {
    AXES.forEach(function (axis) {
      var row = rowOf(axis);
      if (!row) return;
      var changed = Math.abs(state.draft[axis] - state.saved[axis]) > 0.0001;
      row.setAttribute('data-changed', changed ? '1' : '0');
      var from = row.querySelector('.from');
      from.textContent = '\u539f ' + fmt(state.saved[axis]);
      if (changed) from.setAttribute('data-act', 'revert');
      else from.removeAttribute('data-act');
      if (syncInputs) {
        var input = row.querySelector('input');
        if (input && document.activeElement !== input) input.value = fmt(state.draft[axis]);
      }
    });

    var marks = document.querySelectorAll('#plate .role-mark[data-id], #plate .role-pad[data-id]');
    for (var i = 0; i < marks.length; i++) {
      var on = state.sel !== null && marks[i].getAttribute('data-id') === state.sel;
      if (on) marks[i].classList.add('sel');
      else marks[i].classList.remove('sel');
    }
    var hits = document.querySelectorAll('#plate .hit');
    for (var j = 0; j < hits.length; j++) hits[j].setAttribute('data-on', '0');

    var any = AXES.some(function (a) { return Math.abs(state.draft[a] - state.saved[a]) > 0.0001; });
    var saveBtn = document.getElementById('save');
    if (saveBtn) saveBtn.disabled = !any || state.saving;
  }

  /* ---------- host bridge ---------- */

  function post(msg) {
    try {
      if (!window.wx || typeof window.wx.postMessage !== 'function') return false;
      window.wx.postMessage(JSON.stringify(msg));
      return true;
    } catch (e) {
      return false;
    }
  }

  function setStatus(text, tone) {
    var node = document.getElementById('status');
    if (!node) return;
    node.textContent = text || '';
    if (tone) node.setAttribute('data-tone', tone);
    else node.removeAttribute('data-tone');
  }

  function applySaved(values) {
    if (!values) return;
    AXES.forEach(function (axis) {
      var v = parseFloat(values[axis]);
      if (isFinite(v)) {
        state.saved[axis] = round2(v);
        state.draft[axis] = round2(v);
      }
    });
    syncSelection();
    refresh(true);
  }

  window.mkpCalib = {
    onSaved: function (values) {
      state.saving = false;
      applySaved(values);
      setStatus('\u5df2\u4fdd\u5b58', 'ok');
    },
    onSaveFailed: function (message) {
      state.saving = false;
      refresh(false);
      setStatus(message || '\u4fdd\u5b58\u5931\u8d25', 'err');
    },
    onSliceFailed: function (message) {
      setPage('setup');
      setStatus(message || '\u8fd9\u6b21\u6ca1\u5207\u51fa\u6821\u51c6\u7ebf\uff0c\u518d\u8bd5\u4e00\u6b21', 'err');
    },
    onSliced: function (steps) {
      if (steps && typeof steps === 'object') {
        ['x', 'y', 'z'].forEach(function (a) {
          var v = parseFloat(steps[a]);
          if (isFinite(v) && v > 0) STEP[a] = v;
        });
      }
      refreshGeometry();
      setPage('ready');
    },
    setSaved: function (values) {
      applySaved(values);
      setStatus('');
    },
    kind: KIND
  };

  /* ---------- picking (page 2) ---------- */

  function onPlateClick(evt) {
    if (state.page !== 'select') return;
    var node = evt.target;
    while (node && node !== this && !(node.classList && node.classList.contains('hit'))) node = node.parentNode;
    if (!node || node === this) return;
    var id = node.getAttribute('data-id');
    var d = deltaOf(id);
    if (!d) return;

    if (state.sel === id) {
      state.sel = null;
      state.pick = null;
      state.draft[d.axis] = state.saved[d.axis];
    } else {
      state.sel = id;
      state.pick = id;
      state.draft[d.axis] = clamp(round2(state.saved[d.axis] + d.delta));
    }
    refresh(true);
    setStatus('');
    post({
      mkp: 'calib', kind: KIND, action: 'pick',
      values: { x: round2(state.draft.x), y: round2(state.draft.y), z: round2(state.draft.z) }
    });
  }

  function save() {
    if (state.saving) return;
    if (!post({
      mkp: 'calib', kind: KIND, action: 'apply',
      values: { x: round2(state.draft.x), y: round2(state.draft.y), z: round2(state.draft.z) }
    })) {
      setStatus('\u4e3b\u7a0b\u5e8f\u6865\u4e0d\u53ef\u7528\uff0c\u672a\u4fdd\u5b58');
      return;
    }
    state.saving = true;
    setStatus('\u6b63\u5728\u4fdd\u5b58\u2026');
    refresh(false);
    setTimeout(function () {
      if (!state.saving) return;
      state.saving = false;
      refresh(false);
      setStatus('\u4fdd\u5b58\u6ca1\u6709\u56de\u5e94\uff0c\u8bf7\u91cd\u8bd5');
    }, 4000);
  }

  /* ---------- pages ---------- */

  function buildTips() {
    var tips = document.getElementById('tips');
    if (!tips) return;
    if (KIND === 'z') {
      tips.innerHTML =
        '<p><b>1. \u89c2\u5bdf\u6d82\u80f6</b>\uff1a\u6253\u5370\u65f6\u8bf7\u7559\u610f\u89c2\u5bdf\uff0c\u7b14\u5c16\u5c06\u4ece\u5de6\u81f3\u53f3\u9010\u6e10\u964d\u4f4e\u9ad8\u5ea6\u5e76\u4f9d\u6b21\u6d82\u80f6\u3002</p>' +
        '<p><b>2. \u6b63\u5e38\u9009\u62e9</b>\uff1a\u8bf7\u9009\u62e9\u6d82\u80f6\u91cf\u6700\u9002\u4e2d\u7684\u5e73\u9762\u3002\u6bcf\u5b8c\u6210\u4e00\u4e2a\u5e73\u9762\u90fd\u4f1a\u6682\u505c 10 \u79d2\u4f9b\u60a8\u89c2\u5bdf\u3002</p>' +
        '<p><b>3. \u5f02\u5e38\u5904\u7406</b>\uff1a\u82e5\u7b14\u5c16\u672a\u63a5\u89e6\u5230\u4efb\u4f55\u5e73\u9762\uff0c\u8bf7\u9009\u62e9\u6700\u53f3\u4fa7\u7684\u5e73\u9762\uff0c\u5e76\u91cd\u65b0\u6821\u51c6\u76f4\u81f3\u7b14\u5c16\u89e6\u78b0\u5230\u5e73\u9762\u3002</p>';
    } else {
      tips.innerHTML =
        '<p><b>1. \u51c6\u5907\u58a8\u6c34</b>\uff1a\u8bf7\u51c6\u5907\u4e00\u652f\u9ed1\u8272\u6216\u7ea2\u8272\u7684\u5706\u73e0\u7b14\uff0c\u5c06\u7b14\u82af\u5185\u7684\u58a8\u6c34\u5012\u5728\u7eb8\u4e0a\u3002</p>' +
        '<p><b>2. \u7b14\u5c16\u67d3\u8272</b>\uff1a\u5c06\u70b9\u70b9\u80f6\u66ff\u82af\u7684\u7b14\u5c16\u6d78\u5165\u58a8\u6c34\u4e2d\u5e76\u4f7f\u5176\u5145\u5206\u6d78\u67d3\u3002</p>' +
        '<p><b>3. \u89c2\u5bdf\u91cd\u5408</b>\uff1a\u7b14\u5c16\u67d3\u8272\u540e\uff0c\u6253\u5370\u6821\u51c6\u6a21\u578b\uff0c\u4ed4\u7ec6\u89c2\u5bdf\u7b14\u5c16\u58a8\u8ff9\u4e0e\u6253\u5370\u7ebf\u6761\u7684\u91cd\u5408\u7a0b\u5ea6\u3002</p>' +
        '<p><b>4. \u786e\u8ba4\u4fdd\u5b58</b>\uff1a\u70b9\u51fb\u91cd\u5408\u5ea6\u6700\u9ad8\u7684\u7ebf\u6761\uff0c\u968f\u540e\u70b9\u51fb\u201c\u4fdd\u5b58\u201d\u5373\u53ef\u5b8c\u6210\u6821\u51c6\u3002</p>';
    }
  }

  function setPage(page) {
    state.page = page;
    var isSelect = page === 'select';
    var isReady = page === 'ready';
    document.getElementById('panelSetup').hidden = isSelect;
    document.getElementById('panelSelect').hidden = !isSelect;
    document.getElementById('revert').hidden = !isSelect;
    document.getElementById('save').hidden = !isSelect;
    var split = document.getElementById('mainSplit');
    if (split) split.hidden = isSelect;
    var btn = document.getElementById('mainBtn');
    var caret = document.getElementById('mainMenuBtn');
    if (btn) {
      btn.disabled = false;
      btn.textContent = isReady ? '\u6253\u5370' : '\u5f00\u59cb\u5207\u7247 \u2192';
    }
    if (caret) caret.disabled = false;
    var inputs = document.querySelectorAll('.step-row input');
    for (var s = 0; s < inputs.length; s++) inputs[s].disabled = isReady;
    setStatus('');

    if (isSelect) {
      state.draft = { x: state.saved.x, y: state.saved.y, z: state.saved.z };
      state.sel = null;
      state.pick = null;
      renderPlate(true);
      updateLegend();
      buildTips();
      buildReadings();
      syncSelection();
      refresh(true);
    } else {
      // 第一页只做静态预览：不管上一页选中了哪条线/哪个平面，都不带过来。
      state.sel = null;
      state.pick = null;
      renderPlate(false);
      updateLegend();
      if (isReady) updateHint();
    }
  }

  function updateHint() {
    var node = document.getElementById('hint');
    if (!node) return;
    var isZ = KIND === 'z';
    var head = '\u8f83\u5927\u6b65\u8fdb\u503c\u7528\u4e8e\u7c97\u8c03\uff0c' +
               '\u8f83\u5c0f\u7684\u6b65\u8fdb\u503c\u7528\u4e8e\u7ec6\u8c03\u3002\n';
    var half = (COUNT - 1) / 2;
    if (isZ) {
      node.textContent = head + '\u73b0\u5728 Z \u6b65\u8fdb ' + fmt(STEP.z) + ' mm\uff1a' + COUNT +
        ' \u4e2a\u5e73\u9762\u4ece ' + signed(half * STEP.z) + ' mm \u9010\u7ea7\u964d\u5230 ' +
        signed(-half * STEP.z) + ' mm\uff0c\u6bcf\u4e2a\u4f4e ' + fmt(STEP.z) + ' mm\u3002' +
        '\u770b\u5230\u6d82\u80f6\u6b63\u597d\u538b\u4f4f\u7eb8\u9762\u5c31\u505c\u3002';
    } else {
      node.textContent = head + '\u73b0\u5728 X \u6b65\u8fdb ' + fmt(STEP.x) + ' mm\u3001Y \u6b65\u8fdb ' +
        fmt(STEP.y) + ' mm\uff1a' + COUNT + ' \u6761\u7ebf\u628a\u53ef\u6d4b\u504f\u5dee\u644a\u5f00\u6210 X \u00b1' +
        fmt(half * STEP.x) + ' mm\u3001Y \u00b1' + fmt(half * STEP.y) +
        ' mm\uff0c\u76f8\u90bb\u4e24\u6761\u6b63\u597d\u5dee\u4e00\u4e2a\u6b65\u8fdb\u503c\u3002';
    }
  }

  function buildStepRows() {
    var host = document.getElementById('stepRows');
    host.innerHTML = '';
    AXES.forEach(function (axis) {
      var row = el('div', { 'class': 'step-row' });
      var label = el('label', { 'for': 'step-' + axis }, axis.toUpperCase() + ' \u6b65\u8fdb');
      var input = el('input', {
        id: 'step-' + axis, type: 'number', min: '0.01', max: '5', step: '0.01',
        inputmode: 'decimal', 'data-axis': axis
      });
      input.value = fmt(STEP[axis]);
      input.addEventListener('input', function () {
        var v = parseFloat(input.value);
        if (isFinite(v) && v > 0) {
          STEP[axis] = v;
          refreshGeometry();
          refreshPreviewLabels();
          updateHint();
        }
      });
      input.addEventListener('change', function () {
        var v = parseFloat(input.value);
        if (!isFinite(v) || v <= 0) v = axis === 'z' ? 0.1 : 0.2;
        v = Math.min(5, Math.max(0.01, v));
        STEP[axis] = v;
        input.value = fmt(v);
        refreshGeometry();
        refreshPreviewLabels();
        updateHint();
      });
      row.appendChild(label);
      row.appendChild(input);
      row.appendChild(el('span', { 'class': 'unit' }, 'mm'));
      host.appendChild(row);
    });
  }

  function requestSlice() {
    var btn = document.getElementById('mainBtn');
    if (!btn || btn.disabled) return;
    btn.disabled = true;
    document.getElementById('mainMenuBtn').disabled = true;
    btn.textContent = '\u6b63\u5728\u5207\u7247\u2026';
    setStatus('\u6b63\u5728\u5207\u7247\u2026');
    var msg = {
      mkp: 'calib', kind: KIND, action: 'slice',
      steps: { x: STEP.x, y: STEP.y, z: STEP.z },
      count: COUNT
    };
    if (!post(msg)) {
      btn.disabled = false;
      document.getElementById('mainMenuBtn').disabled = false;
      btn.textContent = '\u5f00\u59cb\u5207\u7247 \u2192';
      setStatus('\u4e3b\u7a0b\u5e8f\u6865\u4e0d\u53ef\u7528', 'err');
    }
  }

  function wireMenu() {
    var menu = document.getElementById('mainMenu');
    var caret = document.getElementById('mainMenuBtn');
    var btn = document.getElementById('mainBtn');
    if (!menu || !caret || !btn) return;
    caret.addEventListener('click', function (e) {
      e.stopPropagation();
      menu.hidden = !menu.hidden;
    });
    btn.addEventListener('click', function () {
      if (state.page === 'ready') {
        post({ mkp: 'calib', kind: KIND, action: 'print' });
        setPage('select');
      } else if (state.page === 'select') {
        post({ mkp: 'calib', kind: KIND, action: 'print' });
      } else {
        requestSlice();
      }
    });
    menu.addEventListener('click', function (e) {
      var t = e.target;
      if (!t || !t.getAttribute) return;
      var act = t.getAttribute('data-act');
      if (!act) return;
      menu.hidden = true;
      post({ mkp: 'calib', kind: KIND, action: act });
    });
    document.addEventListener('click', function () { menu.hidden = true; });

    document.getElementById('revert').addEventListener('click', function () {
      post({ mkp: 'calib', kind: KIND, action: 'back' });
      setPage('setup');
    });
    document.getElementById('save').addEventListener('click', save);
    document.getElementById('plate').addEventListener('click', onPlateClick);
  }

  function initSetup() {
    var isZ = KIND === 'z';
    document.getElementById('title').textContent = isZ ? 'Z \u6821\u51c6' : 'XY \u6821\u51c6';
    document.getElementById('subtitle').textContent = isZ
      ? '\u5148\u5b9a\u6b65\u8fdb\uff0c\u518d\u5207\u7247\u770b\u6d82\u80f6\u5e73\u9762'
      : '\u5148\u5b9a\u6b65\u8fdb\uff0c\u518d\u5207\u7247\u770b\u91cd\u5408\u7684\u7ebf';

    ['x', 'y', 'z'].forEach(function (axis) {
      var v = parseFloat(qs.get(axis));
      if (isFinite(v)) {
        state.saved[axis] = round2(v);
        state.draft[axis] = round2(v);
      }
    });

    var chip = document.getElementById('chip');
    if (chip) {
      chip.textContent = '\u5df2\u9501\u76d8\uff0c\u6a21\u578b\u4e0d\u53ef\u62d6\u52a8\u6216\u65cb\u8f6c';
      chip.hidden = false;
    }

    if (plate) {
      applyTheme();
      refreshGeometry();
      buildStepRows();
      updateHint();
      renderPlate(false);
      updateLegend();
    }
  }

  function boot() {
    wireMenu();
    if (!plate) {
      document.getElementById('legend').textContent = 'plate-data.js \u7f3a\u5931';
      return;
    }
    initSetup();
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();
})();
