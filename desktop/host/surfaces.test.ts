import assert from 'node:assert/strict';
import {mock, test} from 'node:test';
import type {BrowserWindow} from 'electron';
import type {Request} from '../shared/request';
import {externalLink, registerSurfaces, type SurfacesNative} from './surfaces';

type Handler = (window: BrowserWindow, ...args: unknown[]) => Promise<unknown>;

const entry = JSON.stringify({
  uri: 'surface://docs/1', name: 'a.pdf', server: 'docs', mode: 'document', width: 1, height: 1,
  shared: false, version: 0, problem: null,
});

function setup(native: Partial<SurfacesNative>, chooseFile: () => Promise<string | null>) {
  const handlers = new Map<string, Handler>();
  const openExternal = mock.fn(async (_url: string) => {});
  registerSurfaces(<Args extends unknown[]>(request: Request<Args>, run: (window: BrowserWindow, ...args: Args) => Promise<unknown>) => {
    handlers.set(request.channel, async (window, ...args) => run(window, ...request.parse(args)));
  }, native as SurfacesNative, '/data', {chooseFile, openExternal});
  const call = (channel: string, ...args: unknown[]) => handlers.get(`omgui:${channel}`)!({} as BrowserWindow, ...args);
  return {call, openExternal};
}

test('files open only from the host dialog, with its path, and a cancelled dialog opens nothing', async () => {
  const surfacesOpenFile = mock.fn(async (_dir: string, _session: string | null, _path: string) => entry);
  let chosen: string | null = null;
  const {call} = setup({surfacesOpenFile}, async () => chosen);

  assert.equal(await call('surfacesOpenFile', 'local-session'), null);
  assert.equal(surfacesOpenFile.mock.callCount(), 0);

  chosen = '/home/me/a.pdf';
  assert.equal((await call('surfacesOpenFile', 'local-session') as {uri: string}).uri, 'surface://docs/1');
  assert.deepEqual(surfacesOpenFile.mock.calls[0]!.arguments, ['/data', 'local-session', '/home/me/a.pdf']);
  await assert.rejects(call('surfacesOpenFile', 'local-session', '/etc/passwd'), /expects 1 arguments/);
});

test('document links open in the browser only for web and mail addresses the host looked up', async () => {
  let url: string | null = 'https://example.com/a b';
  const surfacesLinkUrl = mock.fn(async () => url);
  const {call, openExternal} = setup({surfacesLinkUrl}, async () => null);

  await call('surfacesOpenLink', null, 'surface://docs/1', 0, 2, 1);
  assert.deepEqual(openExternal.mock.calls.map(c => c.arguments), [['https://example.com/a%20b']]);
  for (const bad of ['file:///C:/Windows/notepad.exe', 'javascript:alert(1)', 'ms-settings:', null]) {
    url = bad;
    await assert.rejects(call('surfacesOpenLink', null, 'surface://docs/1', 0, 2, 1), /does not lead to a web page/);
  }
  assert.equal(openExternal.mock.callCount(), 1);
  assert.equal(externalLink('mailto:me@example.com'), 'mailto:me@example.com');
});

test('frames and pages reach the renderer as bytes, input as validated JSON, and the password stays optional', async () => {
  const picture = Buffer.from([1, 2, 3, 4]);
  const surfacesFrame = mock.fn(async () => ({generation: 3, width: 2, height: 1, mime: 'image/png', data: picture, problem: null}));
  const surfacesInput = mock.fn(async (_d: string, _s: string | null, _u: string, _i: string) => {});
  const surfacesConnect = mock.fn(async (_d: string, _s: string | null, _a: string, _p: string | null) => entry);
  const {call} = setup({surfacesFrame, surfacesInput, surfacesConnect}, async () => null);

  const frame = await call('surfacesFrame', null, 'surface://vm/1', null, 0) as {data: Uint8Array; generation: number};
  assert.equal(frame.generation, 3);
  assert.ok(frame.data instanceof Uint8Array && !(frame.data instanceof Buffer));
  assert.deepEqual([...frame.data], [1, 2, 3, 4]);

  await call('surfacesInput', 's1', 'surface://vm/1', {kind: 'text', text: 'hi'});
  assert.deepEqual(JSON.parse(surfacesInput.mock.calls[0]!.arguments[3]), {kind: 'text', text: 'hi'});

  await call('surfacesConnect', null, ' localhost:5900 ', '');
  assert.deepEqual(surfacesConnect.mock.calls[0]!.arguments, ['/data', null, 'localhost:5900', null]);
});
