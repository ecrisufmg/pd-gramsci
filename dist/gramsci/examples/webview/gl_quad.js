// Minimal WebGL helper: one full-view triangle and a fragment shader.
window.GlQuad = function (canvas) {
  const gl = canvas.getContext('webgl', { antialias: false });
  gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer());
  gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 3, -1, -1, 3]), gl.STATIC_DRAW);
  gl.enableVertexAttribArray(0);
  gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0);

  // Returns the program, or throws the compiler log
  function program(fragment) {
    const p = gl.createProgram();
    [[gl.VERTEX_SHADER, 'attribute vec2 a; void main() { gl_Position = vec4(a, 0.0, 1.0); }'],
     [gl.FRAGMENT_SHADER, fragment]].forEach(([type, code]) => {
      const s = gl.createShader(type);
      gl.shaderSource(s, code);
      gl.compileShader(s);
      if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s));
      gl.attachShader(p, s);
    });
    gl.bindAttribLocation(p, 0, 'a');
    gl.linkProgram(p);
    return p;
  }

  // uniforms: numbers or arrays of 2 or 3; `res` is always set
  function draw(p, uniforms) {
    gl.viewport(0, 0, canvas.width, canvas.height);
    gl.useProgram(p);
    const all = Object.assign({ res: [canvas.width, canvas.height] }, uniforms);
    for (const name in all) {
      const v = all[name], u = gl.getUniformLocation(p, name);
      if (typeof v === 'number') gl.uniform1f(u, v);
      else gl['uniform' + v.length + 'fv'](u, v);
    }
    gl.drawArrays(gl.TRIANGLES, 0, 3);
  }

  function loop(fn) {
    let last = performance.now(), time = 0;
    requestAnimationFrame(function frame(now) {
      const dt = Math.min(0.1, (now - last) / 1000);
      last = now;
      time += dt;
      if (canvas.width !== canvas.clientWidth || canvas.height !== canvas.clientHeight) {
        canvas.width = canvas.clientWidth;
        canvas.height = canvas.clientHeight;
      }
      fn(time, dt);
      requestAnimationFrame(frame);
    });
  }
  return { gl, program, draw, loop };
};
