// usage: node svg2png.js in.svg out.png dpi  (renders the SVG at its mm size with Chromium)
const { chromium } = require('playwright');
const fs = require('fs');
(async () => {
  const [,, inp, out, dpi] = process.argv;
  const svg = fs.readFileSync(inp, 'utf8');
  const m = svg.match(/width="([\d.]+)mm"\s+height="([\d.]+)mm"/);
  const wmm = parseFloat(m[1]), hmm = parseFloat(m[2]);
  const px = d => Math.round(d / 25.4 * parseFloat(dpi));
  const b = await chromium.launch(); const p = await b.newPage({ viewport: { width: px(wmm), height: px(hmm) } });
  await p.setContent('<body style="margin:0;background:white"><img style="width:100vw;height:100vh;display:block" src="data:image/svg+xml;base64,' + Buffer.from(svg).toString('base64') + '">');
  await p.waitForTimeout(500);
  await p.screenshot({ path: out });
  await b.close();
})();
