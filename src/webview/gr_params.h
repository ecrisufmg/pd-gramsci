// Named parameters API (JavaScript <-> Pd), injected into every gr.webview page.
// Use in the page:
//   const f = pd.param('freq', 440, {min: 20, max: 2000});   // number
//   f.value;  f.onChange(v => ...);  f.set(880);             // set() also sends to Pd
//   pd.param('color', '#ff8800');  pd.param('enabled', true); // string / boolean
//   pd.param('pos', [0, 0, 0]);                              // numeric vector
//   pd.get('freq');  pd.on('bang_x', fn);  pd.panel(true);
// In Pd:  [freq 880(  changes the value;  [get freq(  sends it again;  [panel 1(  shows the panel.
// What the JS changes comes out of the outlet as  "<name> <value...>".
#pragma once
static const char* const GR_PARAMS_JS = R"JS(
(function () {
  var P = window.pd, params = {}, order = [], panelEl = null, panelOn = false;
  var RESERVED = ['url', 'readfile', 'file', 'html', 'back', 'forward', 'reload', 'js', 'evaljs', 'eval', 'size', 'width', 'height', 'guifps', 'pic', 'properties', 'dialog', 'bang', 'float', 'symbol', 'list', 'get', 'panel'];
  function flat(v) { return Array.isArray(v) ? v : [v]; }
  function send(name, v) { P.send.apply(P, [name].concat(flat(v))); }
  function coerce(p, args) {
    var d = p.def;
    if (Array.isArray(d)) return args.map(Number);
    if (typeof d === 'number') { var n = Number(args[0]); return isNaN(n) ? p.value : n; }
    if (typeof d === 'boolean') return args[0] === true || args[0] === 1 || args[0] === '1' || args[0] === 'true';
    return args.join(' ');
  }
  function apply(p, v, fromPd) {
    p.value = v;
    p.cbs.forEach(function (f) { try { f(v, fromPd); } catch (e) { console.error(e); } });
    if (p.ui) p.ui(v);
    if (!fromPd) send(p.name, v);
  }
  P.param = function (name, def, opt) {
    if (RESERVED.indexOf(name) >= 0) console.warn('pd.param: nome reservado: ' + name);
    if (params[name]) return params[name].api;
    var p = { name: name, def: def, value: def, opt: opt || {}, cbs: [] };
    p.api = {
      get value() { return p.value; },
      set value(v) { apply(p, v, false); },
      set: function (v) { apply(p, v, false); return p.api; },
      onChange: function (f) { p.cbs.push(f); return p.api; }
    };
    params[name] = p; order.push(name);
    if (panelOn) buildPanel();
    return p.api;
  };
  P.get = function (name) { return params[name] ? params[name].value : undefined; };
  P.on = function (name, fn) {
    P.onMessage(function (sel) { if (sel === name) fn.apply(null, Array.prototype.slice.call(arguments, 1)); });
  };
  P.onMessage(function (sel) {
    var a = Array.prototype.slice.call(arguments, 1);
    if (params[sel]) apply(params[sel], coerce(params[sel], a), true);
    else if (sel === 'get') { (a.length ? a : order).forEach(function (n) { if (params[n]) send(n, params[n].value); }); }
    else if (sel === 'panel') P.panel(a.length ? !!Number(a[0]) : !panelOn);
  });
  function el(tag, css, text) { var e = document.createElement(tag); if (css) e.style.cssText = css; if (text != null) e.textContent = text; return e; }
  function buildPanel() {
    if (!document.body) { document.addEventListener('DOMContentLoaded', buildPanel); return; }
    if (panelEl) panelEl.remove();
    panelEl = el('div', 'position:fixed;top:6px;right:6px;z-index:2147483647;background:rgba(20,20,24,.85);color:#eee;font:11px/1.4 -apple-system,Helvetica,sans-serif;padding:6px 8px;border-radius:6px;min-width:190px');
    order.forEach(function (n) {
      var p = params[n], row = el('div', 'display:flex;align-items:center;gap:6px;margin:2px 0'), lab = el('span', 'flex:0 0 70px;overflow:hidden;text-overflow:ellipsis', n), inp, val = el('span', 'flex:0 0 46px;text-align:right;opacity:.7');
      row.appendChild(lab);
      if (typeof p.def === 'number') {
        var o = p.opt, mn = o.min != null ? o.min : (p.def === 0 ? 0 : Math.min(0, p.def * 2)), mx = o.max != null ? o.max : (p.def === 0 ? 1 : Math.max(1, p.def * 2));
        inp = el('input', 'flex:1;min-width:0'); inp.type = 'range'; inp.min = mn; inp.max = mx; inp.step = o.step || (mx - mn) / 200; inp.value = p.value;
        inp.oninput = function () { apply(p, Number(inp.value), false); };
        p.ui = function (v) { inp.value = v; val.textContent = (+v).toFixed(2); }; p.ui(p.value);
        row.appendChild(inp); row.appendChild(val);
      } else if (typeof p.def === 'boolean') {
        inp = el('input'); inp.type = 'checkbox'; inp.checked = p.value;
        inp.onchange = function () { apply(p, inp.checked, false); };
        p.ui = function (v) { inp.checked = !!v; }; row.appendChild(inp);
      } else if (Array.isArray(p.def)) {
        var box = el('span', 'flex:1;display:flex;gap:2px'), ins = p.value.map(function (v, i) {
          var x = el('input', 'width:100%;min-width:0;font-size:10px'); x.type = 'number'; x.step = 'any'; x.value = v;
          x.onchange = function () { var a = ins.map(function (q) { return Number(q.value); }); apply(p, a, false); };
          box.appendChild(x); return x; });
        p.ui = function (v) { v.forEach(function (n, i) { if (ins[i]) ins[i].value = n; }); };
        row.appendChild(box);
      } else {
        inp = el('input', 'flex:1;min-width:0'); inp.type = /^#[0-9a-f]{6}$/i.test(String(p.def)) ? 'color' : 'text'; inp.value = p.value;
        inp.onchange = function () { apply(p, inp.value, false); };
        p.ui = function (v) { inp.value = v; }; row.appendChild(inp);
      }
      panelEl.appendChild(row);
    });
    document.body.appendChild(panelEl);
  }
  P.panel = function (on) {
    panelOn = on === undefined ? !panelOn : !!on;
    if (panelOn) buildPanel(); else if (panelEl) { panelEl.remove(); panelEl = null; order.forEach(function (n) { params[n].ui = null; }); }
  };
})();
)JS";
