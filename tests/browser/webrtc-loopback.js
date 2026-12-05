// SPDX-License-Identifier: MIT
// A call's video in one page: a moving canvas sent from one RTCPeerConnection to another, H.264 or H.265 asked
// for, and after five seconds what the browser says of its encoder and decoder (their names, how many pictures).
// CODEC is replaced by the caller: node cdp.mjs eval file:///tmp/blank.html "$(sed s/CODEC/H264/ webrtc-loopback.js)".
(async () => {
  const canvas = document.createElement('canvas'); canvas.width = 1280; canvas.height = 720; document.body.appendChild(canvas);
  const g = canvas.getContext('2d'); let i = 0;
  const timer = setInterval(() => { g.fillStyle = '#103050'; g.fillRect(0, 0, 1280, 720); g.fillStyle = `hsl(${i * 3}, 70%, 50%)`; g.fillRect(100 + (i * 5) % 900, 200, 250, 300); g.fillStyle = '#fff'; g.font = '70px sans-serif'; g.fillText('picture ' + i++, 400, 620); }, 33);
  const a = new RTCPeerConnection(), b = new RTCPeerConnection();
  // (a candidate that comes before the other side has its description is kept until it has)
  const ready = { a: false, b: false }, kept = { a: [], b: [] };
  const give = (pc, name, c) => ready[name] ? pc.addIceCandidate(c).catch(() => {}) : kept[name].push(c);
  a.onicecandidate = e => e.candidate && give(b, 'b', e.candidate); b.onicecandidate = e => e.candidate && give(a, 'a', e.candidate);
  const got = new Promise(ok => { b.ontrack = e => { const v = document.createElement('video'); v.muted = true; v.autoplay = true; v.srcObject = e.streams[0]; document.body.appendChild(v); ok(v); }; });
  const sender = a.addTrack(canvas.captureStream(30).getVideoTracks()[0], new MediaStream());
  const wanted = RTCRtpSender.getCapabilities('video').codecs.filter(c => c.mimeType.toLowerCase() === 'video/CODEC'.toLowerCase());
  if (!wanted.length) { clearInterval(timer); return JSON.stringify({ error: 'the browser offers no CODEC for sending' }); }
  a.getTransceivers()[0].setCodecPreferences(wanted);
  await a.setLocalDescription(await a.createOffer()); await b.setRemoteDescription(a.localDescription);
  await b.setLocalDescription(await b.createAnswer()); await a.setRemoteDescription(b.localDescription);
  ready.a = ready.b = true;
  for (const c of kept.b) await b.addIceCandidate(c).catch(() => {});
  for (const c of kept.a) await a.addIceCandidate(c).catch(() => {});
  await got;
  for (let w = 0; w < 50 && a.iceConnectionState !== 'connected' && a.iceConnectionState !== 'completed'; w++) await new Promise(ok => setTimeout(ok, 100));
  await new Promise(ok => setTimeout(ok, 5000));
  const out = { ice: a.iceConnectionState, visible: document.visibilityState, drawn: i };
  for (const r of (await a.getStats()).values()) if (r.type === 'outbound-rtp') Object.assign(out, { encoder: r.encoderImplementation, powerEfficientEncoder: r.powerEfficientEncoder, framesEncoded: r.framesEncoded, keyFramesEncoded: r.keyFramesEncoded, size: r.frameWidth + 'x' + r.frameHeight, kbit: Math.round(r.bytesSent * 8 / 5000) });
  for (const r of (await b.getStats()).values()) if (r.type === 'inbound-rtp') Object.assign(out, { decoder: r.decoderImplementation, powerEfficientDecoder: r.powerEfficientDecoder, framesDecoded: r.framesDecoded, framesDropped: r.framesDropped });
  for (const r of (await a.getStats()).values()) if (r.type === 'codec' && !out.codec) out.codec = r.mimeType + ' ' + (r.sdpFmtpLine || '');
  clearInterval(timer); a.close(); b.close();
  return JSON.stringify(out);
})()
