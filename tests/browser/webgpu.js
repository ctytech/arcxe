// SPDX-License-Identifier: MIT
// A WebGPU adapter and device, a triangle drawn into a texture and read back, and a kernel that writes 1,024
// values: what the adapter says it is, the corner pixels, and how many values are wrong (0). Needs a page of a
// secure origin: node cdp.mjs eval https://example.com/ "$(cat webgpu.js)".
(async () => {
  if (!navigator.gpu) return 'no navigator.gpu';
  const adapter = await navigator.gpu.requestAdapter();
  if (!adapter) return 'no adapter';
  const info = adapter.info || {};
  const device = await adapter.requestDevice();
  const errors = [];
  device.addEventListener('uncapturederror', e => errors.push(String(e.error.message).slice(0, 300)));
  const W = 64, H = 64;
  const tex = device.createTexture({ size: [W, H], format: 'rgba8unorm', usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC });
  const mod = device.createShaderModule({ code: `
    struct V { @builtin(position) p: vec4f, @location(0) c: vec3f };
    @vertex fn vs(@builtin(vertex_index) i: u32) -> V {
      var pos = array<vec2f, 3>(vec2f(-1, -1), vec2f(1, -1), vec2f(0, 1));
      var col = array<vec3f, 3>(vec3f(1, 0, 0), vec3f(0, 1, 0), vec3f(0, 0, 1));
      var o: V; o.p = vec4f(pos[i], 0, 1); o.c = col[i]; return o; }
    @fragment fn fs(v: V) -> @location(0) vec4f { return vec4f(v.c, 1); }` });
  const pipe = device.createRenderPipeline({ layout: 'auto', vertex: { module: mod, entryPoint: 'vs' },
    fragment: { module: mod, entryPoint: 'fs', targets: [{ format: 'rgba8unorm' }] } });
  const enc = device.createCommandEncoder();
  const pass = enc.beginRenderPass({ colorAttachments: [{ view: tex.createView(), clearValue: { r: 0.25, g: 0.5, b: 0.75, a: 1 }, loadOp: 'clear', storeOp: 'store' }] });
  pass.setPipeline(pipe); pass.draw(3); pass.end();
  const buf = device.createBuffer({ size: W * H * 4, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
  enc.copyTextureToBuffer({ texture: tex }, { buffer: buf, bytesPerRow: W * 4 }, [W, H]);
  device.queue.submit([enc.finish()]);
  await buf.mapAsync(GPUMapMode.READ);
  const px = new Uint8Array(buf.getMappedRange());
  const at = (x, y) => Array.from(px.slice(4 * (y * W + x), 4 * (y * W + x) + 4));
  let covered = 0; for (let i = 0; i < W * H; i++) if (!(px[4*i] === 64 && px[4*i+1] === 128 && px[4*i+2] === 191)) covered++;
  // a compute pass too
  const cmod = device.createShaderModule({ code: `@group(0) @binding(0) var<storage, read_write> d: array<u32>;
    @compute @workgroup_size(64) fn main(@builtin(global_invocation_id) id: vec3u) { d[id.x] = id.x * id.x + 7u; }` });
  const cpipe = device.createComputePipeline({ layout: 'auto', compute: { module: cmod, entryPoint: 'main' } });
  const sbuf = device.createBuffer({ size: 1024 * 4, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC });
  const rbuf = device.createBuffer({ size: 1024 * 4, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
  const bg = device.createBindGroup({ layout: cpipe.getBindGroupLayout(0), entries: [{ binding: 0, resource: { buffer: sbuf } }] });
  const e2 = device.createCommandEncoder(); const cp = e2.beginComputePass(); cp.setPipeline(cpipe); cp.setBindGroup(0, bg); cp.dispatchWorkgroups(16); cp.end();
  e2.copyBufferToBuffer(sbuf, 0, rbuf, 0, 4096); device.queue.submit([e2.finish()]);
  await rbuf.mapAsync(GPUMapMode.READ);
  const u = new Uint32Array(rbuf.getMappedRange()); let bad = 0; for (let i = 0; i < 1024; i++) if (u[i] !== i * i + 7) bad++;
  return JSON.stringify({ vendor: info.vendor, architecture: info.architecture, device: info.device, description: info.description,
    corner: at(0, 0), bottomleft: at(1, 62), bottomright: at(62, 62), covered, computeWrong: bad, errors,
    features: [...adapter.features].length, maxTex: adapter.limits.maxTextureDimension2D });
})()
