import assert from 'node:assert/strict';
import {mock, test} from 'node:test';
import type {BrowserWindow} from 'electron';
import type {Request} from '../shared/request';
import {peersRequests} from '../shared/peers';
import {registerPeers, tailscaleLoginUrl, type PeersNative} from './peers';

type Handler = (window: BrowserWindow, ...args: unknown[]) => Promise<unknown>;

const idleSnapshot = JSON.stringify({
  now: 0,
  node: {running: false, startError: null, notice: null},
  tailscale: {
    mode: 'off', hostname: '', sshRouting: false, applying: false, notice: null, systemDetected: false, ready: false,
    builtin: {state: 'stopped', text: 'Stopped', tone: 'faint', hasAuthUrl: false},
    system: {text: 'off', tone: 'faint'}, systemOff: true,
  },
  peers: [], nearby: [], remoteSessions: [], sharedFolders: [], grants: [], resources: [], screen: {kind: 'panel'},
});

function harness(native: Partial<PeersNative>) {
  const handlers = new Map<string, Handler>();
  const clipboard: string[] = [];
  const folders = ['C:\\shared', 'C:\\other'];
  registerPeers(((request: Request<unknown[]>, run: Handler) => {
    handlers.set(request.channel, run);
  }) as never, native as PeersNative, 'C:\\data', {
    chooseFolder: async () => folders.shift() ?? null,
    openExternal: async () => {},
    writeClipboard: text => { clipboard.push(text); },
  });
  const window = {} as BrowserWindow;
  const callFrom = (win: BrowserWindow, name: keyof typeof peersRequests, ...args: unknown[]) => {
    const handler = handlers.get(peersRequests[name].channel);
    assert.ok(handler, `missing handler for ${name}`);
    return handler(win, ...args);
  };
  const call = (name: keyof typeof peersRequests, ...args: unknown[]) => callFrom(window, name, ...args);
  return {handlers, clipboard, window, call, callFrom};
}

test('peer keys reach the host clipboard through the registered handler', async () => {
  const key = 'a'.repeat(64);
  const {clipboard, call} = harness({});
  await call('peersCopyKey', key);
  assert.deepEqual(clipboard, [key]);
});

test('a grant may only share the single, window-bound folder picker result', async () => {
  const key = 'a'.repeat(64);
  const tokenGrant = (resource: string) => ({
    peer: key, resource, permission: 'view', ttlHours: 1, reshare: false, futureSessions: false, sshConfirmed: false,
  });
  const issueGrant = mock.fn(async (_dataDir: string, _input: string, _folder: string | null) => idleSnapshot);
  const {call, callFrom, window} = harness({peersIssueGrant: issueGrant});

  await assert.rejects(call('peersIssueGrant', tokenGrant('folder')), /Choose a folder to share first/);
  await assert.rejects(call('peersIssueGrant', tokenGrant('pick-unknown')), /Choose a folder to share first/);
  assert.equal(issueGrant.mock.callCount(), 0);

  const picked = await call('peersChooseFolder') as {token: string; folder: string};
  assert.equal(picked.folder, 'C:\\shared');
  assert.match(picked.token, /^pick-[0-9a-f-]{36}$/);

  await call('peersIssueGrant', tokenGrant(picked.token));
  assert.equal(issueGrant.mock.callCount(), 1);
  assert.equal(issueGrant.mock.calls[0]!.arguments[2], 'C:\\shared');
  assert.deepEqual(JSON.parse(issueGrant.mock.calls[0]!.arguments[1] as string), tokenGrant('folder'));

  // A picker token is consumed on first use and cannot be replayed.
  await assert.rejects(call('peersIssueGrant', tokenGrant(picked.token)), /Choose a folder to share first/);
  assert.equal(issueGrant.mock.callCount(), 1);

  const other = await call('peersChooseFolder') as {token: string; folder: string};
  const otherWindow = {} as BrowserWindow;
  await assert.rejects(callFrom(otherWindow, 'peersIssueGrant', tokenGrant(other.token)), /Choose a folder to share first/);
  assert.equal(issueGrant.mock.callCount(), 1);
  await assert.rejects(callFrom(window, 'peersIssueGrant', tokenGrant(other.token)), /Choose a folder to share first/);

  await call('peersIssueGrant', tokenGrant('{"Prompt":{}}'));
  assert.equal(issueGrant.mock.callCount(), 2);
  assert.equal(issueGrant.mock.calls[1]!.arguments[2], null);
});

test('a picker token expires without ever reaching the native layer', async () => {
  mock.timers.enable({apis: ['Date'], now: 1_000});
  try {
    const key = 'a'.repeat(64);
    const issueGrant = mock.fn(async () => idleSnapshot);
    const {call} = harness({peersIssueGrant: issueGrant});
    const picked = await call('peersChooseFolder') as {token: string};
    mock.timers.tick(10 * 60_000 + 1);
    await assert.rejects(call('peersIssueGrant', {
      peer: key, resource: picked.token, permission: 'view', ttlHours: 1, reshare: false, futureSessions: false, sshConfirmed: false,
    }), /Choose a folder to share first/);
    assert.equal(issueGrant.mock.callCount(), 0);
  } finally {
    mock.timers.reset();
  }
});

test('only an https Tailscale login link is opened or copied', () => {
  assert.equal(tailscaleLoginUrl('https://login.tailscale.com/a/abc'), 'https://login.tailscale.com/a/abc');
  for (const bad of [null, undefined, '', 'http://login.tailscale.com/a/abc', 'javascript:alert(1)', 'not a url']) {
    assert.throws(() => tailscaleLoginUrl(bad), /sign-in link/, String(bad));
  }
});
