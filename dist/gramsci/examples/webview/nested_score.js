// Nested tuplets on two staves (five lines + one line), with thick common beams.
// VexFlow handles noteheads, accidentals, rests and tick arithmetic; beams, stems,
// brackets and expression marks are drawn as plain SVG.
(function () {
  const W = 920, H = 448, BEAM_TOP = 96, BEAM_BOTTOM = 398;
  const INK = '#111', ACTIVE = '#2563eb';
  const BARS = [
    { sig: '3/8', x: 14, w: 390 },
    { sig: '2/8', x: 404, w: 230 },
    { sig: '3/8', x: 634, w: 272 }
  ];

  // n(duration, key, midi, accidental): midi null = rest
  const n = (d, key, midi, acc) => ({ d, key: key || 'b/4', midi: midi === undefined ? null : midi, acc });
  // t(played, inTimeOf, children): a tuplet, which may hold other tuplets
  const t = (num, of, items) => ({ num, of, items });

  const UPPER = [
    [t(5, 6, [n('16', 'c/5/d2', 72.5, '+'), t(3, 2, [n('16', 'a/4', 69), n('16r'), t(3, 2, [
      n('32', 'e/5', 75.5, 'd'), n('32', 'f/5/x2', 77), n('32', 'd/5', 74)])]),
      n('16r'), n('16', 'b/4', 71)])],
    [t(5, 4, [n('16', 'b/4', 71), n('16r'), t(3, 2, [n('16', 'g/5/d2', 79), n('16', 'e/5', 76.5, '+'),
      n('16', 'c/5', 72)]), n('16', 'a/4', 68.5, 'd')])],
    [t(7, 6, [n('16', 'd/5/d2', 74), n('16r'), n('16', 'f/4', 66, '#'), t(5, 4, [
      n('32', 'g/4', 67), n('32', 'b/4', 71.5, '+'), n('32', 'e/5/x2', 76), n('32r'), n('32', 'a/5', 81)]),
      n('16r'), n('16', 'c/5', 72)])]
  ];
  const LOWER = [
    [n('8r'), n('8', 'b/4/x2', 48), t(3, 2, [n('16r'), n('16', 'b/4', 45), n('16r')])],
    [t(3, 2, [n('8r'), t(5, 4, [n('32', 'b/4/x2', 50), n('32', 'b/4/x2', 50), n('32r'),
      n('32', 'b/4/x2', 50), n('32r')]), n('8r')])],
    [n('16r'), t(5, 4, [n('32r'), n('32', 'b/4', 43), n('32r'), n('32', 'b/4', 43), n('32', 'b/4', 43)]),
      n('8', 'b/4/d2', 41), n('16r')]
  ];

  // Flattens a bar into VexFlow notes plus the list of tuplets (with depth)
  function build(VF, items, up, depth, notes, tuplets) {
    items.forEach((it) => {
      if (it.items) {
        const from = notes.length;
        const slot = tuplets.push(null) - 1;
        build(VF, it.items, up, depth + 1, notes, tuplets);
        tuplets[slot] = { num: it.num, of: it.of, depth, notes: notes.slice(from) };
        return;
      }
      const rest = it.d.endsWith('r');
      const sn = new VF.StaveNote({ keys: [it.key], duration: it.d, stem_direction: up ? 1 : -1 });
      if (it.acc) sn.addModifier(new VF.Accidental(it.acc), 0);
      if (!rest) {
        const none = { fillStyle: 'transparent', strokeStyle: 'transparent' };
        sn.setStemStyle(none);
        sn.setFlagStyle(none);
      }
      sn.data = it;
      notes.push(sn);
    });
  }

  function el(svg, tag, attrs, text) {
    const e = document.createElementNS('http://www.w3.org/2000/svg', tag);
    for (const k in attrs) e.setAttribute(k, attrs[k]);
    if (text !== undefined) e.textContent = text;
    svg.appendChild(e);
    return e;
  }
  const line = (svg, x1, y1, x2, y2, w, extra) =>
    el(svg, 'line', Object.assign({ x1, y1, x2, y2, stroke: INK, 'stroke-width': w || 1.2 }, extra));
  const word = (svg, x, y, s, size, bold) => el(svg, 'text', { x, y, fill: INK, 'font-size': size || 15,
    'font-family': 'Times New Roman, serif', 'font-style': 'italic', 'font-weight': bold ? 700 : 400,
    'text-anchor': 'middle' }, s);

  // One continuous primary beam; secondary and tertiary beams per bar
  function beams(svg, bars, up) {
    const base = up ? BEAM_TOP : BEAM_BOTTOM, dir = up ? 1 : -1;
    const all = [];
    bars.forEach((notes) => {
      const sounding = notes.filter((s) => s.data.midi !== null);
      sounding.forEach((s) => {
        const x = s.getStemX();
        all.push(x);
        line(svg, x, base, x, s.getYs()[0], 1.4, s.active ? { stroke: ACTIVE } : {});
      });
      for (let level = 2; level <= 3; level++) {
        const need = level === 2 ? 16 : 32;
        const has = (s) => s && parseInt(s.data.d, 10) >= need;
        sounding.forEach((s, i) => {
          if (!has(s)) return;
          const x = s.getStemX(), y = base + dir * (level - 1) * 10 - 3.5;
          const next = sounding[i + 1], prev = sounding[i - 1];
          let x1 = x, x2 = x;
          if (has(next)) x2 = next.getStemX();
          else if (!has(prev)) { if (i) x1 = x - 11; else x2 = x + 11; }
          if (x2 > x1) el(svg, 'rect', { x: x1, y, width: x2 - x1, height: 7, fill: INK });
        });
      }
    });
    if (all.length > 1) el(svg, 'rect', { x: Math.min(...all), y: base - 4,
      width: Math.max(...all) - Math.min(...all), height: 8, fill: INK });
  }

  function bracket(svg, tp, up) {
    const x1 = tp.notes[0].getAbsoluteX() - 2;
    const x2 = tp.notes[tp.notes.length - 1].getAbsoluteX() + 14;
    const y = up ? 22 + tp.depth * 22 : BEAM_BOTTOM + 40 - tp.depth * 18;
    const hook = up ? 7 : -7, mid = (x1 + x2) / 2;
    line(svg, x1, y, mid - 15, y);
    line(svg, mid + 15, y, x2, y);
    line(svg, x1, y, x1, y + hook);
    line(svg, x2, y, x2, y + hook);
    word(svg, mid, y + 5, tp.num + ':' + tp.of, 13, true);
  }

  function marks(svg, up) {
    const x = (bar, i) => up[bar][i].getAbsoluteX() + 6;
    const y = (bar, i) => up[bar][i].getYs()[0];
    const slur = (a, b, c, d, dashed) => el(svg, 'path', {
      d: `M ${a} ${b} Q ${(a + c) / 2} ${Math.max(b, d) + 30} ${c} ${d}`, fill: 'none', stroke: INK,
      'stroke-width': 1.6, 'stroke-dasharray': dashed ? '5 4' : 'none' });
    const last = up[0].length - 1;
    slur(x(0, last), y(0, last) + 8, x(1, 0), y(1, 0) + 8);
    slur(x(2, 2), y(2, 2) + 8, x(2, 4), y(2, 4) + 8, true);
    // glissando arrow
    const ax = x(1, 0) + 10, ay = y(1, 0), bx = x(1, 2) - 18, by = y(1, 2);
    line(svg, ax, ay, bx, by, 2.4);
    const a = Math.atan2(by - ay, bx - ax);
    el(svg, 'path', { fill: INK, d: `M ${bx} ${by} L ${bx - 11 * Math.cos(a - 0.4)} ${by - 11 * Math.sin(a - 0.4)} ` +
      `L ${bx - 11 * Math.cos(a + 0.4)} ${by - 11 * Math.sin(a + 0.4)} Z` });
    // hairpins and dynamics
    const hy = 270, h1 = x(0, last) + 26, h2 = x(1, 4);
    word(svg, x(0, last), hy + 5, 'pppp', 19, true);
    const m = (h1 + h2) / 2;
    line(svg, h1, hy, m - 24, hy - 7); line(svg, h1, hy, m - 24, hy + 7);
    word(svg, m, hy + 4, 'poco');
    line(svg, h2, hy, m + 24, hy - 7); line(svg, h2, hy, m + 24, hy + 7);
    word(svg, x(1, 1) + 20, 128, 'sim.', 16);
    word(svg, x(2, 6), 128, "'", 30, true);
    word(svg, x(2, 7), 260, 'marc.', 15);
    word(svg, x(2, 7), 277, 'in mp', 15, true);
    word(svg, x(2, 3), 297, 'mf', 19, true);
    word(svg, x(0, 0) + 8, 297, 'ffp', 19, true);
  }

  // Draws the page and returns the playback events: onset and duration in quarter notes
  function render(VF, container, activeIds) {
    container.innerHTML = '';
    const renderer = new VF.Renderer(container, VF.Renderer.Backends.SVG);
    renderer.resize(W, H);
    const ctx = renderer.getContext();
    const upper = [], lower = [], tuplets = [], events = [];
    const quarter = VF.RESOLUTION / 4;
    let barStart = 0, id = 0;

    BARS.forEach((bar, b) => {
      const s1 = new VF.Stave(bar.x, 150, bar.w);
      const s2 = new VF.Stave(bar.x, 300, bar.w);
      s2.setNumLines(1);
      s2.setConfigForLine(0, { visible: true });
      if (!b) s1.addClef('treble');
      s1.addTimeSignature(bar.sig);
      s2.addTimeSignature(bar.sig);
      s1.setContext(ctx).draw();
      s2.setContext(ctx).draw();

      const parts = [[UPPER[b], true, s1], [LOWER[b], false, s2]].map(([src, up, stave]) => {
        const notes = [], tps = [];
        build(VF, src, up, 0, notes, tps);
        // applying every level multiplies the tick ratios of nested tuplets
        tps.forEach((tp) => new VF.Tuplet(tp.notes, { num_notes: tp.num, notes_occupied: tp.of }));
        tps.forEach((tp) => tuplets.push([tp, up]));
        const voice = new VF.Voice({ num_beats: 4, beat_value: 4 }).setStrict(false);
        voice.addTickables(notes);
        let at = barStart;
        notes.forEach((sn) => {
          const dur = sn.getTicks().value() / quarter;
          sn.id = id++;
          if (sn.data.midi !== null) events.push({ id: sn.id, at, dur, midi: sn.data.midi });
          if (activeIds && activeIds.has(sn.id)) {
            sn.active = true;
            sn.setKeyStyle(0, { fillStyle: ACTIVE, strokeStyle: ACTIVE });
          }
          at += dur;
        });
        (up ? upper : lower).push(notes);
        return { voice, stave, notes };
      });

      const start = Math.max(s1.getNoteStartX(), s2.getNoteStartX());
      s1.setNoteStartX(start);
      s2.setNoteStartX(start);
      const formatter = new VF.Formatter();
      parts.forEach((p) => formatter.joinVoices([p.voice]));
      formatter.format(parts.map((p) => p.voice), bar.x + bar.w - start - 16);
      parts.forEach((p) => p.voice.draw(ctx, p.stave));
      barStart += Number(bar.sig.split('/')[0]) / 2;
    });

    const svg = ctx.svg;
    beams(svg, upper, true);
    beams(svg, lower, false);
    tuplets.forEach(([tp, up]) => bracket(svg, tp, up));
    marks(svg, upper);
    BARS.forEach((bar) => line(svg, bar.x + bar.w, 190, bar.x + bar.w, 340, 1, { 'stroke-dasharray': '6 5' }));

    svg.setAttribute('viewBox', `0 0 ${W} ${H}`);
    svg.style.width = '100%';
    svg.style.height = '100%';
    return events;
  }

  window.NestedScore = { render };
})();
