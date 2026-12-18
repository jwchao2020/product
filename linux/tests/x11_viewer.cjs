// Opt-in integration check. Uses the real pointer and keyboard on an idle X11 session.
const { chromium } = require('playwright');
const { execFileSync, spawn } = require('node:child_process');
const assert = require('node:assert/strict');
const path = require('node:path');
const { setTimeout: delay } = require('node:timers/promises');

async function run() {
  const url = 'http://127.0.0.1:' + Number(process.argv[2] || 17442);
  const monitors = execFileSync('xrandr', ['--listmonitors'], {encoding:'utf8'});
  const { displays } = await (await fetch(url + '/api/status')).json();
  assert(displays.length);
  const browser = await chromium.launch({executablePath: process.env.CHROMIUM});
  try {
    for (const d of displays) {
      const line = monitors.split('\n').find(l => l.trim().split(/\s+/)[1]?.replace(/^[+*]+/, '') === d.id);
      const [, ox, oy] = line.match(/\+(\d+)\+(\d+)/);
      const target = spawn('python3', [path.join(__dirname,'x11_target.py'),
        +ox + Math.floor(d.width/2), +oy + Math.floor(d.height/2)], {env:{...process.env,XMODIFIERS:'@im=none'},stdio:['ignore','pipe','inherit']});
      const events = [];
      target.stdout.on('data', chunk => events.push(...chunk.toString().trim().split('\n')));
      const page = await browser.newPage({ viewport: { width: 1280, height: 800 } });
      try {
        page.on("pageerror", e => console.log(e.message));
        await page.goto(url + '/display/' + encodeURIComponent(d.id));
        const color = channel => page.waitForFunction(channel => {
          const v = document.querySelector('#screen');
          if (!v || v.readyState < 2) return false;
          const ctx = document.createElement('canvas').getContext('2d');
          ctx.drawImage(v, v.videoWidth/2-20, v.videoHeight/2+18, 1, 1, 0, 0, 1, 1);
          const rgb = ctx.getImageData(0,0,1,1).data;
          return rgb[channel] > 175 && rgb[1-channel] < 90;
        }, channel, {timeout: 7000});
        await color(0);
        assert((await page.title()).includes('共产'));
        await page.waitForFunction(() => document.querySelector('#connection').hidden);
        await delay(400);
        await page.mouse.click(640,400);
        await color(1);
        assert(events.includes('click'));
        await delay(200);
        assert(events.includes('focus'));
        const id=execFileSync("xprop",["-root","_NET_ACTIVE_WINDOW"],{encoding:"utf8"}).trim().split(" ").pop();
        assert(execFileSync("xprop",["-id",id,"WM_NAME"],{encoding:"utf8"}).includes("TailRemote X11 test"));
        await page.keyboard.press('Shift+a', {delay:70});
        await page.keyboard.press('7');
        await page.mouse.wheel(0,100);
        await delay(250);
        await page.mouse.click(640,400,{button:'right'});
        await delay(250);
        const stats = await page.locator('#screen').evaluate(v => [v.videoWidth,v.videoHeight,v.getVideoPlaybackQuality().totalVideoFrames]);
        console.log(d.id, stats, events);
        for (const name of ['click','shift-a','release','text','wheel','right']) assert(events.includes(name),name);
      } finally {
        target.kill();
        await page.close();
      }
    }
  } finally { await browser.close(); }
}
run().catch(e => { console.error(e); process.exitCode = 1; });
