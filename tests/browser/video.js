// SPDX-License-Identifier: MIT
// A video played for five seconds (the browser decodes it on the processor; its frames are composited on the card),
// then a frame of it loaded into a WebGL texture and read back: its size, how many frames were decoded and dropped,
// and two pixels of the middle. The page must be of a secure origin, and the video one that may be read from
// another origin: node cdp.mjs eval https://example.org/ "$(cat video.js)".
new Promise(done => {
  const v = document.createElement('video'); v.muted = true; v.autoplay = true; v.playsInline = true; v.crossOrigin = 'anonymous';
  v.src = 'https://interactive-examples.mdn.mozilla.net/media/cc0-videos/flower.mp4';
  v.style.width = '640px'; document.body.appendChild(v);
  let frames = 0; const t0 = performance.now();
  const tick = () => { frames++; if (performance.now() - t0 < 5000) v.requestVideoFrameCallback(tick); };
  v.requestVideoFrameCallback(tick);
  v.onerror = () => done('video error ' + (v.error && v.error.message));
  setTimeout(() => {
    const q = v.getVideoPlaybackQuality ? v.getVideoPlaybackQuality() : {};
    // a frame of the video into a WebGL texture and back: the GPU's own copy of it
    let px = 'n/a';
    try {
      const c = document.createElement('canvas'); c.width = 64; c.height = 36; const gl = c.getContext('webgl');
      const tex = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, tex);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, v);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      const fb = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, fb); gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
      const p = new Uint8Array(4 * 4); gl.readPixels(v.videoWidth >> 1, v.videoHeight >> 1, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, p); px = Array.from(p.slice(0, 8)).join(',') + ' err ' + gl.getError();
    } catch (e) { px = 'error ' + e; }
    done(JSON.stringify({ size: v.videoWidth + 'x' + v.videoHeight, time: v.currentTime.toFixed(2), framesSeen: frames, decoded: q.totalVideoFrames, dropped: q.droppedVideoFrames, centrePixels: px }));
  }, 6000);
})
