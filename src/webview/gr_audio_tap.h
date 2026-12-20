// Script injected by the webview host when the object has signal channels (@out N, @in N). It expects
// window.__grAudio = {in: N, out: M}. With out > 0, whatever the page connects to the speakers is posted to
// the host instead. With in > 0, the host calls window.__grAudioIn() with the signal from Pure Data, which
// the page gets as a WebAudio node from pd.audio.input(context).
// macOS (WKWebView) and Linux (WebKitGTK) post objects through window.webkit.messageHandlers.pd; Windows (WebView2) posts the string
// "AUDIO <id> <rate> <base64>" through window.chrome.webview.
#pragma once

static const char* const GR_AUDIO_TAP_JS = R"JS(
(function () {
  var AC = window.AudioContext || window.webkitAudioContext;
  var cfg = window.__grAudio;
  var wk = window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.pd;
  var wv = window.chrome && window.chrome.webview;
  if (!AC || !cfg || !(wk || wv)) return;
  function post(id, rate, data) {
    if (wk) wk.postMessage({type: 'audio', id: id, rate: rate, data: data});
    else wv.postMessage('AUDIO ' + id + ' ' + rate + ' ' + data);
  }
  var connect = AudioNode.prototype.connect, disconnect = AudioNode.prototype.disconnect;
  var taps = new WeakMap(), inputs = new WeakMap(), queues = [];
  var frameId = Math.floor(Math.random() * 1e9), contexts = 0;

  function base64(f32) {
    var u8 = new Uint8Array(f32.buffer), s = '';
    for (var i = 0; i < u8.length; i += 8192) s += String.fromCharCode.apply(null, u8.subarray(i, i + 8192));
    return btoa(s);
  }

  // page to Pure Data: one node per context, in place of its destination
  function tapOf(ctx) {
    var t = taps.get(ctx);
    if (t) return t;
    var n = cfg.out;
    t = ctx.createGain();
    var proc = ctx.createScriptProcessor(2048, n, 1);
    var id = frameId + '.' + (contexts++), quiet = 0;
    proc.onaudioprocess = function (e) {
      var len = e.inputBuffer.length, out = new Float32Array(len * n), peak = 0;
      for (var c = 0; c < n; c++) {
        var x = e.inputBuffer.getChannelData(c);
        for (var i = 0; i < len; i++) { out[i * n + c] = x[i]; peak = Math.max(peak, Math.abs(x[i])); }
      }
      quiet = peak > 0 ? 0 : quiet + 1;
      if (quiet < 8) post(id, ctx.sampleRate, base64(out));
    };
    t.channelCount = n; t.channelCountMode = 'explicit';
    t.channelInterpretation = n > 2 ? 'discrete' : 'speakers';
    connect.call(t, proc);
    connect.call(proc, ctx.destination);   // the processor outputs silence, but only runs while connected
    taps.set(ctx, t);
    return t;
  }

  if (cfg.out > 0) {
    AudioNode.prototype.connect = function (target) {
      if (target && this.context && target === this.context.destination) {
        var args = Array.prototype.slice.call(arguments);
        args[0] = tapOf(this.context);
        args.length = Math.min(args.length, 2);
        connect.apply(this, args);
        return target;
      }
      return connect.apply(this, arguments);
    };
    AudioNode.prototype.disconnect = function (target) {
      if (target && this.context && target === this.context.destination) {
        return disconnect.call(this, tapOf(this.context));
      }
      return disconnect.apply(this, arguments);
    };

    // <audio> and <video>: only sources the page is allowed to read (otherwise WebKit would give silence)
    var media = null, hooked = new WeakSet();
    var hook = function (el) {
      if (hooked.has(el)) return;
      var src = el.currentSrc || el.src;
      if (!src) return;
      var own = /^(blob:|data:)/.test(src) || (location.protocol === 'file:' && /^file:/.test(src)) ||
                new URL(src, location.href).origin === location.origin || el.crossOrigin !== null;
      if (!own) return;
      hooked.add(el);
      try {
        media = media || new AC();
        media.createMediaElementSource(el).connect(media.destination);
        media.resume();
      } catch (e) {}
    };
    document.addEventListener('playing', function (e) { hook(e.target); }, true);
    var play = HTMLMediaElement.prototype.play;
    HTMLMediaElement.prototype.play = function () {
      var el = this;
      el.addEventListener('playing', function () { hook(el); }, {once: true});
      return play.apply(el, arguments);
    };
  }

  // Pure Data to page: each node keeps its own queue, read at the context's rate
  var sourceRate = 48000;
  window.__grAudioIn = function (b64, rate) {
    var bin = atob(b64), u8 = new Uint8Array(bin.length);
    for (var i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i);
    var block = new Float32Array(u8.buffer);
    sourceRate = rate;
    queues.forEach(function (q) {
      q.blocks.push(block);
      q.frames += block.length / cfg.in;
      while (q.frames > rate / 4) {   // too far behind: drop the oldest
        q.frames -= q.blocks.shift().length / cfg.in - Math.floor(q.pos);
        q.pos = 0;
      }
    });
  };

  function inputOf(ctx) {
    var node = inputs.get(ctx);
    if (node) return node;
    if (!(cfg.in > 0)) throw new Error('create the object with @in N to receive audio');
    var n = cfg.in, q = {blocks: [], frames: 0, pos: 0, playing: false};
    node = ctx.createScriptProcessor(1024, 1, n);
    node.onaudioprocess = function (e) {
      var len = e.outputBuffer.length, out = [];
      for (var c = 0; c < n; c++) out.push(e.outputBuffer.getChannelData(c));
      var target = sourceRate * 0.08;
      if (!q.playing && q.frames >= target) q.playing = true;
      var drift = Math.max(-1, Math.min(1, (q.frames - target) / target)) * 0.004;
      var step = sourceRate / ctx.sampleRate * (1 + drift);
      for (var i = 0; i < len; i++) {
        while (q.blocks.length && q.pos >= q.blocks[0].length / n) q.pos -= q.blocks.shift().length / n;
        if (!q.playing || !q.blocks.length) {
          q.playing = false;
          for (var z = 0; z < n; z++) out[z][i] = 0;
          continue;
        }
        var at = Math.floor(q.pos) * n;
        for (var k = 0; k < n; k++) out[k][i] = q.blocks[0][at + k];
        q.pos += step;
        q.frames -= step;
      }
    };
    var silent = ctx.createGain();   // keeps the node running even if the page only analyses it
    silent.gain.value = 0;
    connect.call(node, silent);
    connect.call(silent, ctx.destination);
    queues.push(q);
    inputs.set(ctx, node);
    return node;
  }

  window.pd = window.pd || {};
  window.pd.audio = {inChannels: cfg.in, outChannels: cfg.out, input: inputOf};
})();
)JS";
