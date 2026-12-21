import test from 'node:test';
import assert from 'node:assert/strict';
import { createClipboardHarness, createFakeClock, deferred, flushMicrotasks } from './clipboard-harness.mjs';

const path = '/api/sessions/A%2FB%20C/clipboard';
const response = (data, status = 200) => ({
  ok: status === 200, status, async text() { return JSON.stringify(data); },
});

function viewer(t, opts = {}) {
  const clock = createFakeClock();
  t.after(clock.restore);
  const pc = new EventTarget();
  pc.connectionState = 'connected';
  const h = createClipboardHarness({ host: { clipboardSync: 'x11' }, session: { id: 'A/B C', pc }, ...opts });
  h.transfer.refreshClipboardButton();
  return {
    ...h, clock, pc,
    toolbar: h.els.get('pullClipboard'),
    text: h.els.get('transferToastText'),
    action: h.els.get('transferToastAction'),
    fields: () => h.els.get('transferToast').children.filter(c => c.className?.includes('toastClipField')),
    connection(state) {
      pc.connectionState = state;
      pc.dispatchEvent(new Event('connectionstatechange'));
    },
  };
}

test('X11 copy or cut offers an explicit pull, with no polling or implicit clipboard reads', async (t) => {
  const h = viewer(t);
  let reads = 0;
  navigator.clipboard.read = navigator.clipboard.readText = async () => { reads++; };
  h.setFetchHandler(() => response({ text: '远端文本 🚀' }));
  h.transfer.noteRemoteClipboardAction();
  await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'unsolicited' });
  await h.transfer.handleRemoteMessage({ type: 'clipboard-text', fetch: true });
  await h.clock.advance(5000);
  assert.equal(await h.transfer.syncClipboardBeforePaste(), true); // remote-internal paste
  assert.equal(h.fetchCalls.length, 0);
  assert.equal(h.writeCalls.length, 0);
  assert.equal(reads, 0);
  assert.equal(h.action.textContent, 'Get remote clipboard');
  h.action.onclick();
  await flushMicrotasks(20);
  assert.deepEqual(h.fetchCalls.map(c => [c.method, c.url]), [['GET', path]]);
  assert.deepEqual(h.writeCalls, ['远端文本 🚀']);
  assert.equal(h.text.textContent, 'Copied to local clipboard');
  await h.clock.advance(60000);
  assert.equal(h.fetchCalls.length, 1);
  assert.equal(reads, 0);
});

test('X11 reasserts identical text, accepts native HTML paste, and supports toolbar pull', async (t) => {
  const h = viewer(t);
  assert.equal(h.toolbar.hidden, false);
  h.setLocalText('重复粘贴');
  const sync = h.transfer.syncClipboardBeforePaste;
  assert.equal(await sync(), true);
  assert.equal(await sync(), true);
  const html = { html: '<b>hello</b>', text: 'hello' };
  assert.equal(await sync(Promise.resolve({ kind: 'html', ...html })), true);
  assert.deepEqual(h.fetchCalls.map(c => [c.method, c.url, c.body]), [
    ['POST', path, { text: '重复粘贴' }],
    ['POST', path, { text: '重复粘贴' }],
    ['POST', path, html],
  ]);
  h.setFetchHandler(() => response({ text: 'right-click copy' }));
  h.toolbar.focus();
  await h.toolbar.onclick();
  assert.deepEqual(h.writeCalls, ['right-click copy']);
  assert.equal(document.activeElement, h.stage);
});

test('X11 permission denial shows manual copy and paste controls without injecting a stale paste', async (t) => {
  const h = viewer(t);
  h.setWriteHandler(async () => { throw new Error('NotAllowedError'); });
  h.setFetchHandler(() => response({ text: 'select this' }));
  await h.toolbar.onclick();
  const [copy] = h.fields();
  assert.equal(copy.value, 'select this');
  assert.equal(copy.selected, true);
  copy.dispatchEvent('copy', { clipboardData: { setData: (type, s) => assert.equal(s, 'select this') } });
  assert.equal(copy.value, '');
  navigator.clipboard.read = async () => { throw new Error('NotAllowedError'); };
  assert.equal(await h.transfer.syncClipboardBeforePaste(), false);
  assert.equal(h.action.textContent, 'Paste');
  assert.equal(h.fetchCalls.length, 1);
  h.action.onclick();
  h.fields()[0].dispatchEvent('paste', {
    clipboardData: { getData: type => type === 'text/plain' ? 'manual' : '' },
  });
  await flushMicrotasks(20);
  assert.equal(h.fetchCalls[1].url, path);
  assert.deepEqual(h.fetchCalls[1].body, { text: 'manual' });
  assert.match(h.text.textContent, /Ctrl\+V/);
  assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
  assert.equal(h.fetchCalls.length, 2);
});

test('X11 discards late pulls on blur and never pastes after a failed or disconnected POST', async (t) => {
  const h = viewer(t);
  const gate = deferred();
  h.setFetchHandler(() => gate.promise);
  const pull = h.toolbar.onclick();
  await flushMicrotasks();
  h.blur();
  assert.equal(h.fetchCalls[0].signal.aborted, true);
  h.show();
  gate.resolve(response({ text: 'stale' }));
  await pull;
  assert.deepEqual(h.writeCalls, []);
  h.setFetchHandler(() => response({ error: 'Clipboard write failed.' }, 400));
  h.setLocalText('hello');
  assert.equal(await h.transfer.syncClipboardBeforePaste(), false);
  const post = deferred();
  h.setFetchHandler(() => post.promise);
  const paste = h.transfer.syncClipboardBeforePaste();
  await flushMicrotasks(16);
  h.connection('disconnected');
  assert.equal(h.fetchCalls[2].signal.aborted, true);
  h.connection('connected');
  post.resolve(response({}));
  assert.equal(await paste, false);
  assert.equal(await h.transfer.syncClipboardBeforePaste({ kind: 'empty' }), false);
  assert.equal(h.action.textContent, 'Paste');
});

test('X11 disconnect invalidates outstanding reads, buttons and manual fields even after reconnect', async (t) => {
  const h = viewer(t, { clipboard: null });
  h.transfer.noteRemoteClipboardAction();
  const stale = h.action.onclick;
  const gate = deferred();
  h.setFetchHandler(() => gate.promise);
  const pull = h.toolbar.onclick();
  await flushMicrotasks();
  h.connection('disconnected');
  assert.equal(h.toolbar.hidden, true);
  assert.equal(h.fetchCalls[0].signal.aborted, true);
  assert.equal(await h.transfer.syncClipboardBeforePaste({ kind: 'text', text: 'private' }), false);
  h.connection('connected');
  stale();
  gate.resolve(response({ text: 'stale' }));
  await pull;
  assert.equal(h.fetchCalls.length, 1);
  assert.equal(h.fields().length, 0);
  h.setFetchHandler(() => response({ text: 'current' }));
  await h.toolbar.onclick();
  const [field] = h.fields();
  assert.equal(field.value, 'current');
  h.connection('failed');
  assert.equal(field.value, '');
  assert.equal(h.fields().length, 0);
});

test('X11 stale GET and native paste results cannot cross sessions or clear a local clipboard', async (t) => {
  const h = viewer(t);
  const gate = deferred();
  const native = deferred();
  h.setFetchHandler(() => gate.promise);
  const pull = h.toolbar.onclick();
  const paste = h.transfer.syncClipboardBeforePaste(native.promise);
  await flushMicrotasks();
  h.setSession({ id: 'second', pc: h.pc });
  h.transfer.refreshClipboardButton();
  gate.resolve(response({ text: 'stale' }));
  native.resolve({ kind: 'text', text: 'stale' });
  await pull;
  assert.equal(await paste, false);
  assert.equal(h.fetchCalls.length, 1);
  for (const res of [response({ text: '' }), response({ error: 'no text' }, 422)]) {
    h.setFetchHandler(() => res);
    await h.toolbar.onclick();
    assert.equal(h.text.textContent, 'No text on the remote clipboard');
    assert.equal(h.fetchCalls.at(-1).url, '/api/sessions/second/clipboard');
  }
  assert.deepEqual(h.writeCalls, []);
});

test('X11 file pastes and drops commit only to the original connected session', async (t) => {
  const h = viewer(t);
  const files = [new File(['test'], 'sample.txt')];
  const drop = () => h.emitWindow('drop', {
    preventDefault() {},
    target: { closest: () => ({ dataset: { dest: 'clipboard' } }) },
    dataTransfer: { types: ['Files'], files },
  });
  assert.equal(await h.transfer.syncClipboardBeforePaste({ kind: 'files', files }), true);
  drop();
  await flushMicrotasks(24);
  assert.deepEqual(h.fetchCalls.map(c => [c.url, c.method, c.body.files.length]), [
    [path, 'POST', 1], [path, 'POST', 1],
  ]);
  const completions = [];
  h.setXhrHandler((_, finish) => completions.push(finish));
  drop();
  const paste = h.transfer.syncClipboardBeforePaste({ kind: 'files', files });
  await flushMicrotasks(24);
  assert.equal(completions.length, 2);
  h.setSession({ id: 'new', pc: h.pc });
  completions.forEach(finish => finish());
  assert.equal(await paste, false);
  await flushMicrotasks(24);
  assert.equal(h.fetchCalls.length, 2);
});

test('non-X11 viewers keep the legacy path and hide the toolbar pull action', async (t) => {
  const h = viewer(t, { host: { platform: 'windows' } });
  assert.equal(h.toolbar.hidden, true);
  await h.toolbar.onclick();
  h.setLocalText('same');
  await h.transfer.syncClipboardBeforePaste();
  await h.transfer.syncClipboardBeforePaste();
  assert.deepEqual(h.fetchCalls.map(c => c.url), ['/api/clipboard']);
});
