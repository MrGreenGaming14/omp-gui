import assert from 'node:assert/strict';
import {EventEmitter} from 'node:events';
import {test} from 'node:test';
import type {BrowserWindow} from 'electron';
import type {Request} from '../shared/request';
import type {VoiceStatus} from '../shared/voice';
import type {DesktopHandle} from './feature-host';
import {registerVoice, type VoiceNative} from './voice';

function harness(native: VoiceNative) {
  const handlers = new Map<string, (window: BrowserWindow, ...args: unknown[]) => Promise<unknown>>();
  const handle: DesktopHandle = <Args extends unknown[]>(request: Request<Args>, run: (window: BrowserWindow, ...args: Args) => Promise<unknown>) => {
    handlers.set(request.channel, (window, ...args) => run(window, ...request.parse(args)));
  };
  const takeMicrophone = registerVoice(handle, native, '/tmp/omgui-data');
  const call = (method: string, window: BrowserWindow, ...args: unknown[]) => {
    const handler = handlers.get(`omgui:${method}`);
    assert.ok(handler);
    return handler(window, ...args);
  };
  return {call, takeMicrophone};
}

function focusedWindow(): BrowserWindow {
  return {isFocused: () => true, webContents: new EventEmitter()} as unknown as BrowserWindow;
}

const session = 'orchard';
const token = '1'.repeat(32);
const ended: VoiceStatus = {
  phase: 'ended', started: true, voice: null, input: 0, output: 0, muted: false, mutePending: false,
  turns: [{role: 'assistant', turn: '1', text: 'Last words', isFinal: true}], error: null,
};

test('a status read failure ends voice and delivers completed speech only to the owning window', async () => {
  const {call} = harness({
    voiceAvailable: async () => true,
    voiceStart: async () => {},
    voiceStatus: async () => { throw new Error('Status unavailable'); },
    voiceMute: async () => {},
    voiceStop: async () => JSON.stringify(ended),
  });
  const owner = focusedWindow();
  const other = focusedWindow();
  await call('voiceStart', owner, session, token);
  assert.equal(await call('voiceStatus', other, session, token), null);
  assert.deepEqual(await call('voiceStatus', owner, session, token), {...ended, error: 'Status unavailable'});
  assert.equal(await call('voiceStop', owner, session, token), null);
});

test('only the connected voice owner can consume a single microphone grant', async () => {
  const owner = focusedWindow();
  const {call, takeMicrophone} = harness({
    voiceAvailable: async () => true,
    voiceStart: async () => {},
    voiceStatus: async () => JSON.stringify({...ended, phase: 'listening', sdpAnswer: 'answer'}),
    voiceMute: async () => {},
    voiceStop: async () => JSON.stringify(ended),
  });
  assert.throws(() => call('voiceStart', owner, session, token, ''), /Invalid live voice offer/);
  await call('voiceStart', owner, session, token, 'v=0\r\n');
  assert.equal(takeMicrophone(owner.webContents), false);
  await call('voiceStatus', owner, session, token);
  assert.equal(takeMicrophone(focusedWindow().webContents), false);
  assert.equal(takeMicrophone(owner.webContents), true);
  await call('voiceStatus', owner, session, token);
  assert.equal(takeMicrophone(owner.webContents), false);
  await call('voiceStop', owner, session, token);
  await call('voiceStart', owner, session, token);
  await call('voiceStatus', owner, session, token);
  assert.equal(takeMicrophone(owner.webContents), false);
});
