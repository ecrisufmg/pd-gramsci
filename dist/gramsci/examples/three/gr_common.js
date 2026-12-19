// Protocol shared by the three.js sketches of gr.webview (uses pd.param).
// Parameters (Pd: [speed 2( [hue 120( [cam 0 0.3 8( [panel 1( ): speed, hue, cam.  Messages: pause | play | reset | get.
// Sends: out id x y (0..1, ~12 Hz) | hit id note vel
window.onerror = function (m) { try { pd.send('err', String(m).slice(0, 80)); } catch (e) {} };
const GR = (() => {
  const speed = pd.param('speed', 1, {min: 0.05, max: 4}), hue = pd.param('hue', 200, {min: 0, max: 360});
  const resets = []; let paused = false, last = 0, lastT = performance.now();
  pd.on('pause', () => { paused = true; }); pd.on('play', () => { paused = false; });
  pd.on('reset', () => resets.forEach(f => f()));
  const c = v => Math.round(Math.min(1, Math.max(0, v)) * 1000) / 1000;
  return {
    id: 0, speed, hue, onReset(f) { resets.push(f); },
    h(o) { return ((hue.value + (o || 0)) % 360 + 360) % 360 / 360; },
    color(o, s, l) { return new THREE.Color().setHSL(this.h(o), s == null ? 0.7 : s, l == null ? 0.55 : l); },
    out(x, y) { const t = performance.now(); if (t - last < 80) return; last = t; pd.send('out', this.id, c(x), c(y)); },
    hit(n, v) { pd.send('hit', this.id, Math.round(n), Math.round(Math.min(127, Math.max(1, v)))); },
    // Orbit camera: dragging with the mouse rotates, the wheel zooms, double click restores.
    // Parameter "cam" = [azimuth, elevation, distance] (rad, rad, units): [cam 0.5 0.3 8( in Pd moves the
    // camera, and what the mouse does comes out as "cam az el dist".
    orbit(camera, el0) {
      const tg = new THREE.Vector3(0, 0, 0), p0 = camera.position.clone();
      const d0 = p0.length(), init = [Math.atan2(p0.x, p0.z), Math.asin(p0.y / d0), d0];
      let az = init[0], el = init[1], d = init[2], drag = null, tp = 0;
      const cam = pd.param('cam', init.slice());
      const place = () => { camera.position.set(tg.x + d * Math.cos(el) * Math.sin(az), tg.y + d * Math.sin(el), tg.z + d * Math.cos(el) * Math.cos(az)); camera.lookAt(tg); };
      const push = (force) => { const t = performance.now(); if (force || t - tp > 80) { tp = t; cam.set([az, el, d]); } };
      cam.onChange(v => { az = v[0]; el = Math.max(-1.5, Math.min(1.5, v[1])); d = Math.max(0.5, v[2]); place(); });
      place();
      addEventListener('pointerdown', e => { drag = {x: e.clientX, y: e.clientY}; });
      addEventListener('pointermove', e => {
        if (!drag) return; if (!(e.buttons & 1)) { drag = null; return; }
        az -= (e.clientX - drag.x) * 0.008; el = Math.max(-1.5, Math.min(1.5, el + (e.clientY - drag.y) * 0.008));
        drag = {x: e.clientX, y: e.clientY}; place(); push(false);
      });
      addEventListener('pointerup', () => { if (drag) { drag = null; push(true); } });
      addEventListener('wheel', e => { d = Math.max(0.5, Math.min(100, d * Math.exp(e.deltaY * 0.001))); place(); push(false); }, {passive: true});
      addEventListener('dblclick', () => { az = init[0]; el = init[1]; d = init[2]; place(); push(true); });
    },
    // scene + camera + renderer fitted to the window; fn(dt, t) gets the time already scaled by speed (0 while paused)
    stage(o) {
      o = o || {};
      const W = innerWidth, H = innerHeight;
      const renderer = new THREE.WebGLRenderer({antialias: true}); renderer.setPixelRatio(1); renderer.setSize(W, H);
      renderer.setClearColor(0x0d1017); document.body.appendChild(renderer.domElement);
      const scene = new THREE.Scene(), camera = new THREE.PerspectiveCamera(o.fov || 50, W / H, 0.1, 200);
      camera.position.set(0, o.y || 0, o.z || 6);
      addEventListener('resize', () => { renderer.setSize(innerWidth, innerHeight); camera.aspect = innerWidth / innerHeight; camera.updateProjectionMatrix(); });
      const L = new THREE.DirectionalLight(0xffffff, 1.1); L.position.set(3, 5, 4); scene.add(L, new THREE.AmbientLight(0x505068));
      this.orbit(camera, renderer.domElement);
      return {renderer, scene, camera};
    },
    run(S, fn) {
      let T = 0; lastT = performance.now();
      S.renderer.setAnimationLoop(() => {
        const now = performance.now(), dt = paused ? 0 : Math.min(0.05, (now - lastT) / 1000) * speed.value; lastT = now; T += dt;
        fn(dt, T); S.renderer.render(S.scene, S.camera);
      });
    }
  };
})();
