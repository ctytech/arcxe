// SPDX-License-Identifier: MIT
// WebCodecs' VideoEncoder with a hardware encoder asked for: 90 moving pictures of 1280 x 720 drawn on a canvas,
// encoded to H.264 and to H.265 at 3 Mbit/s, the chunks decoded again (in software where the browser has it) and
// one picture of each compared with what was drawn. H.264 is asked for in the "quality" latency mode: in
// "realtime" Chrome asks VideoToolbox for its low-latency rate control, which VideoToolbox refuses on a Mac
// without Apple's own hardware encoder, whatever encoder is there (the third entry shows that it does). The page must be of a secure origin (a file will do):
// node cdp.mjs eval file:///tmp/blank.html "$(cat video-encode.js)". With the card's encoder in the browser's GPU
// process (ARCXE_VIDEO_LOG=1 in its environment) each configuration shows as "encoder session" in the browser's log.
(async () => {
  const W = 1280, H = 720, N = 90, CHECK = 60, out = {};
  const canvas = new OffscreenCanvas(W, H), g = canvas.getContext('2d', { willReadFrequently: true });
  const draw = i => {
    g.fillStyle = '#204060'; g.fillRect(0, 0, W, H);
    for (let k = 0; k < 6; k++) { g.fillStyle = `hsl(${k * 60 + i * 2}, 70%, 50%)`; g.fillRect(40 + k * 200 + i * 2, 100 + 40 * Math.sin((i + k * 9) / 8), 150, 300); }
    g.fillStyle = '#fff'; g.font = '80px sans-serif'; g.fillText('picture ' + i, 380, 600);
  };
  for (const [name, codec, latencyMode] of [['h264', 'avc1.640028', 'quality'], ['h265', 'hvc1.1.6.L120.90', 'realtime'], ['h264 realtime', 'avc1.640028', 'realtime']]) {
    const config = { codec, width: W, height: H, bitrate: 3_000_000, framerate: 30, hardwareAcceleration: 'prefer-hardware', latencyMode };
    const r = out[name] = {};
    try {
      r.supported = (await VideoEncoder.isConfigSupported(config)).supported;
      if (!r.supported) continue;
      const chunks = []; let description = null, error = null, reference = null;
      const encoder = new VideoEncoder({ output: (c, meta) => { chunks.push(c); if (meta?.decoderConfig?.description) description = meta.decoderConfig; }, error: e => { error = String(e); } });
      encoder.configure(config);
      await new Promise(ok => setTimeout(ok, 1200));
      if (encoder.state !== 'configured') { r.error = error; continue; }
      for (let i = 0; i < N; i++) {
        draw(i);
        if (i === CHECK) reference = g.getImageData(0, 0, W, H).data;
        const frame = new VideoFrame(canvas, { timestamp: i * 33333, duration: 33333 });
        encoder.encode(frame, { keyFrame: i % 45 === 0 }); frame.close();
        if (encoder.encodeQueueSize > 4) await new Promise(ok => setTimeout(ok, 5));
      }
      await encoder.flush(); encoder.close();
      r.chunks = chunks.length; r.keys = chunks.filter(c => c.type === 'key').length;
      r.kbps = Math.round(chunks.reduce((a, c) => a + c.byteLength, 0) * 8 / (N / 30) / 1000);
      r.error = error;
      // decoded again, and picture CHECK compared with what was drawn
      let decoded = 0, difference = null, derror = null;
      const decoder = new VideoDecoder({ output: f => { if (decoded++ === CHECK) { g.drawImage(f, 0, 0); const d = g.getImageData(0, 0, W, H).data; let s = 0; for (let p = 0; p < d.length; p += 4) s += Math.abs(d[p] - reference[p]) + Math.abs(d[p + 1] - reference[p + 1]) + Math.abs(d[p + 2] - reference[p + 2]); difference = +(s / (d.length / 4 * 3)).toFixed(2); } f.close(); }, error: e => { derror = String(e); } });
      const dconfig = { ...(description || { codec, codedWidth: W, codedHeight: H }), hardwareAcceleration: name.startsWith('h264') ? 'prefer-software' : 'no-preference' };
      if ((await VideoDecoder.isConfigSupported(dconfig)).supported) {
        decoder.configure(dconfig); for (const c of chunks) decoder.decode(c); await decoder.flush(); decoder.close();
        r.decoded = decoded; r.meanDifferenceOf255 = difference; r.decodeError = derror;
      } else r.decoded = 'no decoder for it';
    } catch (e) { r.exception = String(e); }
  }
  return JSON.stringify(out);
})()
