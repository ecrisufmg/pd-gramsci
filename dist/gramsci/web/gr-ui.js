/**
 * gr-ui.js - web controls for gramsci patches. No dependencies, no build step, works offline.
 *
 * 1. Whole patch, automatically (what index.html does):
 *
 *      GrUI.app(document.getElementById('app'));
 *
 *    It connects to ws://<host>/ws (the ?token= of the page URL is passed on), asks /gr/list, builds one panel
 *    per patch prefix and keeps both sides in sync. Options: {url, interval, layout: 'auto'|'patch'|'stacked'}.
 *
 * 2. Your own page, one control at a time (link gr-ui.css as well):
 *
 *      const link = GrUI.connect();                       // {url, interval, onMessage, onStatus}
 *      const cut = GrUI.create('slider', {
 *        width: 24, height: 128,                          // logical pixels, as in the patch
 *        props: {min: 20, max: 20000, mode: 'log'},
 *        label: 'Cutoff',
 *        onChange: (values, info) => link.send('/gr/patch/cutoff', values, info)
 *      });
 *      box.appendChild(cut.el);                           // cut.el fills its parent element
 *      link.onMessage((address, values) => { if (address === '/gr/patch/cutoff') cut.set(values); });
 *
 *    Classes: slider, rslider, knob, numbox, switch, button, radio, tab, ddmenu, multislider, gain~.
 *    Any other name gives a neutral placeholder.
 *
 *    Control: el, set(values), field(name, values), setProp(name, values), setLabel(text), resize(w, h),
 *    destroy(). set() never calls onChange. While a finger or the mouse holds the control, incoming values wait
 *    until it is released. values is always an array, as on the wire:
 *      slider, knob, numbox [v]      rslider [low, high]        switch, button [state]
 *      radio, tab, ddmenu [index]    multislider [v0, v1, ...]  gain~ [dB] or [index, dB]
 *
 *    link.send() sends at most one message per address every `interval` ms and always sends the last value.
 *
 * Wire format: WebSocket text frames, {"a": "/address", "v": [numbers or strings]}.
 */
(function (global) {
  'use strict';

  // ------------------------------------------------------------------ colors (as gr_theme.h)

  const clamp = (v, lo, hi) => Math.min(Math.max(v, lo), hi);
  const within = (v, a, b) => clamp(v, Math.min(a, b), Math.max(a, b));

  function hex(s) {
    const m = /^#?([0-9a-f]{6})$/i.exec(String(s));
    if (!m) return null;
    const n = parseInt(m[1], 16);
    return [n >> 16, (n >> 8) & 255, n & 255];
  }
  const css = (c, a) => a === undefined
    ? 'rgb(' + c.map(Math.round).join(',') + ')'
    : 'rgba(' + c.map(Math.round).join(',') + ',' + a + ')';
  const lerp = (a, b, t) => a.map((x, i) => x + (b[i] - x) * t);
  const luma = (c) => 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
  const ink = (bg) => (luma(bg) > 150 ? [20, 20, 24] : [250, 250, 252]);

  function hsb(h, s, v) {
    const i = Math.floor(h * 6), f = h * 6 - i;
    const p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    return [[v, t, p], [q, v, p], [p, v, t], [p, q, v], [t, p, v], [v, p, q]][((i % 6) + 6) % 6].map((x) => x * 255);
  }
  function toHsb(c) {
    const [r, g, b] = c.map((x) => x / 255);
    const max = Math.max(r, g, b), d = max - Math.min(r, g, b);
    let h = 0;
    if (d) h = max === r ? (g - b) / d : max === g ? (b - r) / d + 2 : (r - g) / d + 4;
    return [((h / 6) % 1 + 1) % 1, max ? d / max : 0, max];
  }

  // a color property: "#RRGGBB", three numbers 0..1 (hue saturation brightness) or three 0..255 (r g b)
  function color(v) {
    if (!v || !v.length) return null;
    if (v.length >= 3 && v.every((x) => typeof x === 'number'))
      return v.every((x) => x <= 1) ? hsb(v[0], v[1], v[2]) : v.slice(0, 3);
    return hex(v[0]);
  }

  // the "dark" theme of gramsci, with the roles derived as in gr_theme.h; bg, fg and accent replace theirs
  function theme(props) {
    const p = props || {};
    const bg = color(p.bg), fg = color(p.fg), ac = color(p.accent);
    const surface = bg || hex('#2D2F32');
    const dark = luma(surface) < 128;
    const text = fg || (dark ? hex('#EFEFEF') : hex('#1D1F22'));
    const accent = ac || hex('#D93636');
    const well = bg ? lerp(surface, text, 0.1) : hex('#404347');
    const border = bg ? lerp(surface, text, 0.25) : hex('#5E6267');
    const t = {
      dark, surface, text, accent, well, border,
      raised: lerp(well, text, 0.1),
      textDim: lerp(text, surface, 0.38),
      grid: lerp(surface, border, 0.65)
    };
    const a = toHsb(accent);
    const gap = (x, y) => Math.min(Math.abs(x - y), 1 - Math.abs(x - y));
    if (a[1] < 0.12) {
      t.led = text; t.slider = accent; t.graph = lerp(accent, text, 0.35);
    } else {
      const lh = [0.115, 0.155, 0.36, 0.52].find((h) => gap(h, a[0]) >= 0.1) || 0.115;
      t.led = hsb(lh, dark ? 0.78 : 0.92, dark ? 0.98 : 0.6);
      const h1 = (a[0] + 0.04) % 1, h2 = (a[0] + 0.96) % 1;
      t.slider = hsb(gap(h1, lh) >= gap(h2, lh) ? h1 : h2, a[1] * (dark ? 0.55 : 0.75),
        dark ? Math.max(a[2], 0.92) : Math.min(a[2], 0.62));
      t.graph = hsb(a[0] > 0.48 && a[0] < 0.7 ? 0.73 : 0.55, Math.min(Math.max(a[1], 0.45), dark ? 0.62 : 0.72),
        dark ? 0.9 : 0.72);
    }
    t.button = accent;
    if (ac) t.slider = t.graph = ac;      // an accent sent by the patch paints every active part
    t.play = hex('#3CC378');
    return t;
  }

  // ------------------------------------------------------------------ transfer curves

  // gr.slider and gr.rslider: lin, log, or the dB fader with 0 dB at 85 % of the length of the object
  function sliderCurve(mode, min, max, length, handle) {
    const db = mode === 'db' && min < 0 && max >= 0;
    let zero = 1;
    if (db && max > 0) {
      const track = length - handle;
      zero = track > 0 ? clamp((0.85 * (length - 2) - handle * 0.5) / track, 0.1, 0.9) : 0.85;
    }
    const lg = (x) => Math.log(Math.max(0.0001, x));
    return {
      db, zero,
      toPos(v) {
        v = within(v, min, max);
        if (mode === 'log') {
          if (v <= 0 || Math.abs(lg(max) - lg(min)) < 1e-9) return 0;
          return clamp((Math.log(v) - lg(min)) / (lg(max) - lg(min)), 0, 1);
        }
        if (db) {
          if (v > 0) return zero + (1 - zero) * (v / Math.max(0.001, max));
          const lin = clamp((v - min) / -min, 0, 1);
          if (lin < 0.5) return 0.2 * zero * (lin / 0.5);
          if (lin < 0.833) return 0.2 * zero + 0.3 * zero * ((lin - 0.5) / 0.333);
          return 0.5 * zero + 0.5 * zero * ((lin - 0.833) / 0.167);
        }
        return max === min ? 0 : (v - min) / (max - min);
      },
      toValue(p) {
        p = clamp(p, 0, 1);
        if (mode === 'log') return within(Math.exp(lg(min) + p * (lg(max) - lg(min))), min, max);
        if (db) {
          if (p > zero) return ((p - zero) / (1 - zero)) * max;
          let lin;
          if (p < 0.2 * zero) lin = 0.5 * (p / (0.2 * zero));
          else if (p < 0.5 * zero) lin = 0.5 + 0.333 * ((p - 0.2 * zero) / (0.3 * zero));
          else lin = 0.833 + 0.167 * ((p - 0.5 * zero) / (0.5 * zero));
          return min + lin * -min;
        }
        return min + p * (max - min);
      }
    };
  }

  // gr.gain~: audio-app fader law
  const FU = [0, 12, 24, 36, 48, 54, 60, 66, 72].map((x) => x / 72);
  const FP = [0, 0.08, 0.18, 0.32, 0.52, 0.65, 0.78, 0.89, 1];
  function piecewise(x, from, to) {
    x = clamp(x, 0, 1);
    for (let i = 1; i < from.length; ++i)
      if (x <= from[i]) return to[i - 1] + ((to[i] - to[i - 1]) * (x - from[i - 1])) / (from[i] - from[i - 1]);
    return 1;
  }
  function gainCurve(mode, min, max) {
    if (mode !== 'db') return sliderCurve(mode === 'log' ? 'log' : 'lin', min, max, 0, 0);
    return {
      db: min < 0 && max >= 0,
      toPos: (v) => (max === min ? 0 : piecewise((within(v, min, max) - min) / (max - min), FU, FP)),
      toValue: (p) => within(min + piecewise(p, FP, FU) * (max - min), min, max)
    };
  }

  // gr.knob
  function knobCurve(mode, min, max, exp) {
    const log = mode === 'log' && min > 0 && max > 0;
    return {
      toPos(v) {
        v = within(v, min, max);
        if (max === min) return 0;
        if (log) return clamp(Math.log(v / min) / Math.log(max / min), 0, 1);
        const n = (v - min) / (max - min);
        return clamp(exp !== 1 ? Math.pow(n, 1 / exp) : n, 0, 1);
      },
      toValue(p) {
        p = clamp(p, 0, 1);
        if (log) return min * Math.exp(p * Math.log(max / min));
        return min + (exp !== 1 ? Math.pow(p, exp) : p) * (max - min);
      }
    };
  }

  const fmtShort = (v) => v.toFixed(Math.abs(v) >= 100 ? 0 : Math.abs(v) >= 10 ? 1 : 2);
  const fmtG = (v, digits) => String(Number(v.toPrecision(digits)));

  // ------------------------------------------------------------------ drawing

  const SVGNS = 'http://www.w3.org/2000/svg';
  let measurer = null;
  function textWidth(t, size) {
    if (measurer === null && typeof document !== 'undefined') {
      const c = document.createElement('canvas');
      measurer = (c.getContext && c.getContext('2d')) || false;
    }
    if (!measurer) return String(t).length * size * 0.56;
    measurer.font = size + 'px system-ui, sans-serif';
    return measurer.measureText(t).width;
  }

  // a small painter over an SVG group; text always goes through textContent
  class Pen {
    constructor(root) { this.root = root; }
    el(name, attrs) {
      const e = document.createElementNS(SVGNS, name);
      for (const k in attrs) e.setAttribute(k, attrs[k]);
      this.root.appendChild(e);
      return e;
    }
    rect(x, y, w, h, r, fill, stroke, sw) {
      if (w <= 0 || h <= 0) return null;
      return this.el('rect', { x, y, width: w, height: h, rx: r || 0, fill: fill || 'none', stroke: stroke || 'none', 'stroke-width': sw || 1 });
    }
    line(x1, y1, x2, y2, stroke, sw) {
      return this.el('line', { x1, y1, x2, y2, stroke, 'stroke-width': sw || 1, 'stroke-linecap': 'round' });
    }
    circle(cx, cy, r, fill, stroke, sw) {
      if (r <= 0) return null;
      return this.el('circle', { cx, cy, r, fill: fill || 'none', stroke: stroke || 'none', 'stroke-width': sw || 1 });
    }
    path(d, fill, stroke, sw) {
      return this.el('path', { d, fill: fill || 'none', stroke: stroke || 'none', 'stroke-width': sw || 1, 'stroke-linejoin': 'round' });
    }
    arc(cx, cy, r, a0, a1, stroke, sw) {
      if (a1 - a0 < 0.005) return null;
      const p = (a) => (cx + Math.cos(a) * r) + ' ' + (cy + Math.sin(a) * r);
      return this.path('M' + p(a0) + 'A' + r + ' ' + r + ' 0 ' + (a1 - a0 > Math.PI ? 1 : 0) + ' 1 ' + p(a1), null, stroke, sw);
    }
    // vertically centred on cy; anchor: start, middle or end
    text(t, x, cy, size, fill, anchor) {
      const e = this.el('text', { x, y: cy, 'font-size': size, fill, 'dominant-baseline': 'central', 'text-anchor': anchor || 'start' });
      e.textContent = t;
      return e;
    }
  }

  // ------------------------------------------------------------------ base control

  const CAPTION = 18;       // room of a caption above or below, as in gramsci
  const SELECTORS = ['set', 'values', 'setindex'];

  class Control {
    constructor(cls, opts) {
      const o = opts || {};
      this.cls = cls;
      this.props = Object.create(null);     // names come from the network
      for (const k in o.props || {}) this.props[k] = [].concat(o.props[k]);
      this.label = o.label && o.label !== '-' ? String(o.label) : '';
      this.boxW = o.width || this.defaultSize()[0];
      this.boxH = o.height || this.defaultSize()[1];
      this.onChange = o.onChange || (() => {});
      this.held = new Map();          // pointerId -> state of that finger
      this.pending = null;            // values that arrived while held
      this.lastTap = 0;

      this.el = document.createElement('div');
      this.el.className = 'gr-w gr-' + cls.replace('~', '-tilde');
      this.el.tabIndex = -1;
      this.svg = document.createElementNS(SVGNS, 'svg');
      this.svg.setAttribute('preserveAspectRatio', 'none');
      this.el.appendChild(this.svg);
      this.listen();
      this.init();
      this.configure();
      this.redraw();
    }

    // -------- to be overridden
    defaultSize() { return [64, 24]; }
    init() {}
    configure() {}                    // reads this.props
    apply() {}                        // a value from outside
    draw() {}
    down() { return null; }
    move() {}
    up() {}
    value() { return []; }

    // -------- properties
    num(name, d) { const v = this.props[name]; return v && typeof v[0] === 'number' ? v[0] : v && v.length && isFinite(Number(v[0])) ? Number(v[0]) : d; }
    str(name, d) { const v = this.props[name]; return v && v.length ? v.join(' ') : d; }
    flag(name, d) { return this.num(name, d ? 1 : 0) !== 0; }
    isVertical(d) {
      if (this.props.vert) return this.flag('vert', d);
      if (this.props.vertical) return this.flag('vertical', d);
      if (this.props.horizontal) return !this.flag('horizontal', !d);
      const o = this.str('orientation', '');
      return o ? /^v/i.test(o) || o === '1' : d;
    }
    mode(d) {
      const m = String(this.str('mode', d)).toLowerCase();
      if (m === 'log' || m === 'exponential') return 'log';
      if (m === 'db' || m === 'dbfader') return 'db';
      return m === 'linear' ? 'lin' : m;
    }
    setProp(name, values) {
      this.props[name] = [].concat(values);
      this.theme = null;
      this.configure();
      this.redraw();
    }
    setLabel(label) {
      this.label = label && label !== '-' ? String(label) : '';
      this.redraw();
    }
    resize(w, h) {
      if (w === this.boxW && h === this.boxH) return;
      this.boxW = w; this.boxH = h;
      this.configure();
      this.redraw();
    }
    colors() { return this.theme || (this.theme = theme(this.props)); }

    // the part of the box the control is drawn in (the rest is the caption)
    body() {
      const r = { x: 0, y: 0, w: this.boxW, h: this.boxH };
      if (!this.label) return r;
      const side = this.str('captionpos', 'top');
      const room = Math.ceil(textWidth(this.label, 9)) + 8;
      if (side === 'left') { r.x = Math.min(room, r.w / 2); r.w -= r.x; }
      else if (side === 'right') r.w -= Math.min(room, r.w / 2);
      else {
        const s = Math.min(CAPTION, r.h / 2);
        if (side !== 'bottom') r.y = s;
        r.h -= s;
      }
      return r;
    }
    get w() { return this.body().w; }
    get h() { return this.body().h; }

    redraw() {
      if (this.queued) return;
      this.queued = true;
      const paint = () => {
        this.queued = false;
        this.svg.setAttribute('viewBox', '0 0 ' + this.boxW + ' ' + this.boxH);
        while (this.svg.firstChild) this.svg.removeChild(this.svg.firstChild);
        const b = this.body();
        const g = document.createElementNS(SVGNS, 'g');
        g.setAttribute('transform', 'translate(' + b.x + ' ' + b.y + ')');
        this.svg.appendChild(g);
        this.draw(new Pen(g), b.w, b.h, this.colors());
        if (this.label) this.drawCaption(new Pen(this.svg), b);
      };
      if (typeof requestAnimationFrame === 'function') requestAnimationFrame(paint);
      else paint();
    }
    drawCaption(pen, b) {
      const c = css(this.colors().textDim);
      if (b.x > 0) pen.text(this.label, 2, this.boxH / 2, 9, c);
      else if (b.w < this.boxW) pen.text(this.label, b.w + 4, this.boxH / 2, 9, c);
      else pen.text(this.label, 2, b.y > 0 ? b.y / 2 : b.h + (this.boxH - b.h) / 2, 9, c);
    }

    // -------- values
    set(values) {
      let v = [].concat(values);
      if (v.length > 1 && typeof v[0] === 'string' && SELECTORS.includes(v[0])) v = v.slice(1);
      if (this.held.size) {
        (this.pending || (this.pending = [])).push(v);
        if (this.pending.length > 64) this.pending.shift();
        return;
      }
      this.apply(v);
      this.redraw();
    }
    field(name, values) {
      this.setProp(name, values);
    }
    emit(values, info) {
      this.pending = null;            // what the user does now is newer than what arrived before
      this.redraw();
      this.onChange(values, info || {});
    }

    // -------- pointers: one state per finger, so that several controls (and faders) move at once
    point(e) {
      const r = this.el.getBoundingClientRect();
      const b = this.body();
      return {
        x: ((e.clientX - r.left) * this.boxW) / (r.width || 1) - b.x,
        y: ((e.clientY - r.top) * this.boxH) / (r.height || 1) - b.y,
        cx: e.clientX, cy: e.clientY,
        shift: !!e.shiftKey, alt: !!e.altKey, type: e.pointerType || 'mouse', id: e.pointerId
      };
    }
    // second press in the same place within 300 ms
    isDouble(p) {
      const now = Date.now(), last = this.tapAt;
      const dbl = !!last && now - this.lastTap < 300 && Math.hypot(p.cx - last.cx, p.cy - last.cy) < 24;
      this.lastTap = dbl ? 0 : now;
      this.tapAt = p;
      return dbl;
    }
    // In a scrolling page a touch must not change a value before it is known not to be a scroll
    deferred(p) {
      return p.type === 'touch' && !!this.el.closest && !!this.el.closest('.gr-stacked');
    }
    start(p) {
      const s = this.down(p);
      if (s === null || s === undefined) return false;
      this.held.set(p.id, s);
      return true;
    }
    listen() {
      const el = this.el;
      let waiting = null;
      el.addEventListener('pointerdown', (e) => {
        if (e.button > 0 || e.target.tagName === 'INPUT') return;
        const p = this.point(e);
        if (this.deferred(p) && this.scrollable()) { waiting = p; return; }
        if (this.start(p)) {
          e.preventDefault();
          try { el.setPointerCapture(e.pointerId); } catch (err) { /* pointer already gone */ }
        }
      });
      el.addEventListener('pointermove', (e) => {
        const p = this.point(e);
        if (waiting && waiting.id === p.id) {
          const dx = Math.abs(p.cx - waiting.cx), dy = Math.abs(p.cy - waiting.cy);
          if (Math.max(dx, dy) < 6) return;
          const first = waiting;
          waiting = null;
          if (this.start(first)) {
            try { el.setPointerCapture(e.pointerId); } catch (err) { /* pointer already gone */ }
          }
        }
        const s = this.held.get(p.id);
        if (s !== undefined) { e.preventDefault(); this.move(p, s); }
      });
      const end = (e) => {
        const p = this.point(e);
        if (waiting && waiting.id === p.id) {
          const first = waiting;
          waiting = null;
          if (e.type === 'pointerup') this.start(first);
        }
        if (!this.held.has(p.id)) return;
        const s = this.held.get(p.id);
        this.held.delete(p.id);
        this.up(p, s);
        if (!this.held.size && this.pending) {
          const list = this.pending;
          this.pending = null;
          for (const v of list) this.apply(v);
        }
        this.redraw();
      };
      el.addEventListener('pointerup', end);
      el.addEventListener('pointercancel', end);
      el.addEventListener('lostpointercapture', end);
      el.addEventListener('contextmenu', (e) => e.preventDefault());
    }
    scrollable() { return false; }
    destroy() { this.el.remove(); }
  }

  // ------------------------------------------------------------------ slider

  // fine adjust with Shift: the handle moves a tenth of the pointer
  function relative(s, p, along, track) {
    s.pos = clamp(s.pos + ((along - s.last) / track) * (p.shift ? 0.1 : 1), 0, 1);
    s.last = along;
    return s.pos;
  }

  class Slider extends Control {
    defaultSize() { return [24, 128]; }
    init() { this.v = null; }
    configure() {
      this.vert = this.isVertical(this.h >= this.w);
      this.m = this.mode('lin');
      this.min = this.num('min', this.m === 'db' ? -120 : 0);
      this.max = this.num('max', this.m === 'db' ? 12 : 1);
      this.showValue = this.flag('showvalue', false);
      this.v = within(this.v === null ? this.num('default', this.min) : this.v, this.min, this.max);
    }
    geometry() {
      const w = this.w, h = this.h;
      const strip = this.showValue ? (this.vert ? textWidth('-120.0', 7.5) + 6 : 11) : 0;
      const cross = (this.vert ? w : h) - strip;
      const length = this.vert ? h : w;
      const handle = Math.min(Math.max(8, cross * 0.42), length * 0.5);
      return { w, h, cross, length, handle, track: Math.max(1, length - handle), curve: sliderCurve(this.m, this.min, this.max, length, handle) };
    }
    value() { return [this.v]; }
    apply(v) {
      if (typeof v[0] === 'number') this.v = within(v[0], this.min, this.max);
    }
    along(p) { return this.vert ? this.h - p.y : p.x; }
    resetTarget() {
      const d = this.curveDb() ? 0 : this.max;
      return within(this.num('reset', d), this.min, this.max);
    }
    curveDb() { return this.m === 'db' && this.min < 0 && this.max >= 0; }
    scrollable() { return !this.vert; }
    down(p) {
      const g = this.geometry(), along = this.along(p);
      if (this.isDouble(p)) {
        this.v = this.resetTarget();
        this.emit([this.v]);
        return { jumped: true };
      }
      const s = { last: along, pos: g.curve.toPos(this.v) };
      if (!p.shift) {
        s.pos = clamp((along - g.handle * 0.5) / g.track, 0, 1);
        this.v = g.curve.toValue(s.pos);
        this.emit([this.v]);
      }
      return s;
    }
    move(p, s) {
      if (s.jumped) return;
      const g = this.geometry(), along = this.along(p);
      if (p.shift) relative(s, p, along, g.track);
      else { s.pos = clamp((along - g.handle * 0.5) / g.track, 0, 1); s.last = along; }
      this.v = g.curve.toValue(s.pos);
      this.emit([this.v]);
    }
    draw(pen, w, h, t) {
      const g = this.geometry();
      const c = g.cross, hs = g.handle, pos = g.curve.toPos(this.v);
      pen.rect(0, 0, w, h, 4, css(t.surface));
      if (g.curve.db) {
        const z = hs * 0.5 + g.curve.zero * (g.length - hs);
        if (this.vert) pen.line(2, h - z, c - 2, h - z, css(t.textDim), 1.5);
        else pen.line(z, 2, z, c - 2, css(t.textDim), 1.5);
      }
      const slot = css(lerp(t.well, t.textDim, 0.2));
      if (this.vert) {
        pen.rect((c - 4) / 2, hs / 2, 4, h - hs, 2, slot);
        const y = h - hs / 2 - pos * (h - hs);
        pen.rect((c - 4) / 2, y, 4, h - hs / 2 - y, 2, css(t.slider, 0.55));
        pen.rect(2, y - hs / 2, c - 4, hs, 3, css(t.slider));
        if (this.showValue) pen.text(fmtShort(this.v), c + 2, y, 7.5, css(t.slider));
      } else {
        pen.rect(hs / 2, (c - 4) / 2, w - hs, 4, 2, slot);
        const x = hs / 2 + pos * (w - hs);
        pen.rect(hs / 2, (c - 4) / 2, x - hs / 2, 4, 2, css(t.slider, 0.55));
        pen.rect(x - hs / 2, 2, hs, c - 4, 3, css(t.slider));
        if (this.showValue) {
          const s = fmtShort(this.v), tw = textWidth(s, 7.5);
          pen.text(s, clamp(x - tw / 2, 1, Math.max(1, w - tw - 1)), c + (h - c) / 2, 7.5, css(t.slider));
        }
      }
    }
  }

  // ------------------------------------------------------------------ range slider

  class RSlider extends Control {
    defaultSize() { return [130, 20]; }
    init() { this.v = null; }
    configure() {
      this.vert = this.isVertical(!(this.w > this.h));
      this.m = this.mode('lin');
      const a = this.num('min', this.m === 'db' ? -120 : 0), b = this.num('max', this.m === 'db' ? 12 : 1);
      this.min = Math.min(a, b); this.max = Math.max(a, b);
      this.showValue = this.flag('showvalue', false);
      if (this.v === null) this.v = this.m === 'db' ? [this.min, this.min] : [0, 0];
      this.v = this.v.map((x) => within(x, this.min, this.max));
    }
    geometry() {
      const w = this.w, h = this.h;
      const strip = this.showValue ? (this.vert ? textWidth('-120.0', 7.5) + 6 : 11) : 0;
      const cross = (this.vert ? w : h) - strip;
      const length = this.vert ? h : w;
      const hs = Math.min(clamp(cross * 0.3, 4, 7), length * 0.2);
      const curve = sliderCurve(this.m, this.min, this.max, length, hs);
      return { w, h, cross, length, hs, track: Math.max(1, length - hs), curve, pos: this.v.map((x) => curve.toPos(x)) };
    }
    value() { return this.v.slice(); }
    apply(v) {
      if (v.length < 2 || typeof v[0] !== 'number' || typeof v[1] !== 'number') return;
      const a = within(v[0], this.min, this.max), b = within(v[1], this.min, this.max);
      this.v = [Math.min(a, b), Math.max(a, b)];
    }
    at(p, g) { return clamp(((this.vert ? g.h - p.y : p.x) - g.hs / 2) / g.track, 0, 1); }
    scrollable() { return !this.vert; }
    gripBox(g) {
      const mid = g.hs / 2 + ((g.pos[0] + g.pos[1]) / 2) * g.track;
      const len = Math.max(6, g.cross - 4), size = clamp(g.hs * 0.9, 10, 22);
      const side = Math.max(1, g.cross / 2 - len / 2 - 7);
      return this.vert
        ? { x: side, y: clamp(g.h - mid - size / 2, 1, Math.max(1, g.h - size - 1)), w: 6, h: size }
        : { x: clamp(mid - size / 2, 1, Math.max(1, g.w - size - 1)), y: side, w: size, h: 6 };
    }
    setHandle(i, pos, g) {
      const x = g.curve.toValue(pos);
      this.v[i] = i === 0 ? Math.min(x, this.v[1]) : Math.max(x, this.v[0]);
    }
    down(p) {
      const g = this.geometry(), at = this.at(p, g), b = this.gripBox(g);
      const [lo, hi] = g.pos;
      const margin = Math.max(0.05, (g.hs * 0.5) / g.track);
      const grip = p.x >= b.x - 3 && p.x <= b.x + b.w + 3 && p.y >= b.y - 3 && p.y <= b.y + b.h + 3;
      const both = { both: true, last: this.vert ? g.h - p.y : p.x, lo, hi, off: 0 };
      if (grip || ((p.shift || p.alt) && at > lo && at < hi) || (at > lo + margin && at < hi - margin)) return both;
      const i = at < lo ? 0 : at > hi ? 1 : Math.abs(at - lo) < Math.abs(at - hi) ? 0 : 1;
      if (this.isDouble(p)) {
        const d = i === 0 ? this.min : (g.curve.db ? 0 : this.max);
        const x = within(this.num(i === 0 ? 'resetlow' : 'resethigh', d), this.min, this.max);
        this.v[i] = i === 0 ? Math.min(x, this.v[1]) : Math.max(x, this.v[0]);
        this.emit(this.v.slice());
        return { jumped: true };
      }
      // handles on top of each other: the direction of the drag chooses which one moves
      if (hi - lo < 1e-4 && Math.abs(at - lo) <= margin) return { either: at };
      const s = { handle: i, last: this.vert ? g.h - p.y : p.x, pos: g.pos[i] };
      if (!p.shift) { s.pos = at; this.setHandle(i, at, g); this.emit(this.v.slice()); }
      return s;
    }
    move(p, s) {
      if (s.jumped) return;
      const g = this.geometry(), along = this.vert ? g.h - p.y : p.x, at = this.at(p, g);
      if (s.either !== undefined) {
        if (at === s.either) return;
        s.handle = at < s.either ? 0 : 1;
        s.last = along; s.pos = at;
        delete s.either;
      }
      if (s.both) {
        s.off = clamp(s.off + ((along - s.last) / g.track) * (p.shift ? 0.1 : 1), -s.lo, 1 - s.hi);
        s.last = along;
        this.v = [g.curve.toValue(s.lo + s.off), g.curve.toValue(s.hi + s.off)];
      } else {
        if (p.shift) relative(s, p, along, g.track);
        else { s.pos = at; s.last = along; }
        this.setHandle(s.handle, s.pos, g);
      }
      this.emit(this.v.slice());
    }
    draw(pen, w, h, t) {
      const g = this.geometry(), c = g.cross, hs = g.hs, len = Math.max(6, c - 4);
      const thick = clamp(c * 0.22, 3, 5);
      const [lo, hi] = g.pos;
      pen.rect(0, 0, w, h, 0, css(t.surface));
      const slot = css(lerp(t.well, t.textDim, 0.2)), bar = css(t.slider.map((x) => x * 0.7));
      if (this.vert) pen.rect((c - 4) / 2, 4, 4, h - 8, 2, slot);
      else pen.rect(4, (c - 4) / 2, w - 8, 4, 2, slot);
      if (g.curve.db) {
        const z = hs / 2 + g.curve.zero * (g.length - hs);
        if (this.vert) pen.rect(2, h - z, c - 4, 1, 0, css(t.textDim));
        else pen.rect(z, 2, 1, c - 4, 0, css(t.textDim));
      }
      const fill = css(t.slider);
      if (this.vert) {
        const yl = h - hs / 2 - lo * g.track, yh = h - hs / 2 - hi * g.track;
        pen.rect((c - thick) / 2, yh, thick, yl - yh, 0, bar);
        pen.rect((c - len) / 2, yl - hs / 2, len, hs, 1.5, fill);
        pen.rect((c - len) / 2, yh - hs / 2, len, hs, 1.5, fill);
        if (this.showValue) {
          const gap = Math.max(0, 9 - (yl - yh)) / 2;
          pen.text(fmtShort(this.v[1]), c + 2, yh - gap, 7.5, fill);
          pen.text(fmtShort(this.v[0]), c + 2, yl + gap, 7.5, fill);
        }
      } else {
        const xl = hs / 2 + lo * g.track, xh = hs / 2 + hi * g.track;
        pen.rect(xl, (c - thick) / 2, xh - xl, thick, 0, bar);
        pen.rect(xl - hs / 2, (c - len) / 2, hs, len, 1.5, fill);
        pen.rect(xh - hs / 2, (c - len) / 2, hs, len, 1.5, fill);
        if (this.showValue) {
          const a = fmtShort(this.v[0]), b = fmtShort(this.v[1]);
          const wa = textWidth(a, 7.5), wb = textWidth(b, 7.5);
          const gap = Math.max(0, (wa + wb) / 2 + 3 - (xh - xl)) / 2;
          const ty = c + (h - c) / 2;
          pen.text(a, clamp(xl - gap - wa / 2, 1, Math.max(1, w - wa - 1)), ty, 7.5, fill);
          pen.text(b, clamp(xh + gap - wb / 2, 1, Math.max(1, w - wb - 1)), ty, 7.5, fill);
        }
      }
      const b = this.gripBox(g);
      pen.rect(b.x, b.y, b.w, b.h, 1.5, fill);
      for (let k = -1; k <= 1; ++k) {
        if (this.vert) pen.rect(b.x + 1.5, b.y + b.h / 2 + k * 2.5 - 0.5, b.w - 3, 1, 0, css(t.surface, 0.8));
        else pen.rect(b.x + b.w / 2 + k * 3 - 0.5, b.y + 1.5, 1, b.h - 3, 0, css(t.surface, 0.8));
      }
    }
  }

  // ------------------------------------------------------------------ knob

  class Knob extends Control {
    defaultSize() { return [44, 44]; }
    init() { this.v = null; }
    configure() {
      this.bipolar = this.flag('bipolar', false);
      this.min = this.num('min', this.bipolar ? -1 : 0);
      this.max = this.num('max', 1);
      if (this.max <= this.min) this.max = this.min + 1;
      this.curve = knobCurve(this.mode('lin'), this.min, this.max, this.num('exp', 1));
      this.style = this.str('style', 'arc');
      this.v = within(this.v === null ? this.resetTarget() : this.v, this.min, this.max);
    }
    resetTarget() { return within(this.num('default', this.num('reset', this.bipolar ? 0 : this.min)), this.min, this.max); }
    value() { return [this.v]; }
    apply(v) { if (typeof v[0] === 'number') this.v = within(v[0], this.min, this.max); }
    down(p) {
      if (this.isDouble(p)) {
        this.v = this.resetTarget();
        this.emit([this.v]);
      }
      return { x: p.cx, y: p.cy, pos: this.curve.toPos(this.v) };
    }
    // right and up increase; 0.004 of the range per patch pixel, 8 times finer with Shift
    move(p, s) {
      const scale = this.boxW / (this.el.getBoundingClientRect().width || this.boxW);
      const d = ((p.cx - s.x) - (p.cy - s.y)) * scale;
      s.x = p.cx; s.y = p.cy;
      if (!d) return;
      s.pos = clamp(s.pos + d * (p.shift ? 0.0005 : 0.004), 0, 1);
      this.v = this.curve.toValue(s.pos);
      this.emit([this.v]);
    }
    draw(pen, w, h, t) {
      const style = this.style, show = this.flag('showval', this.flag('showvalue', false));
      const text = this.str('knoblabel', this.str('text', ''));
      const lh = text ? 12 : 0, vh = show ? 12 : 0, avail = Math.max(8, h - lh - vh);
      const cx = w / 2, cy = lh + avail / 2;
      const r = Math.max(6, Math.min(w / 2, avail / 2) - (lh || vh ? 2.5 : 1.5));
      const a0 = 0.75 * Math.PI, a1 = 2.25 * Math.PI, mid = 1.5 * Math.PI;
      const a = a0 + this.curve.toPos(this.v) * (a1 - a0);
      const track = css(lerp(t.well, t.textDim, 0.22)), accent = css(t.slider), pointer = css(t.text), body = css(t.raised);
      const P = (ang, rad) => [cx + Math.cos(ang) * rad, cy + Math.sin(ang) * rad];
      const spoke = (from, to, c, sw) => pen.line(...P(a, from), ...P(a, to), c, sw);
      const sweep = (rad, sw, c) => {
        const from = this.bipolar ? Math.min(mid, a) : a0, to = this.bipolar ? Math.max(mid, a) : a;
        pen.arc(cx, cy, rad, from, to, c, sw);
      };
      pen.rect(0, 0, w, h, 4, css(t.surface));
      if (style === 'ring') {
        const sw = Math.max(3, r * 0.26), rm = r - sw / 2;
        pen.arc(cx, cy, rm, a0, a1, track, sw);
        sweep(rm, sw, accent);
        spoke(r - sw - 0.5, r + 0.5, pointer, 2.2);
      } else if (style === 'pie') {
        const rr = r - 1.5;
        pen.circle(cx, cy, rr, body, track, 1);
        const from = this.bipolar ? Math.min(mid, a) : a0, to = this.bipolar ? Math.max(mid, a) : a;
        if (to - from > 0.02)
          pen.path('M' + cx + ' ' + cy + 'L' + P(from, rr).join(' ') + 'A' + rr + ' ' + rr + ' 0 ' + (to - from > Math.PI ? 1 : 0) + ' 1 ' + P(to, rr).join(' ') + 'Z', accent);
        spoke(0, rr, pointer, 1.8);
      } else if (style === 'dot') {
        pen.circle(cx, cy, r - 1, body, track, 1.2);
        pen.circle(...P(a, (r - 1) * 0.68), Math.max(2, r * 0.12), accent);
      } else if (style === 'line') {
        pen.arc(cx, cy, r, a0, a1, css(t.border), 1.5);
        sweep(r, 2, accent);
        pen.circle(cx, cy, r - 1, body, track, 1);
        spoke((r - 1) * 0.2, r - 3, pointer, 2);
        pen.circle(cx, cy, Math.max(2, r * 0.14), track);
      } else if (style === 'ticks') {
        const len = Math.max(3, r * 0.18), dial = r - len - 2.5;
        for (let i = 0; i < 15; ++i) {
          const at = a0 + (i / 14) * (a1 - a0);
          const on = this.bipolar ? (a >= mid ? at >= mid && at <= a + 0.02 : at <= mid && at >= a - 0.02) : at <= a + 0.02;
          pen.line(...P(at, r - len), ...P(at, r), on ? accent : track, on ? 1.8 : 1.2);
        }
        pen.circle(cx, cy, dial, body, track, 1);
        spoke(dial * 0.25, dial - 2, pointer, 2);
      } else {
        const bare = style === 'arc_only' || this.flag('nobody', false);
        const sw = Math.max(2, r * (bare ? 0.2 : 0.16)), ar = r - sw / 2, br = ar - sw / 2 - 2;
        if (!bare && br > 4) pen.circle(cx, cy, br, body, track, 1);
        pen.arc(cx, cy, ar, a0, a1, track, sw);
        sweep(ar, sw, accent);
        pen.circle(...P(a, ar), Math.max(1.5, sw * 0.45), pointer);
        if (!bare && br > 7) spoke(br * 0.35, br - 2, pointer, 1.5);
      }
      if (text) pen.text(text, cx, 6, 8.5, css(t.text), 'middle');
      if (show) {
        const unit = this.str('unit', '');
        pen.text(fmtShort(this.v) + (unit ? ' ' + unit : ''), cx, h - 6, 8, css(t.text), 'middle');
      }
    }
  }

  // ------------------------------------------------------------------ number box

  class NumBox extends Control {
    defaultSize() { return [52, 20]; }
    init() { this.v = 0; this.locked = null; this.input = null; }
    configure() {
      this.min = this.num('min', -1e9);
      this.max = this.num('max', 1e9);
      this.digits = clamp(Math.round(this.num('digits', 7)), 1, 9);
      this.decimals = clamp(Math.round(this.num('decimals', 2)), 0, 8);
      const q = this.str('quantize', 'off');
      this.quantize = q === 'round' || q === '2' ? 'round' : q === 'truncate' || q === '1' ? 'truncate' : 'off';
      this.v = within(this.v, this.min, this.max);
    }
    shown(v) {
      if (this.quantize === 'off') return v;
      const k = Math.pow(10, this.decimals);
      return (this.quantize === 'round' ? Math.round(v * k) : Math.trunc(v * k + Math.sign(v) * 1e-6)) / k;
    }
    display() {
      const s = fmtG(this.shown(this.v), this.digits);
      return this.flag('zeros', false) && this.quantize !== 'off' ? this.shown(this.v).toFixed(this.decimals) : s;
    }
    fontSize() {
      let fs = Math.min(this.h * 0.62, 40);
      while (fs > 8 && textWidth(this.display(), fs) > this.w - 8) fs -= 1;
      return Math.max(8, fs);
    }
    // the power of ten of the digit under x
    powerAt(x) {
      let s = this.display();
      if (!s.includes('.')) s += '.';
      const fs = this.fontSize();
      let i = 0;
      for (; i < s.length; ++i) if (x < 4 + textWidth(s.slice(0, i + 1), fs)) break;
      i = Math.min(i, s.length - 1);
      const dot = s.indexOf('.');
      if (i === dot) i = Math.max(0, dot - 1);
      return i < dot ? dot - i - 1 : dot - i;
    }
    value() { return [this.v]; }
    apply(v) { if (typeof v[0] === 'number') this.v = within(v[0], this.min, this.max); }
    down(p) {
      if (this.input) return null;
      return { y: p.cy, from: p.cy, x: p.x, drag: false };
    }
    move(p, s) {
      if (!s.drag) {
        if (Math.abs(p.cy - s.from) <= 4) return;
        s.drag = true;
      }
      const scale = this.boxH / (this.el.getBoundingClientRect().height || this.boxH);
      s.acc = (s.acc || 0) + (s.y - p.cy) * scale;
      s.y = p.cy;
      const steps = Math.trunc(s.acc);
      if (!steps) return;
      s.acc -= steps;
      if (p.shift) {
        if (!this.locked) {
          this.locked = { power: this.powerAt(s.x) };
          const u = Math.pow(10, this.locked.power);
          this.v = Math.trunc(this.v / u + Math.sign(this.v) * 1e-6) * u;     // places to the right are zero
        }
        const u = Math.pow(10, this.locked.power);
        this.v = within(Math.round((this.v + steps * u) / u) * u, this.min, this.max);
      } else {
        this.v = within(this.v + steps, this.min, this.max);
      }
      this.emit([this.shown(this.v)]);
    }
    up(p, s) {
      this.locked = null;
      if (!s.drag) this.edit();
    }
    edit() {
      if (this.input) return;
      const input = document.createElement('input');
      input.type = 'text';
      input.inputMode = 'decimal';
      input.className = 'gr-numedit';
      input.value = this.display();
      const b = this.body(), c = this.colors();
      input.style.left = (100 * b.x) / this.boxW + '%';
      input.style.top = (100 * b.y) / this.boxH + '%';
      input.style.width = (100 * b.w) / this.boxW + '%';
      input.style.height = (100 * b.h) / this.boxH + '%';
      input.style.color = css(c.text);
      input.style.background = css(c.surface);
      input.style.borderColor = css(c.accent);
      input.style.fontSize = Math.max(16, (this.fontSize() * (this.el.getBoundingClientRect().width || this.boxW)) / this.boxW) + 'px';
      const close = (commit) => {
        if (!this.input) return;
        this.input = null;
        const v = Number(input.value.trim().replace(',', '.').replace(/\.$/, ''));
        input.remove();
        if (commit && input.value.trim() !== '' && isFinite(v)) {
          this.v = within(v, this.min, this.max);
          this.emit([this.shown(this.v)]);
        }
        this.redraw();
      };
      input.addEventListener('keydown', (e) => {
        if (e.key === 'Enter') close(true);
        else if (e.key === 'Escape') close(false);
        else if (e.key === 'ArrowUp' || e.key === 'ArrowDown') {
          e.preventDefault();
          const step = e.shiftKey ? this.num('bigstep', 10) : e.altKey ? this.num('smallstep', 0.1) : 1;
          this.v = within((Number(input.value) || 0) + (e.key === 'ArrowUp' ? step : -step), this.min, this.max);
          input.value = this.display();
          this.emit([this.shown(this.v)]);
        }
      });
      input.addEventListener('blur', () => close(true));
      this.input = input;
      this.el.appendChild(input);
      input.focus();
      input.select();
    }
    draw(pen, w, h, t) {
      pen.rect(0, 0, w, h, 2, css(t.border));
      pen.rect(1, 1, w - 2, h - 2, 2, css(t.surface));
      pen.text(this.display(), 4, h / 2, this.fontSize(), css(t.text));
    }
  }

  // ------------------------------------------------------------------ switch

  // tween of a drawing position toward its target, as the animations of the objects
  function ease(self, key, target) {
    if (self[key] === undefined || typeof requestAnimationFrame !== 'function') return (self[key] = target);
    const d = target - self[key];
    if (Math.abs(d) < 0.01) return (self[key] = target);
    self[key] += d * 0.32;
    requestAnimationFrame(() => self.redraw());
    return self[key];
  }

  class Switch extends Control {
    defaultSize() { return [40, 22]; }
    init() { this.v = 0; }
    configure() {
      this.states = clamp(Math.round(this.num('states', 2)), 2, 32);
      this.vert = this.isVertical(this.h > this.w);
      this.v = clamp(this.v, 0, this.states - 1);
    }
    value() { return [this.v]; }
    apply(v) { if (typeof v[0] === 'number') this.v = clamp(Math.trunc(v[0]), 0, this.states - 1); }
    frac(p) { return clamp(this.vert ? 1 - (p.y - 1) / (this.h - 2) : (p.x - 1) / (this.w - 2), 0, 1); }
    go(s) {
      if (s === this.v) return;
      this.v = s;
      this.emit([s], { immediate: true });
    }
    down(p) {
      if (this.states === 2) this.go(1 - this.v);
      else {
        let s = Math.round(this.frac(p) * (this.states - 1));
        if (s === this.v) s = (this.v + 1) % this.states;
        this.go(s);
      }
      return { x: p.x, y: p.y, drag: false };
    }
    move(p, s) {
      if (!s.drag && Math.hypot(p.x - s.x, p.y - s.y) < 4) return;
      s.drag = true;
      this.go(Math.round(this.frac(p) * (this.states - 1)));
    }
    draw(pen, w, h, t) {
      const x = 1, y = 1, tw = Math.max(10, w - 2), th = Math.max(10, h - 2);
      const pos = ease(this, 'visual', this.v / (this.states - 1));
      const style = this.str('style', 'slide'), on = this.v > 0;
      pen.rect(0, 0, w, h, 4, css(t.surface));
      if (this.states === 2 && (style === 'check' || style === 'led' || style === 'icon')) {
        const side = Math.min(tw, th), sx = x + (tw - side) / 2, sy = y + (th - side) / 2;
        const fill = css(on ? t.button : t.well), line = css(on ? t.button : t.border);
        if (style === 'check') {
          pen.rect(sx + 1, sy + 1, side - 2, side - 2, 4, fill, line, 1);
          if (on) pen.path('M' + (sx + side * 0.27) + ' ' + (sy + side * 0.52) + 'l' + side * 0.16 + ' ' + side * 0.16 + 'l' + side * 0.3 + ' ' + -side * 0.34, null, css(ink(t.button)), Math.max(1.4, side / 11));
        } else {
          if (on) pen.circle(sx + side / 2, sy + side / 2, side / 2, css(t.button, 0.3));
          pen.circle(sx + side / 2, sy + side / 2, side / 2 - 2, fill, line, 1);
        }
        return;
      }
      const r = Math.min(tw, th) / 2, track = lerp(t.well, t.button, pos);
      pen.rect(x, y, tw, th, r, css(track), css(t.border), 1);
      const at = (f) => (this.vert ? [x + r, y + th - r - (th - 2 * r) * f] : [x + r + (tw - 2 * r) * f, y + r]);
      if (this.states > 2)
        for (let i = 0; i < this.states; ++i) pen.circle(...at(i / (this.states - 1)), 1.5, css(t.textDim, 0.55));
      const [cx, cy] = at(pos), tr = r - Math.max(1.5, r * 0.12);
      pen.circle(cx, cy + 1, tr, 'rgba(0,0,0,0.18)');
      const a = t.textDim, b = ink(t.button);
      pen.circle(cx, cy, tr, css(Math.abs(luma(a) - luma(track)) >= Math.abs(luma(b) - luma(track)) ? a : b), css(t.border), 1);
    }
  }

  // ------------------------------------------------------------------ button

  const ICONS = {
    play: 'M6 4L20 12L6 20Z', stop: 'M5 5H19V19H5Z', pause: 'M6 4H10V20H6ZM14 4H18V20H14Z',
    power: 'M12 3V11M7 6A8 8 0 1 0 17 6', circle: 'M12 4A8 8 0 1 0 12.01 4Z', record: 'M12 4A8 8 0 1 0 12.01 4Z'
  };

  class Button extends Control {
    defaultSize() { return [64, 24]; }
    init() { this.v = 0; this.hasValue = false; }
    configure() {
      const m = this.str('mode', '');
      this.toggle = m ? m === 'toggle' || m === '1' : this.hasValue;
    }
    value() { return [this.v]; }
    apply(v) {
      if (typeof v[0] !== 'number') return;
      this.v = v[0] !== 0 ? 1 : 0;
      if (!this.str('mode', '')) { this.hasValue = true; this.toggle = true; }
    }
    down() {
      if (this.toggle) this.v = 1 - this.v;
      else this.v = 1;
      this.emit([this.v], { immediate: true });
      return {};
    }
    up() {
      if (this.toggle || this.held.size) return;
      this.v = 0;
      this.emit([0], { immediate: true });
    }
    draw(pen, w, h, t) {
      const style = this.str('style', 'solid'), active = !!this.v;
      const r = this.flag('pill', false) ? Math.min(w, h) / 2 : Math.min(this.num('radius', 4), Math.min(w, h) / 2);
      if (style !== 'solid') pen.rect(0, 0, w, h, r + 1, css(t.surface));
      const fill = active ? css(t.button) : style === 'solid' ? css(t.raised) : null;
      const line = active ? css(t.button) : style === 'ghost' ? null : css(style === 'outline' ? lerp(t.border, t.textDim, 0.5) : t.border);
      pen.rect(1, 1, w - 2, h - 2, r, fill, line, 1);
      const fg = css(active ? ink(t.button) : t.text);
      const text = this.str('text', ''), icon = this.str('icon', '');
      const fs = Math.min(h * 0.55, 10), size = clamp(Math.min(w, h) - 8, 10, 18);
      const d = ICONS[icon];
      const tw = text ? textWidth(text, fs) : 0;
      const total = (d ? size : 0) + (d && text ? 6 : 0) + tw;
      let x = (w - total) / 2;
      if (d) {
        const stroke = icon === 'power';
        const p = pen.path(d, stroke ? null : fg, stroke ? fg : null, 2);
        p.setAttribute('transform', 'translate(' + x + ' ' + (h - size) / 2 + ') scale(' + size / 24 + ')');
        x += size + 6;
      }
      if (text) pen.text(text, x, h / 2, fs, fg);
      else if (!d && icon) pen.text(icon, w / 2, h / 2, fs, fg, 'middle');
    }
  }

  // ------------------------------------------------------------------ radio and tab

  function itemsOf(c, fallback) {
    const v = c.props.items;
    return v && v.length ? v.map(String) : fallback;
  }
  function itemLabel(raw) {
    const m = /^lucide:([^:]*)(?::(.*))?$/.exec(raw);
    return m ? (m[2] !== undefined ? m[2] : m[1]) : raw;
  }

  class Choice extends Control {
    init() { this.v = 0; }
    configure() {
      this.items = itemsOf(this, ['A', 'B', 'C']);
    }
    value() { return [this.v]; }
    apply(v) {
      let i = v[0];
      if (typeof i === 'string') i = this.items.indexOf(i);
      // the index may arrive before the items do: it is only limited when drawn
      if (typeof i === 'number' && i >= 0) this.v = Math.trunc(i);
    }
    index() { return clamp(this.v, 0, this.items.length - 1); }
    go(i) {
      if (i < 0 || i >= this.items.length || i === this.v) return;
      this.v = i;
      this.emit([i], { immediate: true });
    }
  }

  class Radio extends Choice {
    defaultSize() { return [120, 20]; }
    configure() {
      super.configure();
      this.vert = this.isVertical(this.h > 20 && this.h > this.w);
    }
    places() {
      const w = this.w, h = this.h;
      if (this.vert) {
        const rh = h / this.items.length;
        return this.items.map((s, i) => ({ x: 2, y: rh * (i + 0.5), w: w - 4, half: rh / 2 }));
      }
      const widths = this.items.map((s) => 18 + textWidth(itemLabel(s), 9));
      const total = widths.reduce((a, b) => a + b, 0) + 12 * (this.items.length - 1) + 4;
      const extra = this.items.length > 1 ? Math.max(0, w - total) / (this.items.length - 1) : 0;
      let x = 2;
      return widths.map((iw) => {
        const r = { x, y: h / 2, w: iw, half: h };
        x += iw + 12 + extra;
        return r;
      });
    }
    down(p) {
      const i = this.places().findIndex((r) => p.x >= r.x - 2 && p.x <= r.x + r.w + 2 && Math.abs(p.y - r.y) <= r.half);
      if (i >= 0) this.go(i);
      return null;
    }
    draw(pen, w, h, t) {
      pen.rect(0, 0, w, h, 5, css(t.surface));
      this.places().forEach((r, i) => {
        const on = i === this.index(), cx = r.x + 7;
        pen.circle(cx, r.y, 6, css(t.well), css(on ? t.button : t.border), on ? 1.6 : 1);
        if (on) pen.circle(cx, r.y, 3.1, css(t.button));
        pen.text(itemLabel(this.items[i]), r.x + 18, r.y, 9, css(t.text));
      });
    }
  }

  class Tab extends Choice {
    defaultSize() { return [144, 26]; }
    at(x) { return Math.floor((x - 2) / Math.max(1, (this.w - 4) / this.items.length)); }
    down(p) {
      this.go(clamp(this.at(p.x), 0, this.items.length - 1));
      return {};
    }
    move(p) { this.go(this.at(p.x)); }
    draw(pen, w, h, t) {
      const n = this.items.length, seg = (w - 4) / n, sel = this.index();
      pen.rect(0.5, 0.5, w - 1, h - 1, 5, css(t.well), css(t.border), 1);
      for (let i = 1; i < n; ++i)
        if (i !== sel && i - 1 !== sel) pen.line(2 + i * seg, 5, 2 + i * seg, h - 5, css(t.grid), 1);
      const x = 2 + ease(this, 'visual', sel) * seg;
      pen.rect(x, 3, seg, h - 4, 4, 'rgba(0,0,0,0.12)');
      pen.rect(x, 2, seg, h - 4, 4, css(t.button));
      const fs = Math.min(h * 0.5, 9.5);
      this.items.forEach((s, i) => pen.text(itemLabel(s), 2 + (i + 0.5) * seg, h / 2, fs, css(i === sel ? ink(t.button) : t.textDim), 'middle'));
    }
  }

  // ------------------------------------------------------------------ dropdown menu

  class DDMenu extends Choice {
    defaultSize() { return [140, 22]; }
    init() { this.v = 0; this.popup = null; this.disabled = new Map(); this.checks = new Map(); }
    configure() {
      this.items = itemsOf(this, []);
      this.close();
    }
    parse(raw, i) {
      if (raw === '---' || raw === '<separator>') return { separator: true, label: '' };
      let label = raw, enabled = true;
      if (label.length >= 2 && label[0] === '(' && label.endsWith(')')) { enabled = false; label = label.slice(1, -1); }
      if (this.disabled.has(i)) enabled = !this.disabled.get(i);
      return { label: itemLabel(label), enabled, checked: !!this.checks.get(i) };
    }
    field(name, values) {
      const i = values[0];
      if (name === 'enableitem') this.disabled.set(i, values.length > 1 && !values[1]);
      else if (name === 'checkitem') this.checks.set(i, values.length < 2 || values[1] !== 0);
      else super.field(name, values);
    }
    apply(v) {
      let i = v[0];
      if (typeof i === 'string') i = this.items.indexOf(i);
      if (typeof i === 'number') this.v = Math.trunc(i);
      this.close();
    }
    down() { return {}; }
    up(p) {
      if (p.x >= 0 && p.y >= 0 && p.x <= this.w && p.y <= this.h) {
        if (this.popup) this.close();
        else this.open();
      }
    }
    open() {
      if (!this.items.length) return;
      const t = this.colors();
      const list = document.createElement('div');
      list.className = 'gr-popup';
      list.style.background = css(t.well);
      list.style.color = css(t.text);
      list.style.borderColor = css(t.border);
      this.items.forEach((raw, i) => {
        const it = this.parse(raw, i);
        const row = document.createElement(it.separator ? 'hr' : 'button');
        if (!it.separator) {
          row.type = 'button';
          row.textContent = (it.checked ? '✓ ' : '') + it.label;
          row.disabled = !it.enabled;
          if (i === this.v) row.style.color = css(t.accent);
          row.addEventListener('click', () => {
            this.v = i;
            this.close();
            this.emit([i], { immediate: true });
          });
        }
        list.appendChild(row);
      });
      document.body.appendChild(list);
      const r = this.el.getBoundingClientRect();
      const width = Math.max(r.width, 140);
      list.style.minWidth = width + 'px';
      list.style.left = clamp(r.left, 4, Math.max(4, window.innerWidth - list.offsetWidth - 4)) + 'px';
      const below = window.innerHeight - r.bottom - 8, above = r.top - 8;
      if (below >= Math.min(list.scrollHeight, 180) || below >= above) {
        list.style.top = r.bottom + 2 + 'px';
        list.style.maxHeight = below + 'px';
      } else {
        list.style.bottom = window.innerHeight - r.top + 2 + 'px';
        list.style.maxHeight = above + 'px';
      }
      this.popup = list;
      this.outside = (e) => { if (!list.contains(e.target) && !this.el.contains(e.target)) this.close(); };
      document.addEventListener('pointerdown', this.outside, true);
      this.redraw();
    }
    close() {
      if (!this.popup) return;
      this.popup.remove();
      this.popup = null;
      document.removeEventListener('pointerdown', this.outside, true);
      this.redraw();
    }
    destroy() { this.close(); super.destroy(); }
    draw(pen, w, h, t) {
      const open = !!this.popup;
      pen.rect(0, 0, w, h, 4, css(open ? lerp(t.surface, t.text, 0.06) : t.surface));
      pen.rect(0.5, 0.5, w - 1, h - 1, 4, null, css(open ? t.accent : t.border), 1);
      const raw = this.items[this.v];
      const fs = clamp(h * 0.55, 8, 48);
      if (raw !== undefined) {
        let s = this.parse(raw, this.v).label;
        const room = w - 16 - h * 0.6;
        if (textWidth(s, fs) > room) {
          while (s && textWidth(s + '...', fs) > room) s = s.slice(0, -1);
          s += '...';
        }
        pen.text(s, 8, h / 2, fs, css(t.text));
      } else if (this.str('placeholder', '')) pen.text(this.str('placeholder', ''), 8, h / 2, fs, css(t.textDim));
      const s = h * 0.22, cx = w - 8 - s, cy = h / 2, d = open ? -1 : 1;
      pen.path('M' + (cx - s) + ' ' + (cy - (s / 2) * d) + 'l' + s + ' ' + s * d + 'l' + s + ' ' + -s * d, null, css(open ? t.accent : t.text), 1.6);
    }
  }

  // ------------------------------------------------------------------ multislider

  class MultiSlider extends Control {
    defaultSize() { return [320, 150]; }
    init() { this.values = null; this.tool = null; this.hover = -1; }
    configure() {
      this.min = this.num('min', 0);
      this.max = this.num('max', 1);
      this.step = Math.max(0, this.num('step', 0));
      this.horizontal = !this.isVertical(true);
      this.style = this.str('style', 'bar');
      if (this.tool === null) this.tool = this.str('tool', 'draw');
      const n = Math.round(this.num('bars', this.values ? this.values.length : 16));
      this.setCount(clamp(n, 1, 4096));
    }
    origin() { return within(this.num('origin', 0), this.min, this.max); }
    snap(v) {
      v = within(isFinite(v) ? v : this.origin(), this.min, this.max);
      if (this.step > 0) v = within(this.min + Math.round((v - this.min) / this.step) * this.step, this.min, this.max);
      return v;
    }
    setCount(n) {
      if (!this.values) this.values = [];
      while (this.values.length < n) this.values.push(this.origin());
      this.values.length = n;
    }
    norm(v) { return this.max === this.min ? 0 : clamp((v - this.min) / (this.max - this.min), 0, 1); }
    value() { return this.values.slice(); }
    apply(v) {
      const list = v.filter((x) => typeof x === 'number');
      if (!list.length) return;
      this.values = list;
      if (this.props.bars) this.props.bars = [list.length];
    }
    field(name, values) {
      const i = Number(name);
      if (Number.isInteger(i) && name !== '') {
        if (i >= 0 && i < this.values.length && typeof values[0] === 'number') this.values[i] = values[0];
        this.redraw();
      } else super.field(name, values);
    }
    layout() {
      const w = this.w, h = this.h;
      const header = this.flag('header', true) && h >= 70 ? 17 : 0;
      const tool = this.flag('toolbar', true) && h >= 100 && w >= 110 ? 20 : 0;
      const py = header ? header + 4 : 4, bottom = tool ? h - tool - 4 : h - 4;
      return { w, h, header, tool, toolY: h - tool - 1, px: 4, py, pw: Math.max(4, w - 8), ph: Math.max(4, bottom - py) };
    }
    tools(L) {
      const list = [];
      let x = 6;
      for (const name of ['draw', 'ramp', 'smooth']) {
        const w = textWidth(name, 8) + 10;
        if (x + w > L.w - 4) break;
        list.push({ name, x, w });
        x += w + 2;
      }
      let r = L.w - 6;
      for (const name of ['reset', 'sort', 'random']) {
        const w = textWidth(name, 8) + 8;
        if (r - w < x + 6) break;
        r -= w;
        list.push({ name, x: r, w });
      }
      return list;
    }
    indexAt(L, p) {
      const t = this.horizontal ? (p.y - L.py) / L.ph : (p.x - L.px) / L.pw;
      return clamp(Math.floor(t * this.values.length), 0, this.values.length - 1);
    }
    pad(L) { return this.style === 'bar' ? 0 : Math.min(0.2, 4 / (this.horizontal ? L.pw : L.ph)); }
    valueAt(L, p) {
      const t = this.horizontal ? (p.x - L.px) / L.pw : 1 - (p.y - L.py) / L.ph;
      const pad = this.pad(L);
      return this.snap(this.min + clamp((t - pad) / (1 - 2 * pad), 0, 1) * (this.max - this.min));
    }
    line(i0, a, i1, b) {
      for (let i = Math.min(i0, i1); i <= Math.max(i0, i1); ++i)
        this.values[i] = this.snap(a + (i1 === i0 ? 1 : (i - i0) / (i1 - i0)) * (b - a));
    }
    smooth(from, to) {
      const src = this.values.slice(), n = src.length;
      for (let i = Math.max(0, from); i <= Math.min(n - 1, to); ++i)
        this.values[i] = this.snap(0.25 * src[Math.max(0, i - 1)] + 0.5 * src[i] + 0.25 * src[Math.min(n - 1, i + 1)]);
    }
    press(name) {
      if (name === 'draw' || name === 'ramp' || name === 'smooth') { this.tool = name; this.redraw(); return; }
      const v = this.values;
      if (name === 'random') this.values = v.map(() => this.snap(this.min + Math.random() * (this.max - this.min)));
      else if (name === 'sort') {
        const sorted = v.every((x, i) => !i || v[i - 1] <= x);
        this.values = sorted ? v.slice().reverse() : v.slice().sort((a, b) => a - b);
      } else this.values = v.map(() => this.origin());
      this.emit(this.values.slice());
    }
    down(p) {
      const L = this.layout();
      if (L.tool && p.y >= L.toolY) {
        const hit = this.tools(L).find((s) => p.x >= s.x - 1 && p.x <= s.x + s.w + 1);
        if (hit) this.press(hit.name);
        return null;
      }
      if (L.header && p.y <= L.header) return null;
      const i = this.indexAt(L, p);
      this.hover = i;
      if (this.isDouble(p)) {
        this.values[i] = this.snap(this.origin());
        this.emit(this.values.slice());
        return null;
      }
      const v = this.valueAt(L, p);
      const s = { tool: p.shift ? 'ramp' : p.alt ? 'smooth' : this.tool, anchor: i, av: v, last: i, lv: v, snapshot: this.values.slice() };
      if (s.tool === 'smooth') this.smooth(i - 1, i + 1);
      else this.values[i] = v;
      this.emit(this.values.slice());
      return s;
    }
    move(p, s) {
      const L = this.layout(), i = this.indexAt(L, p), v = this.valueAt(L, p);
      const last = Math.min(s.last, this.values.length - 1);
      if (s.tool === 'draw') this.line(last, s.lv, i, v);
      else if (s.tool === 'ramp') {
        if (s.snapshot.length === this.values.length) this.values = s.snapshot.slice();
        this.line(Math.min(s.anchor, this.values.length - 1), s.av, i, v);
      } else this.smooth(Math.min(last, i) - 1, Math.max(last, i) + 1);
      s.last = i; s.lv = v;
      this.hover = i;
      this.emit(this.values.slice());
    }
    up() { this.hover = -1; }
    draw(pen, w, h, t) {
      const L = this.layout(), n = this.values.length, pad = this.pad(L), horizontal = this.horizontal;
      const bar = t.graph, hl = t.led;
      // index position a (0..1) and value position v (0..1) to the screen
      const at = (a, v) => {
        v = pad + v * (1 - 2 * pad);
        return horizontal ? [L.px + v * L.pw, L.py + a * L.ph] : [L.px + a * L.pw, L.py + (1 - v) * L.ph];
      };
      pen.rect(0, 0, w, h, 6, css(t.well));
      pen.rect(0.5, 0.5, w - 1, h - 1, 6, null, css(t.border), 1);
      const grid = clamp(Math.round(this.num('grid', 3)), 0, 100);
      for (let i = 1; i <= grid; ++i) pen.line(...at(0, i / (grid + 1)), ...at(1, i / (grid + 1)), css(t.grid, 0.45), 1);
      const zero = this.norm(this.origin());
      const along = horizontal ? L.ph : L.pw, slot = along / n;
      const inset = slot >= this.num('gap', 1) + 2 ? this.num('gap', 1) / along : 0;
      if (this.style === 'bar') {
        let body = '', caps = '';
        const rect = (a, b, v0, v1) => {
          const lo = Math.min(v0, v1), hi = Math.max(v0, v1);
          return horizontal
            ? 'M' + (L.px + lo * L.pw) + ' ' + (L.py + a * L.ph) + 'h' + (hi - lo) * L.pw + 'v' + Math.max(0.3, (b - a) * L.ph) + 'h' + -(hi - lo) * L.pw + 'z'
            : 'M' + (L.px + a * L.pw) + ' ' + (L.py + (1 - hi) * L.ph) + 'h' + Math.max(0.3, (b - a) * L.pw) + 'v' + (hi - lo) * L.ph + 'h' + -Math.max(0.3, (b - a) * L.pw) + 'z';
        };
        const cap = 2 / (horizontal ? L.pw : L.ph);
        this.values.forEach((value, i) => {
          const a = i / n + inset / 2, b = (i + 1) / n - inset / 2, v = this.norm(value);
          body += rect(a, b, zero, v);
          caps += v >= zero ? rect(a, b, Math.max(0, v - cap), Math.max(v, cap)) : rect(a, b, v, v + cap);
        });
        pen.path(body, css(lerp(t.well, bar, 0.5)));
        pen.path(caps, css(bar));
      } else {
        let d = '';
        this.values.forEach((value, i) => {
          const v = this.norm(value);
          if (this.style === 'step') d += (i ? 'L' : 'M') + at(i / n, v).join(' ') + 'L' + at((i + 1) / n, v).join(' ');
          else d += (i ? 'L' : 'M') + at((i + 0.5) / n, v).join(' ');
        });
        if (this.style !== 'point') pen.path(d, null, css(bar), 1.6);
        else this.values.forEach((value, i) => pen.circle(...at((i + 0.5) / n, this.norm(value)), clamp(slot * 0.3, 1.5, 4), css(bar)));
      }
      if (zero > 0.001 && zero < 0.999) pen.line(...at(0, zero), ...at(1, zero), css(t.textDim, 0.45), 1);
      if (L.header) {
        pen.rect(1, 1, w - 2, L.header - 1, 5, css(t.surface));
        const right = this.hover >= 0 && this.hover < n
          ? '#' + this.hover + '  ' + fmtG(this.values[this.hover], 4)
          : fmtG(this.min, 4) + ' .. ' + fmtG(this.max, 4);
        const title = this.str('title', 'gr.multislider') + ' [' + n + ']';
        const rw = textWidth(right, 8);
        if (textWidth(title, 8.5) + rw + 30 <= w) pen.text(title, 8, L.header / 2, 8.5, css(t.text));
        pen.text(right, w - 8, L.header / 2, 8, css(this.hover >= 0 ? hl : t.textDim), 'end');
      }
      if (L.tool) {
        pen.rect(1, L.toolY, w - 2, L.tool, 5, css(t.surface));
        const cy = L.toolY + L.tool / 2;
        for (const s of this.tools(L)) {
          const active = s.name === this.tool;
          if (active) pen.rect(s.x, L.toolY + 3, s.w, L.tool - 6, 3, css(t.play, 0.22));
          pen.text(s.name, s.x + s.w / 2, cy, 8, css(active ? t.play : t.textDim), 'middle');
        }
      }
    }
  }

  // ------------------------------------------------------------------ gain faders

  class Gain extends Control {
    defaultSize() { return [this.props.faders ? 34 + 22 * Math.max(1, this.num('faders', 1)) : 56, 140]; }
    init() { this.values = []; }
    configure() {
      this.vert = this.isVertical(this.h >= this.w);
      this.m = this.mode('db');
      const a = this.num('min', this.m === 'db' ? -60 : 0), b = this.num('max', this.m === 'db' ? 12 : 1);
      this.min = Math.min(a, b); this.max = Math.max(a, b);
      this.curve = gainCurve(this.m, this.min, this.max);
      this.grow(clamp(Math.round(this.num('faders', Math.max(1, this.values.length))), 1, 64));
      this.values = this.values.map((x) => within(x, this.min, this.max));
    }
    grow(n) {
      while (this.values.length < n) this.values.push(within(this.m === 'db' ? 0 : this.min, this.min, this.max));
    }
    value() { return this.values.slice(); }
    apply(v) {
      if (v.length >= 2 && typeof v[0] === 'number' && typeof v[1] === 'number') {
        const i = Math.trunc(v[0]);
        if (i < 0 || i >= 64) return;
        this.grow(i + 1);
        this.values[i] = within(v[1], this.min, this.max);
      } else if (typeof v[0] === 'number') {
        this.values = this.values.map(() => within(v[0], this.min, this.max));
      }
    }
    field(name, values) {
      if (/^\d+$/.test(name)) { this.set([Number(name), values[0]]); this.redraw(); }
      else super.field(name, values);
    }
    geometry() {
      const w = this.w, h = this.h, n = this.values.length;
      const show = this.str('showval', 'ruler');
      const ruler = show === 'off' || show === '0' ? 0 : this.vert ? 28 : 14;
      const val = show === 'val' || show === '2';
      const row = this.vert && val ? 14 : 0, col = !this.vert && val ? 28 : 0;
      const area = Math.max(n * 14, (this.vert ? w : h) - ruler);
      const lane = Math.max(14, area / n);
      const cross = Math.max(8, lane - 2);
      const hs = clamp(cross * 0.45, 8, Math.max(8, (this.vert ? h : w) * 0.45));
      const t0 = hs / 2, t1 = Math.max(t0 + 1, (this.vert ? h - row : w - col) - hs / 2);
      return { w, h, n, ruler, val, row, col, area, lane, cross, hs, t0, t1, travel: t1 - t0 };
    }
    along(p, g) { return this.vert ? g.t1 - p.y : p.x - g.t0; }
    scrollable() { return !this.vert; }
    change(i) {
      this.emit(this.values.length === 1 ? [this.values[0]] : [i, this.values[i]], { key: i });
    }
    down(p) {
      const g = this.geometry(), c = this.vert ? p.x : p.y;
      if (c >= g.area) return null;
      const i = clamp(Math.floor((c - 2) / g.lane), 0, g.n - 1);
      if (this.isDouble(p)) {
        this.values[i] = this.m === 'db' ? within(0, this.min, this.max) : this.max;
        this.change(i);
        return { i, jumped: true };
      }
      const along = this.along(p, g);
      const s = { i, last: along, pos: this.curve.toPos(this.values[i]) };
      if (!p.shift) {
        s.pos = clamp(along / g.travel, 0, 1);
        this.values[i] = this.curve.toValue(s.pos);
        this.change(i);
      }
      return s;
    }
    move(p, s) {
      if (s.jumped) return;
      const g = this.geometry(), along = this.along(p, g);
      if (p.shift) relative(s, p, along, g.travel);
      else { s.pos = clamp(along / g.travel, 0, 1); s.last = along; }
      this.values[s.i] = this.curve.toValue(s.pos);
      this.change(s.i);
    }
    text(v, ruler) {
      if (this.m === 'db') {
        if (!ruler && v <= this.min + 0.0001) return '-inf';
        if (Math.abs(v) < 0.5) return '0';
        return (v > 0 ? '+' : '') + v.toFixed(0);
      }
      return fmtG(v, 3);
    }
    draw(pen, w, h, t) {
      const g = this.geometry(), slot = css(t.well), handle = css(t.slider);
      pen.rect(0, 0, w, h, 4, css(t.surface));
      for (let i = 0; i < g.n; ++i) {
        const start = 2 + i * g.lane, pos = this.curve.toPos(this.values[i]);
        const usable = Math.max(8, g.lane - 2), off = start + Math.max(1, (usable - g.hs) / 2);
        const len = Math.max(1, usable - 4);
        if (this.vert) {
          const y = g.t0 + g.travel * (1 - pos);
          pen.rect(off, g.t0, g.hs, g.travel, g.hs / 2, slot);
          pen.rect(off, y, g.hs, g.t1 - y, g.hs / 2, css(t.slider, 0.55));
          pen.rect(start + 2, y - g.hs / 2, len, g.hs, 2, handle);
          const lw = Math.min(12, len / 2);
          pen.rect(start + 2 + len / 2 - lw / 2, y - 0.5, lw, 1, 0, css(t.surface, 0.8));
        } else {
          const x = g.t0 + g.travel * pos;
          pen.rect(g.t0, off, g.travel, g.hs, g.hs / 2, slot);
          pen.rect(g.t0, off, x - g.t0, g.hs, g.hs / 2, css(t.slider, 0.55));
          pen.rect(x - g.hs / 2, start + 2, g.hs, len, 2, handle);
          const lw = Math.min(8, g.hs * 0.7);
          pen.rect(x - lw / 2, start + 2 + len / 2 - 0.5, lw, 1, 0, css(t.surface, 0.8));
        }
        if (g.val) {
          const s = this.text(this.values[i], false), fs = g.n > 8 ? 6 : 7;
          if (this.vert) pen.text(s, g.n === 1 ? w - 24 : start + g.lane / 2, h - 8, fs, css(t.text), g.n === 1 ? 'start' : 'middle');
          else pen.text(s, w - 25, start + g.lane / 2, fs, css(t.text));
        }
      }
      if (this.curve.db) {
        const z = this.curve.toPos(0);
        if (this.vert) pen.line(1, g.t0 + g.travel * (1 - z), g.area - 1, g.t0 + g.travel * (1 - z), css(t.textDim), 1);
        else pen.line(g.t0 + g.travel * z, 1, g.t0 + g.travel * z, g.area - 1, css(t.textDim), 1);
      }
      if (!g.ruler) return;
      const ticks = this.m === 'db'
        ? [-60, -48, -36, -24, -12, 0, 6, 12].filter((d) => d >= this.min - 0.01 && d <= this.max + 0.01)
        : [0, 1, 2, 3, 4].map((k) => this.min + ((this.max - this.min) * k) / 4);
      let lastY = -1e9, lastX = -1e9;
      for (const v of ticks) {
        const s = this.text(v, true), pos = this.curve.toPos(v), c = css(t.text, v === 0 ? 0.9 : 0.65);
        if (this.vert) {
          const y = g.t0 + g.travel * (1 - pos);
          if (Math.abs(y - lastY) < 8.5) continue;
          lastY = y;
          pen.line(g.area - 3, y, g.area + 1, y, c, 1);
          pen.text(s, g.area + 4, y, 6.5, c);
        } else {
          const tw = textWidth(s, 6.5), x = g.t0 + g.travel * pos;
          const left = clamp(x - tw / 2, 1, Math.max(1, w - tw - 1));
          if (left < lastX + 4) continue;
          lastX = left + tw;
          pen.line(x, g.area - 3, x, g.area + 1, c, 1);
          pen.text(s, left, g.area + 7, 6.5, c);
        }
      }
    }
  }

  // ------------------------------------------------------------------ anything else

  class Placeholder extends Control {
    init() { this.v = []; }
    apply(v) { this.v = v; }
    draw(pen, w, h, t) {
      const r = pen.rect(0.5, 0.5, w - 1, h - 1, 4, css(t.surface), css(t.border), 1);
      if (r) r.setAttribute('stroke-dasharray', '4 3');
      const fs = clamp(Math.min(h * 0.4, (w - 6) / Math.max(4, this.cls.length) * 1.6), 6, 10);
      pen.text('gr.' + this.cls, w / 2, h / 2, fs, css(t.textDim), 'middle');
    }
  }

  const CLASSES = {
    slider: Slider, rslider: RSlider, knob: Knob, numbox: NumBox, switch: Switch, button: Button,
    radio: Radio, tab: Tab, ddmenu: DDMenu, multislider: MultiSlider, 'gain~': Gain, 'g~': Gain
  };

  function create(cls, opts) {
    const name = String(cls);
    const C = Object.prototype.hasOwnProperty.call(CLASSES, name) ? CLASSES[name] : Placeholder;
    return new C(name, opts);
  }

  // ------------------------------------------------------------------ connection

  // at most one message per key every `interval` ms, and the last value always goes out
  class Throttle {
    constructor(send, interval, clock) {
      this.send = send;
      this.interval = interval;
      this.clock = clock || { now: () => Date.now(), set: (f, ms) => setTimeout(f, ms), clear: (id) => clearTimeout(id) };
      this.slots = new Map();
    }
    push(key, message, immediate) {
      let s = this.slots.get(key);
      if (!s) this.slots.set(key, (s = { last: -Infinity, timer: null, message: null }));
      const wait = s.last + this.interval - this.clock.now();
      if (immediate || (wait <= 0 && s.timer === null)) {
        if (s.timer !== null) this.clock.clear(s.timer);
        s.timer = null;
        s.message = null;
        s.last = this.clock.now();
        this.send(message);
        return;
      }
      s.message = message;
      if (s.timer === null)
        s.timer = this.clock.set(() => {
          s.timer = null;
          const m = s.message;
          s.message = null;
          if (m === null) return;
          s.last = this.clock.now();
          this.send(m);
        }, wait);
    }
    clear() {
      for (const s of this.slots.values()) if (s.timer !== null) this.clock.clear(s.timer);
      this.slots.clear();
    }
  }

  function defaultUrl() {
    const loc = global.location;
    const host = (loc && loc.host) || '127.0.0.1:8080';
    const token = loc && new URLSearchParams(loc.search).get('token');
    return (loc && loc.protocol === 'https:' ? 'wss://' : 'ws://') + host + '/ws' + (token ? '?token=' + encodeURIComponent(token) : '');
  }

  function parseFrame(text) {
    let m;
    try { m = JSON.parse(text); } catch (e) { return null; }
    if (!m || typeof m.a !== 'string' || m.a[0] !== '/') return null;
    const v = Array.isArray(m.v) ? m.v.filter((x) => typeof x === 'number' || typeof x === 'string') : [];
    return { a: m.a, v };
  }

  // reconnects with growing pauses (0.5 s up to 8 s)
  function connect(options) {
    const o = options || {};
    const url = o.url || defaultUrl();
    const WS = o.WebSocket || global.WebSocket;
    const messages = o.onMessage ? [o.onMessage] : [];
    const states = o.onStatus ? [o.onStatus] : [];
    let ws = null, delay = 500, timer = null, closed = false;
    const status = (s) => states.forEach((f) => f(s));
    const raw = (m) => { if (ws && ws.readyState === 1) ws.send(JSON.stringify(m)); };
    const throttle = new Throttle(raw, o.interval || 30);

    function open() {
      timer = null;
      status('connecting');
      ws = new WS(url);
      ws.onopen = () => { delay = 500; status('open'); };
      ws.onmessage = (e) => {
        const m = parseFrame(e.data);
        if (m) messages.forEach((f) => f(m.a, m.v));
      };
      ws.onclose = () => {
        ws = null;
        throttle.clear();           // the state is read again after reconnecting
        status('closed');
        if (closed) return;
        timer = setTimeout(open, delay);
        delay = Math.min(delay * 2, 8000);
      };
      ws.onerror = () => {};
    }
    open();

    return {
      url,
      // info: {key} separates streams of one address (faders of gain~), {immediate} skips the throttle
      send(address, values, info) {
        const i = info || {};
        const key = i.key === undefined ? address : address + '#' + i.key;
        // Pd numbers are 32-bit floats: more digits only make long lists longer (gr.net.server limits a message)
        const v = values.map((x) => (typeof x === 'number' ? Number(x.toPrecision(7)) : x));
        throttle.push(key, { a: address, v }, i.immediate);
      },
      request(address) { raw({ a: address, v: [] }); },
      onMessage(f) { messages.push(f); },
      onStatus(f) { states.push(f); },
      retry() {
        if (ws || closed || timer === null) return;
        clearTimeout(timer);
        delay = 500;
        open();
      },
      close() { closed = true; if (timer !== null) clearTimeout(timer); throttle.clear(); if (ws) ws.close(); }
    };
  }

  // ------------------------------------------------------------------ the patch as the server lists it

  const LIST = /^(.*)\/list\/(begin|item|prop|end)$/;

  /**
   * Turns the incoming messages into panels. view: create(prefix, item) -> control, remove(prefix, address,
   * control), panel(prefix, map of address -> {item, control}).
   */
  class Model {
    constructor(view) {
      this.view = view;
      this.panels = new Map();      // prefix -> Map(address -> {item, control})
      this.index = new Map();       // address -> control
      this.building = new Map();    // prefix -> Map(address -> item)
    }
    handle(address, v) {
      const m = LIST.exec(address);
      if (m) { this.list(m[1], m[2], v); return; }
      const c = this.index.get(address);
      if (c) { c.set(v); return; }
      const cut = address.lastIndexOf('/');
      const owner = this.index.get(address.slice(0, cut));
      if (owner) owner.field(address.slice(cut + 1), v);
    }
    list(prefix, what, v) {
      if (what === 'begin') { this.building.set(prefix, new Map()); return; }
      const items = this.building.get(prefix);
      if (what === 'item' && items) {
        if (v.length < 6) return;
        const n = (x, d) => (typeof x === 'number' && isFinite(x) ? x : d);
        items.set(String(v[0]), {
          address: String(v[0]), cls: String(v[1]).replace(/^gr\./, ''), x: n(v[2], 0), y: n(v[3], 0),
          w: Math.max(0, n(v[4], 0)), h: Math.max(0, n(v[5], 0)), label: v.slice(6).join(' '), props: Object.create(null)
        });
      } else if (what === 'prop' && v.length >= 2) {
        const item = items && items.get(String(v[0]));
        if (item) item.props[String(v[1])] = v.slice(2);
        else if (this.index.get(String(v[0]))) this.index.get(String(v[0])).setProp(String(v[1]), v.slice(2));
      } else if (what === 'end' && items) {
        this.building.delete(prefix);
        this.commit(prefix, items);
      }
    }
    // the controls that stay are kept, so that a list asked by another client does not interrupt a drag
    commit(prefix, items) {
      const old = this.panels.get(prefix) || new Map();
      const panel = new Map();
      for (const [address, item] of items) {
        const before = old.get(address);
        let control;
        if (before && before.item.cls === item.cls) {
          control = before.control;
          for (const k in item.props)
            if (JSON.stringify(before.item.props[k]) !== JSON.stringify(item.props[k])) control.setProp(k, item.props[k]);
          if (before.item.label !== item.label) control.setLabel(item.label);
          control.resize(item.w || control.boxW, item.h || control.boxH);
          old.delete(address);
        } else control = this.view.create(prefix, item);
        panel.set(address, { item, control });
        this.index.set(address, control);
      }
      for (const [address, gone] of old) {
        if (this.index.get(address) === gone.control) this.index.delete(address);
        this.view.remove(prefix, address, gone.control);
      }
      if (panel.size) this.panels.set(prefix, panel);
      else this.panels.delete(prefix);
      this.view.panel(prefix, panel);
    }
    clear() {
      for (const prefix of Array.from(this.panels.keys())) this.commit(prefix, new Map());
      this.building.clear();
    }
  }

  // ------------------------------------------------------------------ the whole page

  function app(root, options) {
    const o = options || {};
    const el = (tag, cls, text) => {
      const e = document.createElement(tag);
      if (cls) e.className = cls;
      if (text !== undefined) e.textContent = text;
      return e;
    };
    const params = new URLSearchParams(global.location ? global.location.search : '');
    let layout = o.layout || params.get('layout') || 'auto';

    const bar = el('header', 'gr-bar');
    const lamp = el('span', 'gr-lamp');
    const state = el('span', 'gr-state', 'connecting');
    const sync = el('button', null, 'sync');
    const rescan = el('button', null, 'rescan');
    const view = el('button', null, 'layout: ' + layout);
    sync.type = rescan.type = view.type = 'button';
    bar.append(el('strong', null, 'gramsci'), lamp, state, sync, rescan, view);
    const main = el('main');
    const empty = el('p', 'gr-empty', 'Waiting for the patch...');
    main.appendChild(empty);
    root.append(bar, main);

    const link = connect(o);
    const sections = new Map();     // prefix -> {el, map}

    function stacked() { return layout === 'stacked' || (layout === 'auto' && main.clientWidth < 600); }

    // positions of the patch scaled to the width of the window, or one below the other on narrow screens
    function arrange(sec) {
      const narrow = stacked();
      const groups = new Map();
      for (const [address, e] of sec.map) {
        // objects of subpatches have coordinates of their own canvas
        const rest = address.startsWith(sec.prefix + '/') ? address.slice(sec.prefix.length + 1) : '';
        const sub = rest.split('/').slice(0, -1).join('/');
        if (!groups.has(sub)) groups.set(sub, []);
        groups.get(sub).push(e);
      }
      const avail = Math.max(100, main.clientWidth - 24);
      for (const [sub, box] of sec.groups) if (!groups.has(sub)) { box.remove(); sec.groups.delete(sub); }
      for (const sub of Array.from(groups.keys()).sort()) {
        let box = sec.groups.get(sub);
        if (!box) {
          box = el('div', 'gr-group');
          if (sub) box.appendChild(el('h3', null, sub));
          box.appendChild(el('div', 'gr-canvas'));
          sec.groups.set(sub, box);
          sec.el.appendChild(box);
        }
        const canvas = box.lastChild;
        const list = groups.get(sub).sort((a, b) => a.item.y - b.item.y || a.item.x - b.item.x);
        canvas.classList.toggle('gr-stacked', narrow);
        canvas.classList.toggle('gr-patch', !narrow);
        const size = (e) => [e.control.boxW, e.control.boxH];
        if (narrow) {
          canvas.style.width = canvas.style.height = '';
          for (const e of list) {
            const [w, h] = size(e);
            const s = Math.min(avail / w, 2.5, Math.max(1, 320 / h));
            const st = e.control.el.style;
            st.left = st.top = '';
            st.width = w * s + 'px';
            st.height = h * s + 'px';
            if (e.control.el.parentNode !== canvas) canvas.appendChild(e.control.el);
          }
          // order of reading; moving an element would drop the pointer it holds
          const busy = list.some((e) => e.control.held.size);
          if (!busy) list.forEach((e, i) => { if (canvas.children[i] !== e.control.el) canvas.insertBefore(e.control.el, canvas.children[i] || null); });
        } else {
          const x0 = Math.min(...list.map((e) => e.item.x)), y0 = Math.min(...list.map((e) => e.item.y));
          const bw = Math.max(...list.map((e) => e.item.x - x0 + size(e)[0]));
          const bh = Math.max(...list.map((e) => e.item.y - y0 + size(e)[1]));
          let s = Math.min(avail / bw, 2.5);
          const room = window.innerHeight - 110;
          if (bh * s > room) s = Math.max(Math.min(1, avail / bw), room / bh);
          canvas.style.width = bw * s + 'px';
          canvas.style.height = bh * s + 'px';
          for (const e of list) {
            const [w, h] = size(e), st = e.control.el.style;
            st.left = (e.item.x - x0) * s + 'px';
            st.top = (e.item.y - y0) * s + 'px';
            st.width = w * s + 'px';
            st.height = h * s + 'px';
            if (e.control.el.parentNode !== canvas) canvas.appendChild(e.control.el);
          }
        }
      }
    }
    const arrangeAll = () => sections.forEach(arrange);

    const model = new Model({
      create(prefix, item) {
        const c = create(item.cls, {
          width: item.w || undefined, height: item.h || undefined, props: item.props, label: item.label,
          onChange: (values, info) => link.send(item.address, values, info)
        });
        c.el.title = item.address;
        c.el.dataset.address = item.address;
        return c;
      },
      remove(prefix, address, control) { control.destroy(); },
      panel(prefix, map) {
        let sec = sections.get(prefix);
        if (!map.size) {
          if (sec) { sec.el.remove(); sections.delete(prefix); }
        } else {
          if (!sec) {
            sec = { prefix, el: el('section', 'gr-panel'), groups: new Map(), map };
            sec.el.appendChild(el('h2', null, prefix));
            sections.set(prefix, sec);
            Array.from(sections.keys()).sort().forEach((p) => main.appendChild(sections.get(p).el));
          }
          sec.map = map;
          arrange(sec);
        }
        empty.hidden = sections.size > 0;
        if (!sections.size) empty.textContent = 'No controls found. Is there a gr.osc.control in the patch?';
      }
    });

    link.onMessage((a, v) => model.handle(a, v));
    let stale = null;
    link.onStatus((s) => {
      lamp.className = 'gr-lamp ' + s;
      state.textContent = s === 'open' ? 'connected' : s === 'connecting' ? 'connecting' : 'disconnected, retrying';
      main.classList.toggle('gr-offline', s !== 'open');
      if (s !== 'open') return;
      // panels of patches that no longer answer are dropped a moment after listing again
      const before = new Set(model.panels.keys());
      clearTimeout(stale);
      const seen = new Set();
      model.seen = seen;
      link.request('/gr/list');
      stale = setTimeout(() => before.forEach((p) => { if (!seen.has(p)) model.commit(p, new Map()); }), 1500);
    });
    const commit = model.commit.bind(model);
    model.commit = (prefix, items) => {
      if (model.seen && items.size) model.seen.add(prefix);
      commit(prefix, items);
    };

    sync.addEventListener('click', () => link.request('/gr/sync'));
    rescan.addEventListener('click', () => { model.clear(); link.request('/gr/list'); });
    view.addEventListener('click', () => {
      layout = { auto: 'patch', patch: 'stacked', stacked: 'auto' }[layout] || 'auto';
      view.textContent = 'layout: ' + layout;
      arrangeAll();
    });
    let frame = null;
    window.addEventListener('resize', () => {
      cancelAnimationFrame(frame);
      frame = requestAnimationFrame(arrangeAll);
    });
    document.addEventListener('visibilitychange', () => { if (!document.hidden) link.retry(); });
    return { link, model };
  }

  const GrUI = { create, connect, app, theme, sliderCurve, gainCurve, knobCurve, Throttle, Model, parseFrame, classes: Object.keys(CLASSES) };
  global.GrUI = GrUI;
  if (typeof module !== 'undefined' && module.exports) module.exports = GrUI;
})(typeof window !== 'undefined' ? window : globalThis);
