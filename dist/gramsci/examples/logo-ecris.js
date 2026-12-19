// ECrIS — logo dinâmico, PRESET "preto sobre transparente"
//
// Cópia de dynamic-logo.js com duas decisões já tomadas no CONFIG:
// fundo transparente (canvas com alpha real, para sobrepor em vídeo/peça) e
// letras pretas (#000000) — inclusive os traços do esboço, neutralizados
// (sem o desvio esverdeado/marrom da paleta de lapiseira original). O resto
// do arquivo é idêntico; ajuste no CONFIG como no original.
//
// Experimento isolado (experiments/logo-draw-p5/). Não faz parte da árvore de
// produção. Combinação fixa escolhida a partir do laboratório
// (lockup-technical-sketch-pt.js): logo em "esboço técnico (paralelo)" +
// assinatura "fade + slide da esquerda" — ver CONFIG abaixo pra ajustar sem
// mexer no resto do arquivo. Pensado pra ser embutido/exportado (por isso o
// suporte a fundo transparente e texto semitransparente, pra composição
// sobre vídeo).
//
// ── COMO USAR ────────────────────────────────────────────────────────────
// Edite o objeto CONFIG logo abaixo e recarregue a página. Não precisa medir
// nada: todo valor tem uma unidade e um comentário dizendo o que faz.

const CONFIG = {
  // Tamanho global: largura do canvas em px. A altura é derivada
  // automaticamente pela proporção real do lockup (73.627 : 64.857).
  width: 240,

  // Velocidade do traço do LOGO. 1 = ritmo "de assinatura" padrão da marca
  // (duration.signature ≈ 1200ms de base); 0.5 = metade da velocidade (mais
  // devagar, mais deliberado); 2 = duas vezes mais rápido.
  logoSpeed: 0.4,

  // Pausa, em ms REAIS (não afetada por logoSpeed/signatureSpeed), entre o
  // logo terminar de assentar no preenchimento sólido e a assinatura
  // começar a aparecer.
  delayBetweenLogoAndSignature: 220,

  // Velocidade da ASSINATURA (o "fade + slide da esquerda" do texto
  // "espaço de criação e investigação sonora"). 1 = ritmo padrão.
  signatureSpeed: 0.8,

  // Overshoot do esboço técnico: o quanto cada traço/arco ultrapassa a
  // letra nas duas pontas, em % da altura do logo (a mesma % também
  // determina o overshoot da assinatura, proporcional ao tamanho da fonte
  // dela — os dois ficam visualmente consistentes por padrão).
  overshootPct: 0.045,

  // Paleta de cor dos traços do esboço — simula lapiseiras/lápis
  // diferentes. Cada segmento do traço sorteia uma cor desta lista; passe
  // um array com 1 cor só se quiser todos os traços numa cor única fixa.
  strokeColors: ["#000000", "#1f1f1f", "#333333", "#4a4a4a"],

  // Cor do preenchimento final — o logo sólido ("ECrIS") e o texto da
  // assinatura, depois que as animações assentam.
  inkColor: "#000000",

  // Cor de fundo. Use null (ou a string "transparent") pra fundo
  // TRANSPARENTE de verdade (canvas com alpha, pronto pra composição sobre
  // vídeo/outra camada) — nesse caso o quadriculado cinza que aparece atrás
  // do canvas na página é só um guia visual do navegador, não faz parte do
  // resultado.
  backgroundColor: "#ffffff",

  // Opacidade do preenchimento FINAL (logo sólido + texto da assinatura),
  // de 0 a 1. Só faz sentido reduzir isso com fundo colorido/opaco (pra
  // sobrepor a marca semitransparente em cima de vídeo, por exemplo) — com
  // fundo transparente E texto semitransparente ao mesmo tempo, o vídeo por
  // trás aparece através das próprias letras também, o que também é válido
  // se for o efeito desejado. Não afeta a opacidade dos traços do esboço em
  // si (esses têm a própria variação, ver strokeColors/alphaRange).
  textAlpha: 1,
};

// ── Fim da configuração — nada abaixo precisa ser editado pra ajustar o
// resultado, só pra mudar o COMPORTAMENTO. ──────────────────────────────

// `d` do wordmark, copiado literalmente de
// assets/logo/src/ecris-lockup-stacked-pt.svg (id="ecris-wordmark").
const WORDMARK_PATH_D =
  "m 10.4307238688,38.6705626977 l 12.5936278761,0 l 0,-4.15556854313 l -8.24771631974,0 l 0,-5.45619367242 l 7.89877346653,0 l 0,-4.15556854313 l -7.89877346653,0 l 0,-5.51962957274 l 8.24771631974,0 l 0,-4.15556854313 l -12.5936278761,0 z m 33.2129413761,-6.53473009302 c -1.93503962317,1.99849570191 -3.5528619102,2.75982739788 -5.80512391413,2.75982739788 c -4.34591155633,0 -7.86705047176,-3.61630033282 -7.86705047176,-7.99395758464 c 0,-1.9033040169 0.729603656597,-3.93350505746 1.93503962317,-5.32927142573 c 1.42748936303,-1.68126575425 3.4576979705,-2.56949447389 5.83684690889,-2.56949447389 c 2.7280892693,0 4.56796495278,0.888228719636 6.15406424504,2.95016032187 l 4.85346433877,0 c -0.919939102891,-2.03022626359 -1.74470922148,-3.14049324587 -3.33080851374,-4.44109315214 c -2.15709554193,-1.74470165458 -4.916907806,-2.69636627454 -7.77188653207,-2.69636627454 c -6.62989655502,0 -12.0543546212,5.42446311075 -12.0543546212,12.0543596658 c 0,6.78849891734 5.48790405567,12.2129620281 12.3398514848,12.2129620281 c 4.821741344,0 8.97732249864,-2.66466093589 10.8171981821,-6.94712650268 z m 7.45468937433,6.53473009302 l 4.21902462187,0 l 0,-9.77036457786 c -0.0951664619959,-2.60119981254 1.23715643904,-4.06040208113 3.77491530665,-4.15556854313 l 0,-4.06042730415 l -0.317219858452,0 c -1.80815268871,0 -2.69636879684,0.507562871652 -3.80663830142,2.12536750256 l 0,-1.7129710929 l -3.87008176865,0 z m 10.5951321742,0 l 4.34591155633,0 l 0,-23.4425288745 l -4.34591155633,0 z m 7.16919251065,-6.69333245534 c 0.158602362319,1.83986811657 0.570996249673,3.0135962222 1.52265582503,4.2824655668 c 1.39576636827,1.77643221625 3.67975136696,2.82326329821 6.18578723981,2.82326329821 c 4.21902462187,0 7.48638966838,-3.26736504651 7.48638966838,-7.51810005163 c 0,-1.96676514024 -0.697885706435,-3.61632555585 -2.0936520747,-4.88519490044 c -0.919936580589,-0.856498157963 -1.64954275949,-1.23716400595 -3.96524823065,-2.12536750256 c -2.22053900916,-0.824792819313 -2.28398247639,-0.856498157963 -2.60120233484,-1.04683108196 c -0.856493113359,-0.539268210303 -1.30060242857,-1.26889456762 -1.30060242857,-2.12536750256 c 0,-1.39576636827 0.983382570121,-2.3791615499 2.41087193315,-2.3791615499 c 1.4592098355,0 2.34742594362,0.888228719636 2.47431540038,2.47432801189 l 4.50452148555,0 c -0.0951664619959,-1.77643221625 -0.507552782444,-2.98186566052 -1.4592123578,-4.15559376615 c -1.26887943381,-1.58609929226 -3.29908551898,-2.50603335055 -5.48790405567,-2.50603335055 c -3.80663830142,0 -6.82022695671,2.95013509885 -6.82022695671,6.66162711669 c 0,2.95013509885 1.71298874902,5.20239962508 4.88518733354,6.37610250768 c 3.14047558975,1.17372810562 3.36252898621,1.26889456762 4.06041469264,1.80816277792 c 0.697883184133,0.570998771976 1.07854650981,1.39576636827 1.07854650981,2.37913632688 c 0,1.68126575425 -1.30060242857,2.85499385988 -3.17219858452,2.85499385988 c -1.93504214548,0 -2.98186566052,-0.951664619959 -3.17219858452,-2.9184297602 z";

// Tagline (assinatura) como TEXTO VIVO — TeX Gyre Adventor Bold (equivalente
// livre do URW Gothic do lettering — ver brand/logo-system.md §4). Valores
// em unidades do LOCKUP_VIEWBOX, derivados do ecris-lockup-stacked-pt.svg
// original.
const TAGLINE_LINES = ["espaço", "de criação", "e investigação", "sonora"];
const TAGLINE_FONT_SIZE = 8.9491;   // unidades do viewBox (no canvas: × lockupScale)
const TAGLINE_LINE_SPACING = 9.844; // 1.1 × font-size
// Borda direita do texto (alinhamento à direita) — medida via
// path.getBBox() nos 4 <path> reais da tagline (ver histórico em
// lockup-technical-sketch-pt.js): 82.224, não 82.82 (esse último tinha sido
// calibrado visualmente contra o texto vivo e ficava ~0.6 unidade à direita
// da geometria real).
const TAGLINE_ANCHOR_X = 82.224;
const TAGLINE_BASELINE_1 = 50.175;  // baseline da 1ª linha ("espaço")

// viewBox real de assets/logo/src/ecris-lockup-stacked-pt.svg.
const LOCKUP_VIEWBOX = { x: 10.431, y: 14.816, width: 73.627, height: 64.857 };

// ---------------------------------------------------------------------
// LOGO (wordmark) — esboço técnico paralelo, ritmo controlado por
// CONFIG.logoSpeed.
// ---------------------------------------------------------------------

const SK_DELAY_MAX = 650;
const SK_DURATION_MIN = 200;
const SK_DURATION_MAX = 400;
const SK_HOLD_MS = 150;
const SK_CROSSFADE_MS = 480; // duration.slow
const SK_ASSEMBLE_MS = SK_DELAY_MAX + SK_DURATION_MAX + SK_HOLD_MS;
const SK_TOTAL_MS = SK_ASSEMBLE_MS + SK_CROSSFADE_MS;
const SAMPLE_STEP = 0.12; // passo-alvo entre amostras, unidades do path (preenchimento sólido do logo)

let wordmarkSegments = [];
let wordmarkSubpaths = [];
let wordmarkBBox = { x: 0, y: 0, width: 1, height: 1 };
let state_wordmark = "drawing"; // "drawing" | "idle"
let virtualElapsedWordmark = 0;
let lastFrameWordmarkMs = 0;

// ---------------------------------------------------------------------
// ASSINATURA (tagline) — fade + slide da esquerda, ritmo controlado por
// CONFIG.signatureSpeed. Timing interno (não exposto em CONFIG —
// "velocidade da assinatura" já escala isso tudo por igual):
// ---------------------------------------------------------------------

const SIG_LINE_STAGGER = 90;
const SIG_LINE_MS = 420;
const SIG_SLIDE_UNITS = 8; // unidades do viewBox
const SIG_TOTAL_MS = (TAGLINE_LINES.length - 1) * SIG_LINE_STAGGER + SIG_LINE_MS;

let state_tagline = "drawing"; // "drawing" | "idle"
let virtualElapsedTagline = 0;
let lastFrameTaglineMs = 0;
let taglineDelayRemaining = 0;

let fontReady = false;
let lockupScale = 1;
let reducedMotion = false;

const EASE_EMPHASIS = cubicBezierEasing(0.3, 0, 0, 1); // easing.emphasis
const EASE_STANDARD = cubicBezierEasing(0.2, 0, 0, 1); // easing.standard
const EASE_EXIT = cubicBezierEasing(0.4, 0, 1, 1); // easing.exit

function preload() {
  fontReady = false;
  document.fonts.load("bold 16px Adventor").then(() => {
    fontReady = true;
  });
}

function setup() {
  const holder = document.getElementById("canvas-holder");
  const w = CONFIG.width;
  const h = Math.round((w * LOCKUP_VIEWBOX.height) / LOCKUP_VIEWBOX.width);
  const canvas = createCanvas(w, h);
  canvas.parent(holder);
  pixelDensity(Math.min(2, window.devicePixelRatio || 1));

  lockupScale = computeLockupScale();
  buildLockupGeometry();

  reducedMotion = window.matchMedia("(prefers-reduced-motion: reduce)").matches;
  const toggleReduced = document.getElementById("toggle-reduced");
  if (toggleReduced) {
    toggleReduced.checked = reducedMotion;
    toggleReduced.addEventListener("change", (e) => {
      reducedMotion = e.target.checked;
      restartAll();
    });
  }
  const btnReplay = document.getElementById("btn-replay");
  if (btnReplay) btnReplay.addEventListener("click", restartAll);

  restartAll();
}

function isTransparentBg() {
  return !CONFIG.backgroundColor || CONFIG.backgroundColor === "transparent";
}

function restartAll() {
  restartWordmark();
  restartTagline(reducedMotion ? 0 : initialTaglineDelay());
}

function initialTaglineDelay() {
  return SK_TOTAL_MS / CONFIG.logoSpeed + CONFIG.delayBetweenLogoAndSignature;
}

function restartWordmark() {
  if (reducedMotion) {
    state_wordmark = "idle";
  } else {
    state_wordmark = "drawing";
    virtualElapsedWordmark = 0;
    lastFrameWordmarkMs = millis();
  }
}

function restartTagline(delayMs) {
  if (reducedMotion) {
    state_tagline = "idle";
    taglineDelayRemaining = 0;
  } else {
    state_tagline = "drawing";
    virtualElapsedTagline = 0;
    lastFrameTaglineMs = millis();
    taglineDelayRemaining = delayMs || 0;
  }
}

function computeLockupScale() {
  const marginFrac = 0.06;
  return Math.min((width * (1 - marginFrac)) / LOCKUP_VIEWBOX.width, (height * (1 - marginFrac)) / LOCKUP_VIEWBOX.height);
}

function toCanvas(pt) {
  const offsetX = (width - LOCKUP_VIEWBOX.width * lockupScale) / 2;
  const offsetY = (height - LOCKUP_VIEWBOX.height * lockupScale) / 2;
  return {
    x: offsetX + (pt.x - LOCKUP_VIEWBOX.x) * lockupScale,
    y: offsetY + (pt.y - LOCKUP_VIEWBOX.y) * lockupScale,
  };
}

// Amostragem densa (getPointAtLength) do wordmark, pro preenchimento sólido
// final. targetStep é o espaçamento-alvo entre amostras EM UNIDADES DO
// PRÓPRIO PATH — o sampleCount é derivado do comprimento real
// (path.getTotalLength()), não fixo.
function sampleSubpathsFromD(d, targetStep) {
  const svgNS = "http://www.w3.org/2000/svg";
  const svg = document.createElementNS(svgNS, "svg");
  const path = document.createElementNS(svgNS, "path");
  path.setAttribute("d", d);
  svg.appendChild(path);
  svg.style.position = "absolute";
  svg.style.width = "0";
  svg.style.height = "0";
  svg.style.overflow = "hidden";
  document.body.appendChild(svg);

  const bbox = path.getBBox();
  const pathBBox = { x: bbox.x, y: bbox.y, width: bbox.width, height: bbox.height };

  const total = path.getTotalLength();
  const sampleCount = Math.min(60000, Math.max(200, Math.ceil(total / targetStep)));
  const raw = [];
  for (let i = 0; i <= sampleCount; i++) {
    const p = path.getPointAtLength((i / sampleCount) * total);
    raw.push({ x: p.x, y: p.y });
  }

  const avgStep = total / sampleCount;
  const jumpThreshold = Math.max(1.5, avgStep * 20);

  const subpaths = [[raw[0]]];
  for (let i = 1; i < raw.length; i++) {
    const prev = raw[i - 1];
    const curr = raw[i];
    const d2 = dist(prev.x, prev.y, curr.x, curr.y);
    if (d2 > jumpThreshold) {
      subpaths.push([curr]);
    } else {
      subpaths[subpaths.length - 1].push(curr);
    }
  }

  document.body.removeChild(svg);
  return { subpaths, bbox: pathBBox };
}

// Parser mínimo (m/l/c/z relativos — suficiente pro `d` real do wordmark).
function parseRelativePath(d) {
  const tokens = d.trim().split(/\s+/);
  let i = 0;
  let cx = 0;
  let cy = 0;
  let startX = 0;
  let startY = 0;
  let current = null;
  const letters = [];

  function nextPair() {
    const parts = tokens[i++].split(",");
    return [parseFloat(parts[0]), parseFloat(parts[1])];
  }

  while (i < tokens.length) {
    const cmd = tokens[i++];
    if (cmd === "m") {
      const [dx, dy] = nextPair();
      cx += dx;
      cy += dy;
      startX = cx;
      startY = cy;
      current = [];
      letters.push(current);
    } else if (cmd === "l") {
      const [dx, dy] = nextPair();
      const x0 = cx;
      const y0 = cy;
      cx += dx;
      cy += dy;
      current.push({ type: "L", x0, y0, x1: cx, y1: cy });
    } else if (cmd === "c") {
      const [dx1, dy1] = nextPair();
      const [dx2, dy2] = nextPair();
      const [dx, dy] = nextPair();
      const x0 = cx;
      const y0 = cy;
      const cx1 = x0 + dx1;
      const cy1 = y0 + dy1;
      const cx2 = x0 + dx2;
      const cy2 = y0 + dy2;
      cx += dx;
      cy += dy;
      current.push({ type: "C", x0, y0, cx1, cy1, cx2, cy2, x1: cx, y1: cy });
    } else if (cmd === "z") {
      if (Math.abs(cx - startX) > 1e-6 || Math.abs(cy - startY) > 1e-6) {
        current.push({ type: "L", x0: cx, y0: cy, x1: startX, y1: startY });
      }
      cx = startX;
      cy = startY;
    }
  }
  return letters;
}

function normalize2(vx, vy) {
  const len = Math.hypot(vx, vy);
  if (len < 1e-6) return { x: 0, y: 0 };
  return { x: vx / len, y: vy / len };
}

// Constrói segmentos de traço paralelo (reta/curva + overshoot), cor de
// "lapiseira" (CONFIG.strokeColors) e timing sorteados por segmento.
function buildSketchSegments(letters, overshootBase, delayMax, durationMin, durationMax) {
  const segments = [];
  for (const letter of letters) {
    for (const seg of letter) {
      const p0 = toCanvas({ x: seg.x0, y: seg.y0 });
      const p1 = toCanvas({ x: seg.x1, y: seg.y1 });
      const localOvershoot = overshootBase * random(0.7, 1.3);

      let dir0, dir1, cp1c, cp2c;
      if (seg.type === "C") {
        cp1c = toCanvas({ x: seg.cx1, y: seg.cy1 });
        cp2c = toCanvas({ x: seg.cx2, y: seg.cy2 });
        dir0 = normalize2(p0.x - cp1c.x, p0.y - cp1c.y);
        if (dir0.x === 0 && dir0.y === 0) dir0 = normalize2(p0.x - p1.x, p0.y - p1.y);
        dir1 = normalize2(p1.x - cp2c.x, p1.y - cp2c.y);
        if (dir1.x === 0 && dir1.y === 0) dir1 = normalize2(p1.x - p0.x, p1.y - p0.y);
      } else {
        dir1 = normalize2(p1.x - p0.x, p1.y - p0.y);
        dir0 = { x: -dir1.x, y: -dir1.y };
      }

      const extStart = { x: p0.x + dir0.x * localOvershoot, y: p0.y + dir0.y * localOvershoot };
      const extEnd = { x: p1.x + dir1.x * localOvershoot, y: p1.y + dir1.y * localOvershoot };

      const points = [];
      const pointsPerSegment = 20;
      if (seg.type === "L") {
        for (let k = 0; k < pointsPerSegment; k++) {
          const t = k / (pointsPerSegment - 1);
          points.push({ x: lerp(extStart.x, extEnd.x, t), y: lerp(extStart.y, extEnd.y, t) });
        }
      } else {
        for (let k = 0; k < 3; k++) {
          const t = k / 2;
          points.push({ x: lerp(extStart.x, p0.x, t), y: lerp(extStart.y, p0.y, t) });
        }
        for (let k = 0; k < 14; k++) {
          const t = k / 13;
          points.push({
            x: bezierPoint(p0.x, cp1c.x, cp2c.x, p1.x, t),
            y: bezierPoint(p0.y, cp1c.y, cp2c.y, p1.y, t),
          });
        }
        for (let k = 0; k < 3; k++) {
          const t = k / 2;
          points.push({ x: lerp(p1.x, extEnd.x, t), y: lerp(p1.y, extEnd.y, t) });
        }
      }

      segments.push({
        points,
        delay: random(0, delayMax),
        duration: random(durationMin, durationMax),
        weight: random(1.0, 1.7),
        alpha: random(0.6, 0.88),
        strokeColor: random(CONFIG.strokeColors),
      });
    }
  }
  return segments;
}

function buildLockupGeometry() {
  const wordmarkDense = sampleSubpathsFromD(WORDMARK_PATH_D, SAMPLE_STEP);
  wordmarkSubpaths = wordmarkDense.subpaths;
  wordmarkBBox = wordmarkDense.bbox;

  randomSeed(2024); // timing/cor reproduzíveis entre reloads
  const wordmarkOvershoot = Math.max(2, wordmarkBBox.height * (height / LOCKUP_VIEWBOX.height) * CONFIG.overshootPct);
  wordmarkSegments = buildSketchSegments(parseRelativePath(WORDMARK_PATH_D), wordmarkOvershoot, SK_DELAY_MAX, SK_DURATION_MIN, SK_DURATION_MAX);
}

function drawWordmarkFilled(alpha) {
  const finalAlpha = alpha * CONFIG.textAlpha;
  if (finalAlpha <= 0) return;
  noStroke();
  fill(red(color(CONFIG.inkColor)), green(color(CONFIG.inkColor)), blue(color(CONFIG.inkColor)), 255 * finalAlpha);
  for (const sub of wordmarkSubpaths) {
    beginShape();
    for (const pt of sub) {
      const c = toCanvas(pt);
      vertex(c.x, c.y);
    }
    endShape(CLOSE);
  }
}

function drawSketchSegments(segments, elapsedMs, alphaMul) {
  noFill();
  strokeJoin(ROUND);
  strokeCap(ROUND);
  for (const seg of segments) {
    if (elapsedMs <= seg.delay) continue;
    const local = EASE_STANDARD(constrain((elapsedMs - seg.delay) / seg.duration, 0, 1));
    const budget = Math.max(2, Math.ceil(local * seg.points.length));
    const c = color(seg.strokeColor);
    stroke(red(c), green(c), blue(c), 255 * seg.alpha * alphaMul);
    strokeWeight(seg.weight);
    beginShape();
    for (let k = 0; k < budget; k++) {
      vertex(seg.points[k].x, seg.points[k].y);
    }
    endShape();
  }
}

// --- assinatura: fade + slide da esquerda ---

function setupTaglineTextStyle() {
  if (!fontReady) return false;
  noStroke();
  textFont("Adventor");
  textStyle(BOLD);
  textSize(TAGLINE_FONT_SIZE * lockupScale);
  textAlign(RIGHT, BASELINE);
  return true;
}

function taglineLineCanvasPos(i) {
  const anchorCanvas = toCanvas({ x: TAGLINE_ANCHOR_X, y: 0 }).x;
  const baselineY = TAGLINE_BASELINE_1 + i * TAGLINE_LINE_SPACING;
  const yCanvas = toCanvas({ x: 0, y: baselineY }).y;
  return { x: anchorCanvas, y: yCanvas };
}

function drawTaglineInk(a) {
  const finalAlpha = a * CONFIG.textAlpha;
  fill(red(color(CONFIG.inkColor)), green(color(CONFIG.inkColor)), blue(color(CONFIG.inkColor)), 255 * finalAlpha);
}

function drawSignature(elapsedMs) {
  if (!setupTaglineTextStyle()) return;
  for (let i = 0; i < TAGLINE_LINES.length; i++) {
    if (elapsedMs <= i * SIG_LINE_STAGGER) continue;
    const localT = EASE_STANDARD(constrain((elapsedMs - i * SIG_LINE_STAGGER) / SIG_LINE_MS, 0, 1));
    const offsetCanvas = (1 - localT) * SIG_SLIDE_UNITS * lockupScale; // negativo = vem da esquerda
    const p = taglineLineCanvasPos(i);
    drawTaglineInk(localT);
    text(TAGLINE_LINES[i], p.x - offsetCanvas, p.y);
  }
}

// ---------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------

function updateAndDrawWordmark() {
  if (state_wordmark === "idle") {
    drawWordmarkFilled(1);
    return;
  }
  const now = millis();
  const dt = now - lastFrameWordmarkMs;
  lastFrameWordmarkMs = now;
  virtualElapsedWordmark += dt * CONFIG.logoSpeed;
  const elapsed = Math.min(virtualElapsedWordmark, SK_TOTAL_MS);

  if (elapsed < SK_ASSEMBLE_MS) {
    drawSketchSegments(wordmarkSegments, elapsed, 1);
  } else {
    const t = EASE_EMPHASIS(constrain((elapsed - SK_ASSEMBLE_MS) / SK_CROSSFADE_MS, 0, 1));
    const fade = 1 - EASE_EXIT(constrain((elapsed - SK_ASSEMBLE_MS) / SK_CROSSFADE_MS, 0, 1));
    drawSketchSegments(wordmarkSegments, SK_ASSEMBLE_MS, fade);
    drawWordmarkFilled(t);
  }
  if (virtualElapsedWordmark >= SK_TOTAL_MS) state_wordmark = "idle";
}

function updateAndDrawTagline() {
  if (state_tagline === "idle") {
    drawSignature(SIG_TOTAL_MS);
    return;
  }

  const now = millis();
  const dt = now - lastFrameTaglineMs;
  lastFrameTaglineMs = now;

  if (taglineDelayRemaining > 0) {
    taglineDelayRemaining -= dt;
    return; // ainda esperando o logo — não desenha nada da assinatura ainda
  }

  virtualElapsedTagline += dt * CONFIG.signatureSpeed;
  drawSignature(Math.min(virtualElapsedTagline, SIG_TOTAL_MS));
  if (virtualElapsedTagline >= SIG_TOTAL_MS) state_tagline = "idle";
}

function draw() {
  if (isTransparentBg()) {
    clear();
  } else {
    background(color(CONFIG.backgroundColor));
  }
  rectMode(CORNER);
  ellipseMode(CENTER);
  noTint();

  updateAndDrawWordmark();
  updateAndDrawTagline();
}

function mousePressed() {
  if (mouseX >= 0 && mouseX <= width && mouseY >= 0 && mouseY <= height) {
    restartAll();
  }
}

// Bang vindo do Pd (o loadbang do about_gramsci.pd, ou a marca do GRAMSCI nos
// helps): reinicia a animação. O gr.webview despacha o bang ao window.pd.onMessage;
// num navegador comum, sem o Pd, o handler nunca é chamado.
if (window.pd && window.pd.onMessage) {
  window.pd.onMessage(function (sel) {
    if (sel === "bang") restartAll();
  });
}

// Aproximação numérica de cubic-bezier(x1,y1,x2,y2).
function cubicBezierEasing(x1, y1, x2, y2) {
  function bezier(t, a, b) {
    const it = 1 - t;
    return 3 * it * it * t * a + 3 * it * t * t * b + t * t * t;
  }
  return function (t) {
    if (t <= 0) return 0;
    if (t >= 1) return 1;
    let lo = 0;
    let hi = 1;
    let mid = t;
    for (let i = 0; i < 20; i++) {
      mid = (lo + hi) / 2;
      const x = bezier(mid, x1, x2);
      if (x < t) lo = mid;
      else hi = mid;
    }
    return bezier(mid, y1, y2);
  };
}
