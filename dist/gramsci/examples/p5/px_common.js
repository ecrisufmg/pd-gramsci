// Protocol shared by the p5 sketches of the webview.
// Sends:    out id x y (0..1, ~12 Hz)  |  hit id note vel   (id = index 0..19 of the cell in the grid)
// Receives: reset | speed f | hue f | pause | play
window.onerror = function (m) { try { pd.send('err', String(m).slice(0, 80)); } catch (e) {} };
const PX = {
  speed: 1, hue: 200, id: 0, _resets: [], _last: 0,
  h(o) { return (this.hue + (o || 0)) % 360; },
  onReset(f) { this._resets.push(f); },
  out(x, y) {
    const t = performance.now();
    if (t - this._last < 80) return;
    this._last = t;
    const c = v => Math.round(Math.min(1, Math.max(0, v)) * 1000) / 1000;
    pd.send('out', this.id, c(x), c(y));
  },
  hit(note, vel) { pd.send('hit', this.id, Math.round(note), Math.round(Math.min(127, Math.max(1, vel)))); }
};
pd.onMessage((sel, ...a) => {
  if (sel === 'speed') PX.speed = Math.max(0.05, +a[0] || 1);
  else if (sel === 'hue') PX.hue = +a[0] || 0;
  else if (sel === 'reset') PX._resets.forEach(f => f());
  else if (sel === 'pause') { if (window.noLoop) noLoop(); }
  else if (sel === 'play') { if (window.loop) loop(); }
});
