// SPDX-License-Identifier: MIT
// A 2D canvas with a filled circle, a gradient and text, read back at five places (the browser rasterizes it
// on the GPU). For node cdp.mjs eval about:blank "$(cat canvas2d.js)".
(() => {
  const c = document.createElement('canvas'); c.width = 256; c.height = 256; document.body.appendChild(c);
  const g = c.getContext('2d');
  g.fillStyle = '#204080'; g.fillRect(0, 0, 256, 256);
  g.fillStyle = 'rgb(255,128,0)'; g.beginPath(); g.arc(128, 128, 80, 0, 2 * Math.PI); g.fill();
  const grad = g.createLinearGradient(0, 0, 256, 0); grad.addColorStop(0, 'red'); grad.addColorStop(1, 'blue');
  g.fillStyle = grad; g.fillRect(0, 200, 256, 40);
  g.font = '24px sans-serif'; g.fillStyle = 'white'; g.fillText('ArcXe', 20, 40);
  const d = g.getImageData(0, 0, 256, 256).data; const at = (x, y) => Array.from(d.slice(4 * (y * 256 + x), 4 * (y * 256 + x) + 4));
  return JSON.stringify({ corner: at(2, 2), centre: at(128, 128), gradLeft: at(2, 220), gradRight: at(253, 220), gradMid: at(128, 220) });
})()
