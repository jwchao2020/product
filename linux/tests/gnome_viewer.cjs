// Use only in the isolated GNOME test session with gnome_target.py.
const {chromium} = require('playwright');
const assert = require('node:assert/strict');
const fs = require('node:fs');
async function run() {
  assert.equal(process.env.WAYLAND_DISPLAY, 'wayland-test');
  assert(!process.env.DISPLAY);
  const url = 'http://127.0.0.1:17553';
  const status = await (await fetch(url + '/api/status')).json();
  assert(status.screenRecording);
  assert.deepEqual(status.displays.map(d => [d.pixelWidth,d.pixelHeight]), [[1280,720]]);
  const browser = await chromium.launch({executablePath: process.env.CHROMIUM});
  try {
    const page = await browser.newPage({viewport:{width:1280,height:720}});
    await page.goto(url);
    const color = channel => page.waitForFunction(channel => {
      const v = document.querySelector('#screen');
      if (!v || v.readyState < 2 || !document.querySelector('#connection').hidden) return false;
      const ctx = document.createElement('canvas').getContext('2d');
      ctx.drawImage(v, v.videoWidth/2, v.videoHeight/2, 1, 1, 0, 0, 1, 1);
      const rgb = ctx.getImageData(0,0,1,1).data;
      return rgb[channel] > 175 && rgb[1-channel] < 90;
    }, channel, {timeout:8000});
    await color(0);
    assert((await page.title()).includes('共产'));
    await page.waitForTimeout(500);
    await page.mouse.click(384,432);
    await color(1);
    await page.keyboard.press('Shift+a', {delay:60});
    await page.keyboard.press('7');
    await page.mouse.wheel(0,100);
    await page.waitForTimeout(250);
    await page.mouse.click(960,360,{button:'right'});
    await page.waitForTimeout(400);
    const state = await (await fetch(url + '/api/status')).json();
    assert(state.sessions.some(s => s.capture === 'pipewire' && s.framesEncoded > 0));
    const events = fs.readFileSync('events.log','utf8');
    const video = await page.locator('#screen').evaluate(v =>
      [v.videoWidth,v.videoHeight,v.getVideoPlaybackQuality().totalVideoFrames]);
    console.log('Video', video, 'red -> green', events);
    assert(video[2] >= 2);
    for (const text of ['button 1 384 432','button 3 960 360','text A7','release 38','wheel'])
      assert(events.includes(text), text);
  } finally { await browser.close(); }
}
run().catch(e=>{console.error(e);process.exitCode=1;});
