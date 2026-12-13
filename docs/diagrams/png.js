// Renders an SVG to PNG with the pre-installed Playwright: node docs/diagrams/png.js <in.svg> <out.png> [scale]
const {chromium}=require('playwright');
(async()=>{const [,, i,o,s]=process.argv;const b=await chromium.launch();const p=await b.newPage({deviceScaleFactor:+s||1});
await p.goto('file://'+i);const el=await p.$('svg');await el.screenshot({path:o});await b.close();})();
