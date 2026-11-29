// SPDX-License-Identifier: MIT
// A loop that is left three ways (continue, break and return in one body) in a WebGL 2 shader, with the value as an
// attribute to a fragment function, as an attribute to a vertex function and as a uniform; each drawn for -0.5 and for
// 1.5 and read back. The function gives the value negated: the colours wanted are 159 and 32 in red ("want"); a
// function that leaves the loop wrongly gives 1.0, which is 191. It is dEQP's
// functions.control_flow.mixed_return_break_continue, which found a break dropped by Mesa's SPIR-V front end
// (docs/HOW-IT-WORKS.md, "A browser's GPU process on the card"). For node cdp.mjs eval about:blank "$(cat control-flow.js)".
(() => {
  const c = document.createElement('canvas'); c.width = c.height = 4;
  const gl = c.getContext('webgl2'); if (!gl) return 'no webgl2';
  const F = `float func (float a)
  {
    int i;
    for (i = 0; i < 6; i++)
    {
      if (i == 0) continue;
      else if (i == 1) { }
      else if (i == 3) break;
      else return a;
      a = -a;
    }
    return 1.0;
  }`;
  const sh = (t, s) => { const o = gl.createShader(t); gl.shaderSource(o, s); gl.compileShader(o); if (!gl.getShaderParameter(o, gl.COMPILE_STATUS)) throw gl.getShaderInfoLog(o); return o; };
  const run = (vs, fs, v) => { const p = gl.createProgram(); gl.attachShader(p, sh(gl.VERTEX_SHADER, vs)); gl.attachShader(p, sh(gl.FRAGMENT_SHADER, fs)); gl.bindAttribLocation(p, 0, 'pos'); gl.bindAttribLocation(p, 1, 'in0'); gl.linkProgram(p);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) return gl.getProgramInfoLog(p); gl.useProgram(p);
    const b = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, b); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1,-1, 3,-1, -1,3]), gl.STATIC_DRAW);
    gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0); gl.disableVertexAttribArray(1); gl.vertexAttrib1f(1, v);
    const u = gl.getUniformLocation(p, 'u0'); if (u) gl.uniform1f(u, v);
    gl.clearColor(0,0,0,0); gl.clear(gl.COLOR_BUFFER_BIT); gl.drawArrays(gl.TRIANGLES, 0, 3);
    const px = new Uint8Array(4); gl.readPixels(1, 1, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px); return Array.from(px).join(','); };
  // the result goes out as a colour: r = out*0.25+0.5 (so -1.5..1.5 fits), expected for in -0.5: 0.5 -> 0.625 -> 159; for 1.5: -1.5 -> 0.125 -> 32
  const vsA = `#version 300 es
  in vec2 pos; in float in0; out float v0; void main(){ v0 = in0; gl_Position = vec4(pos,0,1); }`;
  const fsA = `#version 300 es
  precision mediump float; in float v0; out vec4 o; ${F}
  void main(){ float r = func(v0); o = vec4(r*0.25+0.5, 0.0, 1.0, 1.0); }`;
  const vsB = `#version 300 es
  precision mediump float; in vec2 pos; in float in0; out float v0; ${F}
  void main(){ v0 = func(in0); gl_Position = vec4(pos,0,1); }`;
  const fsB = `#version 300 es
  precision mediump float; in float v0; out vec4 o; void main(){ o = vec4(v0*0.25+0.5, 0.0, 1.0, 1.0); }`;
  const fsU = `#version 300 es
  precision mediump float; uniform float u0; out vec4 o; ${F}
  void main(){ float r = func(u0); o = vec4(r*0.25+0.5, 0.0, 1.0, 1.0); }`;
  const vsU = `#version 300 es
  in vec2 pos; void main(){ gl_Position = vec4(pos,0,1); }`;
  const out = {};
  try { out.frag = [run(vsA, fsA, -0.5), run(vsA, fsA, 1.5)]; out.vert = [run(vsB, fsB, -0.5), run(vsB, fsB, 1.5)]; out.uni = [run(vsU, fsU, -0.5), run(vsU, fsU, 1.5)]; } catch (e) { out.err = String(e); }
  out.want = ['159,0,255,255', '32,0,255,255'];
  out.ok = ['frag', 'vert', 'uni'].every(k => out[k] && out[k].join() === out.want.join());
  return JSON.stringify(out);
})()
