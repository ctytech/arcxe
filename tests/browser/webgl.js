// SPDX-License-Identifier: MIT
// A triangle with a colour at each corner in a WebGL 1 and in a WebGL 2 context, read back: the clear colour in a corner
// (64 128 191), the three corners' colours, how many of 4,096 pixels the triangle covers, and what the context says
// it is drawn by. For node cdp.mjs eval about:blank "$(cat webgl.js)".
(() => {
  const out = {};
  for (const kind of ['webgl', 'webgl2']) {
    const c = document.createElement('canvas'); c.width = 64; c.height = 64; document.body.appendChild(c);
    const gl = c.getContext(kind, {preserveDrawingBuffer: true});
    if (!gl) { out[kind] = 'no context'; continue; }
    const v2 = kind === 'webgl2';
    const vs = gl.createShader(gl.VERTEX_SHADER);
    gl.shaderSource(vs, v2 ? '#version 300 es\nin vec2 p; in vec3 c; out vec3 v; void main(){ v=c; gl_Position=vec4(p,0.,1.); }'
                           : 'attribute vec2 p; attribute vec3 c; varying vec3 v; void main(){ v=c; gl_Position=vec4(p,0.,1.); }');
    gl.compileShader(vs);
    const fs = gl.createShader(gl.FRAGMENT_SHADER);
    gl.shaderSource(fs, v2 ? '#version 300 es\nprecision mediump float; in vec3 v; out vec4 o; void main(){ o=vec4(v,1.); }'
                           : 'precision mediump float; varying vec3 v; void main(){ gl_FragColor=vec4(v,1.); }');
    gl.compileShader(fs);
    const pr = gl.createProgram(); gl.attachShader(pr, vs); gl.attachShader(pr, fs); gl.linkProgram(pr);
    if (!gl.getProgramParameter(pr, gl.LINK_STATUS)) { out[kind] = 'link: ' + gl.getProgramInfoLog(pr) + gl.getShaderInfoLog(vs) + gl.getShaderInfoLog(fs); continue; }
    gl.useProgram(pr);
    const b = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, b);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1,-1,1,0,0, 1,-1,0,1,0, 0,1,0,0,1]), gl.STATIC_DRAW);
    const lp = gl.getAttribLocation(pr, 'p'), lc = gl.getAttribLocation(pr, 'c');
    gl.enableVertexAttribArray(lp); gl.vertexAttribPointer(lp, 2, gl.FLOAT, false, 20, 0);
    gl.enableVertexAttribArray(lc); gl.vertexAttribPointer(lc, 3, gl.FLOAT, false, 20, 8);
    gl.clearColor(0.25, 0.5, 0.75, 1); gl.clear(gl.COLOR_BUFFER_BIT);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    const px = new Uint8Array(4 * 64 * 64); gl.readPixels(0, 0, 64, 64, gl.RGBA, gl.UNSIGNED_BYTE, px);
    const at = (x, y) => Array.from(px.slice(4 * (y * 64 + x), 4 * (y * 64 + x) + 4));
    let covered = 0; for (let i = 0; i < 64 * 64; i++) if (!(px[4*i] === 64 && px[4*i+1] === 128 && px[4*i+2] === 191)) covered++;
    const dbg = gl.getExtension('WEBGL_debug_renderer_info');
    out[kind] = { err: gl.getError(), corner: at(0, 63), centre: at(32, 20), bottomleft: at(1, 0), bottomright: at(62, 0), covered,
                  renderer: dbg ? gl.getParameter(dbg.UNMASKED_RENDERER_WEBGL) : gl.getParameter(gl.RENDERER), version: gl.getParameter(gl.VERSION),
                  maxTex: gl.getParameter(gl.MAX_TEXTURE_SIZE), exts: gl.getSupportedExtensions().length };
  }
  return JSON.stringify(out, null, 1);
})()
