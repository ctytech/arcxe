// SPDX-License-Identifier: MIT
// Khronos's WebGL conformance tests, run in a Chrome started by tests/browser/chrome.sh, from the suite's own
// runner page (registry.khronos.org): a new tab, its "run" for everything, and a line every half minute with the
// runner's own totals until they stop moving.
//   node conformance.mjs [version] [minutes] [result.json] [include]   version: 1.0.4 (WebGL 1) or 2.0.1; default 1.0.4, 60
// include: the runner's own "include", regular expressions with commas between them, for a part of the suite:
// conformance2 is what only WebGL 2 has (2.0.1 runs conformance, then dEQP's tests, which take hours, then that).
// The tab must stay in front: a tab in the background is given a frame a second. ARCXE_CDP as in cdp.mjs.
import fs from 'fs';
const base = process.env.ARCXE_CDP || 'http://127.0.0.1:9333';
const [version, minutes, outfile, include] = [process.argv[2] || '1.0.4', Number(process.argv[3] || 60), process.argv[4], process.argv[5]];
const t = await (await fetch(base + '/json/new?' + encodeURIComponent('https://registry.khronos.org/webgl/sdk/tests/webgl-conformance-tests.html?version=' + version + (include ? '&include=' + include : '')), { method: 'PUT' })).json();
const s = new WebSocket(t.webSocketDebuggerUrl); let id = 0; const wait = new Map();
await new Promise(ok => s.onopen = ok);
s.onmessage = m => { const d = JSON.parse(m.data); if (d.id && wait.has(d.id)) { wait.get(d.id)(d); wait.delete(d.id); } };
const call = (method, params = {}) => new Promise(ok => { const i = ++id; wait.set(i, ok); s.send(JSON.stringify({ id: i, method, params })); });
const ev = async e => (await call('Runtime.evaluate', { expression: e, returnByValue: true })).result?.result?.value;
await new Promise(r => setTimeout(r, 8000));
await call('Page.bringToFront');
console.log('start:', await ev(`(() => { const b = document.querySelector('#folder0 input[type=button], #folder0 button') || document.querySelector('input[type=button]'); b.click(); return b.value || 'clicked'; })()`));
const sum = fs.readFileSync(new URL('./conformance-summary.js', import.meta.url), 'utf8');
const end = Date.now() + minutes * 60000; let last = '', same = 0, v = {};
while (Date.now() < end) {
  await new Promise(r => setTimeout(r, 30000));
  try { v = JSON.parse(await ev(sum) || '{}'); } catch (e) { console.log('poll failed', String(e)); continue; }
  console.log(new Date().toISOString().slice(11, 19), v.top, '| pages', v.pagesDone, '| not clean', (v.bad || []).length);
  if (v.top === last) same++; else same = 0; last = v.top;
  if (same >= 6) break;
}
console.log('END', v.top); console.log((v.folders || []).join('\n')); console.log((v.bad || []).join('\n'));
if (outfile) fs.writeFileSync(outfile, JSON.stringify(v, null, 1));
s.close();
