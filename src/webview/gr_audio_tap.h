// Script injected by the webview host when the object has signal channels (@out N, @in N). It expects
// window.__grAudio = {in: N, out: M}. With out > 0, whatever the page connects to the speakers is posted to
// the host instead. With in > 0, the host calls window.__grAudioIn() with the signal from Pure Data, which
// the page gets as a WebAudio node from pd.audio.input(context).
// macOS (WKWebView) and Linux (WebKitGTK) post objects through window.webkit.messageHandlers.pd; Windows (WebView2) posts the string
// "AUDIO <id> <rate> <base64>" through window.chrome.webview.
// On Windows the audio is handled by AudioWorklets (the audio thread keeps the signal continuous even when the page
// is busy; a ScriptProcessor runs on the page's main thread and drops samples at the 128-frame boundaries). They
// need a secure context (file:, https:, localhost); a page without one (HTML loaded as a string) falls back to the
// ScriptProcessor.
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

  // AudioWorklet processors, as modules made from a Blob
  var useWorklet = !!wv && !!window.AudioWorkletNode && window.isSecureContext !== false;
  var TAP_CODE = "class T extends AudioWorkletProcessor{constructor(o){super();this.n=o.processorOptions.n;this.size=2048;" +
    "this.buf=new Float32Array(this.size*this.n);this.fill=0;this.peak=0;}" +
    "process(inp){var x=inp[0],n=this.n,b=this.buf,f=this.fill;" +
    "for(var c=0;c<n;c++){var ch=x&&x[c];if(!ch){for(var i=0;i<128;i++)b[(f+i)*n+c]=0;continue;}" +
    "for(var i=0;i<128;i++){var v=ch[i];b[(f+i)*n+c]=v;var a=v<0?-v:v;if(a>this.peak)this.peak=a;}}" +
    "this.fill=f+128;if(this.fill>=this.size){this.port.postMessage({buf:b.buffer,peak:this.peak},[b.buffer]);" +
    "this.buf=new Float32Array(this.size*n);this.fill=0;this.peak=0;}return true;}}registerProcessor('gr-tap',T);";
  var IN_CODE = "class I extends AudioWorkletProcessor{constructor(o){super();this.n=o.processorOptions.n;this.rate=48000;" +
    "this.blocks=[];this.pos=0;this.frames=0;this.playing=false;var s=this;" +
    "this.port.onmessage=function(e){var b=e.data.block,n=s.n;s.rate=e.data.rate;s.blocks.push(b);s.frames+=b.length/n;" +
    "while(s.frames>s.rate/4){s.frames-=s.blocks.shift().length/n-Math.floor(s.pos);s.pos=0;}};}" +
    "process(inp,out){var o=out[0],n=this.n,len=o[0].length,target=this.rate*0.08;" +
    "if(!this.playing&&this.frames>=target)this.playing=true;" +
    "var drift=Math.max(-1,Math.min(1,(this.frames-target)/target))*0.004,step=this.rate/sampleRate*(1+drift);" +
    "for(var i=0;i<len;i++){while(this.blocks.length&&this.pos>=this.blocks[0].length/n)this.pos-=this.blocks.shift().length/n;" +
    "if(!this.playing||!this.blocks.length){this.playing=false;for(var z=0;z<n;z++)o[z][i]=0;continue;}" +
    "var fl=Math.floor(this.pos),fr=this.pos-fl,at=fl*n,bl=this.blocks[0],nx=bl,no=at;" +
    "if(at+n<bl.length)no=at+n;else if(this.blocks.length>1){nx=this.blocks[1];no=0;}" +
    "for(var k=0;k<n;k++)o[k][i]=bl[at+k]+fr*(nx[no+k]-bl[at+k]);this.pos+=step;this.frames-=step;}" +
    "return true;}}registerProcessor('gr-in',I);";
  var moduleUrls = {};
  function workletModule(ctx, name, code) {
    var key = name;
    var url = moduleUrls[key] || (moduleUrls[key] = URL.createObjectURL(new Blob([code], {type: 'text/javascript'})));
    return ctx.audioWorklet.addModule(url);
  }

  function base64(f32) {
    var u8 = new Uint8Array(f32.buffer), s = '';
    for (var i = 0; i < u8.length; i += 8192) s += String.fromCharCode.apply(null, u8.subarray(i, i + 8192));
    return btoa(s);
  }

  // page to Pure Data: one node per context, in place of its destination
  function scriptTap(ctx, t, n, id) {
    var proc = ctx.createScriptProcessor(2048, n, 1), quiet = 0;
    proc.onaudioprocess = function (e) {
      var len = e.inputBuffer.length, out = new Float32Array(len * n), peak = 0;
      for (var c = 0; c < n; c++) {
        var x = e.inputBuffer.getChannelData(c);
        for (var i = 0; i < len; i++) { out[i * n + c] = x[i]; peak = Math.max(peak, Math.abs(x[i])); }
      }
      quiet = peak > 0 ? 0 : quiet + 1;
      if (quiet < 8) post(id, ctx.sampleRate, base64(out));
    };
    connect.call(t, proc);
    connect.call(proc, ctx.destination);   // the processor outputs silence, but only runs while connected
  }

  function workletTap(ctx, t, n, id) {
    workletModule(ctx, 'tap', TAP_CODE).then(function () {
      var w = new AudioWorkletNode(ctx, 'gr-tap', {numberOfInputs: 1, numberOfOutputs: 1, outputChannelCount: [1],
        channelCount: n, channelCountMode: 'explicit', channelInterpretation: n > 2 ? 'discrete' : 'speakers',
        processorOptions: {n: n}});
      var quiet = 0;
      w.port.onmessage = function (e) {
        quiet = e.data.peak > 0 ? 0 : quiet + 1;
        if (quiet < 8) post(id, ctx.sampleRate, base64(new Float32Array(e.data.buf)));
      };
      connect.call(t, w);
      connect.call(w, ctx.destination);    // silent, but a node only runs while it reaches the destination
    }).catch(function () { scriptTap(ctx, t, n, id); });
  }

  function tapOf(ctx) {
    var t = taps.get(ctx);
    if (t) return t;
    var n = cfg.out, id = frameId + '.' + (contexts++);
    t = ctx.createGain();
    t.channelCount = n; t.channelCountMode = 'explicit';
    t.channelInterpretation = n > 2 ? 'discrete' : 'speakers';
    taps.set(ctx, t);
    if (useWorklet && ctx.audioWorklet) workletTap(ctx, t, n, id);
    else scriptTap(ctx, t, n, id);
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
      if (q.port) { q.port.postMessage({block: block.slice(), rate: rate}); return; }
      q.blocks.push(block);
      q.frames += block.length / cfg.in;
      while (q.frames > rate / 4) {   // too far behind: drop the oldest
        q.frames -= q.blocks.shift().length / cfg.in - Math.floor(q.pos);
        q.pos = 0;
      }
    });
  };

  function scriptInput(ctx, q, n, out) {
    var node = ctx.createScriptProcessor(1024, 1, n);
    node.onaudioprocess = function (e) {
      var len = e.outputBuffer.length, chans = [];
      for (var c = 0; c < n; c++) chans.push(e.outputBuffer.getChannelData(c));
      var target = sourceRate * 0.08;
      if (!q.playing && q.frames >= target) q.playing = true;
      var drift = Math.max(-1, Math.min(1, (q.frames - target) / target)) * 0.004;
      var step = sourceRate / ctx.sampleRate * (1 + drift);
      for (var i = 0; i < len; i++) {
        while (q.blocks.length && q.pos >= q.blocks[0].length / n) q.pos -= q.blocks.shift().length / n;
        if (!q.playing || !q.blocks.length) {
          q.playing = false;
          for (var z = 0; z < n; z++) chans[z][i] = 0;
          continue;
        }
        var fl = Math.floor(q.pos), fr = q.pos - fl, at = fl * n, bl = q.blocks[0], nx = bl, no = at;   // linear interpolation
        if (at + n < bl.length) no = at + n;
        else if (q.blocks.length > 1) { nx = q.blocks[1]; no = 0; }
        for (var k = 0; k < n; k++) chans[k][i] = bl[at + k] + fr * (nx[no + k] - bl[at + k]);
        q.pos += step;
        q.frames -= step;
      }
    };
    connect.call(node, out);
    return node;
  }

  function inputOf(ctx) {
    var node = inputs.get(ctx);
    if (node) return node;
    if (!(cfg.in > 0)) throw new Error('create the object with @in N to receive audio');
    var n = cfg.in, q = {blocks: [], frames: 0, pos: 0, playing: false, port: null};
    node = ctx.createGain();
    node.channelCountMode = 'max'; node.channelInterpretation = 'discrete';
    // what the page gets; the processor (a worklet or a ScriptProcessor) feeds it
    var silent = ctx.createGain();   // keeps the processor running even if the page only analyses the node
    silent.gain.value = 0;
    connect.call(silent, ctx.destination);
    var viaScript = function () {
      var proc = scriptInput(ctx, q, n, node);
      connect.call(proc, silent);
      queues.push(q);
    };
    if (useWorklet && ctx.audioWorklet) {
      workletModule(ctx, 'in', IN_CODE).then(function () {
        var w = new AudioWorkletNode(ctx, 'gr-in', {numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [n],
          processorOptions: {n: n}});
        q.port = w.port;
        connect.call(w, node);
        connect.call(w, silent);
        queues.push(q);
      }).catch(viaScript);
    } else {
      viaScript();
    }
    inputs.set(ctx, node);
    return node;
  }

  window.pd = window.pd || {};
  window.pd.audio = {inChannels: cfg.in, outChannels: cfg.out, input: inputOf};
})();
)JS";
