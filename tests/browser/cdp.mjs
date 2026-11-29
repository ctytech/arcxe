// SPDX-License-Identifier: MIT
// The DevTools protocol of a Chrome started by tests/browser/chrome.sh, through an SSH tunnel on this Mac's port 9333
// (ARCXE_CDP=http://host:port for another place). Node 22 or later (its own WebSocket and fetch); no packages.
//
//   node cdp.mjs gpu                       what chrome://gpu shows: devices, the renderer, each feature's state
//   node cdp.mjs eval <url> <javascript>   a new tab at the URL, the expression's value (a promise is awaited)
//   node cdp.mjs in <part of a URL> <javascript>        the same in a tab that is open
//   node cdp.mjs in <part of a URL> --shot <file.png>   that tab as the browser itself captures it
//   node cdp.mjs shot <url> <file.png>     a new tab at the URL, captured
// WAIT=<ms> is how long a new tab is given before the expression (default 3000); KEEP=1 leaves the tab open.
// The tests beside this file are expressions: node cdp.mjs eval about:blank "$(cat webgl.js)"
const mode = process.argv[2];
const base = process.env.ARCXE_CDP || 'http://127.0.0.1:9333';
async function ws(url) {
  const s = new WebSocket(url); let id = 0; const wait = new Map();
  await new Promise((ok, no) => { s.onopen = ok; s.onerror = e => no(new Error('ws')); });
  s.onmessage = m => { const d = JSON.parse(m.data); if (d.id && wait.has(d.id)) { wait.get(d.id)(d); wait.delete(d.id); } };
  return { call: (method, params = {}) => new Promise(ok => { const i = ++id; wait.set(i, ok); s.send(JSON.stringify({ id: i, method, params })); }), close: () => s.close() };
}
const ver = await (await fetch(base + '/json/version')).json();
if (mode === 'gpu') {
  const c = await ws(ver.webSocketDebuggerUrl);
  const r = await c.call('SystemInfo.getInfo');
  const g = r.result.gpu;
  console.log(JSON.stringify({ devices: g.devices, aux: g.auxAttributes, features: g.featureStatus, workarounds: g.driverBugWorkarounds }, null, 1));
  c.close();
} else if (mode === 'eval') {
  const t = await (await fetch(base + '/json/new?' + encodeURIComponent(process.argv[3]), { method: 'PUT' })).json();
  const c = await ws(t.webSocketDebuggerUrl);
  await c.call('Runtime.enable');
  await new Promise(r => setTimeout(r, Number(process.env.WAIT || 3000)));
  const r = await c.call('Runtime.evaluate', { expression: process.argv[4], awaitPromise: true, returnByValue: true });
  console.log(typeof r.result?.result?.value === 'string' ? r.result.result.value : JSON.stringify(r.result ?? r, null, 1));
  if (!process.env.KEEP) await fetch(base + '/json/close/' + t.id);
  c.close();
} else if (mode === 'in') {
  // in <url substring> <js>: evaluate in an open tab
  const tabs = await (await fetch(base + '/json')).json();
  const t = tabs.find(x => x.type === 'page' && x.url.includes(process.argv[3]));
  if (!t) { console.log('no tab', tabs.map(x => x.url)); process.exit(1); }
  const c = await ws(t.webSocketDebuggerUrl);
  if (process.argv[4] === '--shot') {
    await c.call('Page.bringToFront');
    const r = await c.call('Page.captureScreenshot', { format: 'png' });
    (await import('fs')).writeFileSync(process.argv[5], Buffer.from(r.result.data, 'base64')); console.log('wrote', process.argv[5]);
  } else {
    const r = await c.call('Runtime.evaluate', { expression: process.argv[4], awaitPromise: true, returnByValue: true });
    console.log(typeof r.result?.result?.value === 'string' ? r.result.result.value : JSON.stringify(r.result ?? r, null, 1));
  }
  c.close();
} else if (mode === 'shot') {
  const t = await (await fetch(base + '/json/new?' + encodeURIComponent(process.argv[3]), { method: 'PUT' })).json();
  const c = await ws(t.webSocketDebuggerUrl);
  await c.call('Page.enable');
  await new Promise(r => setTimeout(r, Number(process.env.WAIT || 4000)));
  const r = await c.call('Page.captureScreenshot', { format: 'png' });
  if (r.result?.data) { (await import('fs')).writeFileSync(process.argv[4], Buffer.from(r.result.data, 'base64')); console.log('wrote', process.argv[4]); } else console.log(JSON.stringify(r));
  if (!process.env.KEEP) await fetch(base + '/json/close/' + t.id);
  c.close();
}
