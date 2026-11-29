// SPDX-License-Identifier: MIT
// What the conformance runner's page says so far: its total, and every test page that is not clean. An expression
// for the runner's tab (tests/browser/conformance.mjs). What an "include" left out the runner counts as skipped and
// as failed; it is not counted here.
(() => { const rows = (document.getElementById('results')||document.body).innerText.split('\n').filter(l => /\((Passed|Failed|Timeout|Skipped)/.test(l));
  const top = rows[0]; const pages = rows.filter(l => /\.html/.test(l) && !/Skipped: /.test(l));
  const bad = pages.filter(l => /Failed:|Timeout/.test(l)).map(l => l.replace(/ in [0-9.]+ ms\)/, ')').slice(0, 120));
  const folders = rows.filter(l => !/\.html/.test(l) && /Failed:|Timeout/.test(l) && !/Skipped: /.test(l)).map(l => l.slice(0, 110));
  return JSON.stringify({ top, pagesDone: pages.length, bad, folders }, null, 1); })()
