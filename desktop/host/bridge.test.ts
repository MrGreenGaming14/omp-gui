import assert from 'node:assert/strict';
import {EventEmitter} from 'node:events';
import { mock, test } from 'node:test';
import { RENDERER_URL_ARG, SESSION_CHANGES_CHANNEL } from '../shared/ipc';
import { createFastRefreshBridge, createOmguiBridge, createSessionChangesBridge, shouldExposeOmguiBridge } from './bridge';

const rendererURL = 'file:///desktop/dist/renderer/index.html';
const trustedArgv = [`${RENDERER_URL_ARG}${rendererURL}`];

test('exposes desktop privileges only to the expected top-level renderer document', () => {
  assert.equal(shouldExposeOmguiBridge(true, rendererURL, trustedArgv), true);
  assert.equal(shouldExposeOmguiBridge(false, rendererURL, trustedArgv), false);
  assert.equal(shouldExposeOmguiBridge(true, rendererURL, []), false);
  for (const url of ['about:blank', `${rendererURL}?popup=true`, `${rendererURL}#popup`, 'file:///tmp/index.html']) {
    assert.equal(shouldExposeOmguiBridge(true, url, trustedArgv), false);
  }
});

test('ordinary renderer calls cannot invoke internal handshakes or source-only commands', () => {
  const api = createOmguiBridge({invoke: async () => assert.fail(), sendSync: () => assert.fail()}, () => true);
  for (const name of ['notesCloseReady', 'sessionChangesSnapshot', 'detachedGesture', 'toggleFastRefresh']) {
    assert.equal(Object.hasOwn(api, name), false, name);
  }
});

test('a detached gesture cannot authorize main-only operations, even when the popup would grant it', async () => {
  const borrow = mock.fn(() => true);
  const invoke = mock.fn(async () => {});
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail()}, () => false, borrow);
  await assert.rejects(api.deleteSession('local'), /user gesture/);
  await assert.rejects(api.readSessionImage('local', 'image.png'), /user gesture/);
  await assert.rejects(api.accountsSignOut({harness: 'omp', provider: 'anthropic'}, 'a'.repeat(32)), /user gesture/);
  assert.equal(borrow.mock.callCount(), 0);
  assert.equal(invoke.mock.callCount(), 0);
});

test('background mode and Quit require user activation and reject unexpected arguments', async () => {
  let active = false;
  const invoke = mock.fn(async () => {});
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail()}, () => active);
  await assert.rejects(api.setBackgroundMode(true), /user gesture/);
  await assert.rejects(api.quitApp(), /user gesture/);
  active = true;
  await assert.rejects(Reflect.apply(api.setBackgroundMode, undefined, ['false']), /Invalid background mode/);
  await assert.rejects(Reflect.apply(api.quitApp, undefined, [true]), /expects 0 arguments/);
  assert.equal(invoke.mock.callCount(), 0);
});

test('Fast Refresh requires a gesture and never accepts a renderer-supplied server or path', async () => {
  const invoke = mock.fn(async () => {});
  let active = false;
  const refresh = createFastRefreshBridge({invoke}, false, () => active);
  await assert.rejects(refresh.toggle(), /user gesture/);
  active = true;
  await assert.rejects(Reflect.apply(refresh.toggle, undefined, ['http://localhost:9000']), /expects 0 arguments/);
  assert.equal(invoke.mock.callCount(), 0);
  await refresh.toggle();
  assert.equal(invoke.mock.callCount(), 1);
});

test('copying retained output requires activation and the original session capability', async () => {
  let active = false;
  const invoke = mock.fn(async (_channel: string, _id: string, _callId: string) => ({status: 'copied'}));
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => active);
  await assert.rejects(api.copyFullOutput('session', 'session:9'), /requires a user gesture/);
  active = true;
  await assert.rejects(api.copyFullOutput('other', 'session:9'), /different session/);
  await assert.rejects(api.copyFullOutput('session', 'local://0.log'), /Invalid full output reference/);
  assert.equal(invoke.mock.callCount(), 0);
  await api.copyFullOutput('session', 'session:9');
  assert.deepEqual(invoke.mock.calls[0]?.arguments, ['omgui:copyFullOutput', 'session', 'session:9']);
});

test('starting live voice requires current user activation at every call', async () => {
  let active = false;
  const invoke = mock.fn(async () => {});
  const api = createOmguiBridge({ invoke, sendSync: () => assert.fail('Unexpected synchronous IPC') }, () => active);
  const start = () => api.voiceStart('local-session', '0123456789abcdef0123456789abcdef');

  await assert.rejects(start(), /requires a user gesture/);
  assert.equal(invoke.mock.callCount(), 0);

  active = true;
  await start();
  assert.equal(invoke.mock.callCount(), 1);

  active = false;
  await assert.rejects(start(), /requires a user gesture/);
  assert.equal(invoke.mock.callCount(), 1);
});

test('popup authorization cannot reach the host without a user gesture or a valid tile', () => {
  let active = false;
  const popupName = 'omgui-tile-chat-test';
  const sendSync = mock.fn(() => popupName);
  const api = createOmguiBridge({ invoke: async () => assert.fail('Unexpected asynchronous IPC'), sendSync }, () => active);

  assert.equal(api.authorizeTileWindow('chat'), null);
  assert.equal(sendSync.mock.callCount(), 0);

  active = true;
  assert.throws(() => Reflect.apply(api.authorizeTileWindow, undefined, ['file:///tmp/index.html']), /Invalid desktop tile/);
  assert.equal(sendSync.mock.callCount(), 0);
  assert.equal(api.authorizeTileWindow('chat'), popupName);
});

test('renderer-supplied profile paths are rejected before reaching privileged IPC', async () => {
  const invoke = mock.fn(async () => []);
  const api = createOmguiBridge({ invoke, sendSync: () => assert.fail('Unexpected synchronous IPC') }, () => true);
  await assert.rejects(Reflect.apply(api.listSessions, undefined, ['/tmp/other-profile']), /expects 0 arguments/);
  await assert.rejects(Reflect.apply(api.listSessionPins, undefined, ['/tmp/other-profile']), /expects 0 arguments/);
  await assert.rejects(Reflect.apply(api.setSessionPinned, undefined, ['local-session', false, '/tmp/other-profile']),
    /expects 2 arguments/);
  assert.equal(invoke.mock.callCount(), 0);
});

test('Notes validates workspace requests before passing them to privileged IPC', async () => {
  let active = false;
  const invoke = mock.fn(async () => null);
  const api = createOmguiBridge({ invoke, sendSync: () => assert.fail('Unexpected synchronous IPC') }, () => active);
  await assert.rejects(api.chooseNoteProject(), /requires a user gesture/);
  active = true;
  await assert.rejects(Reflect.apply(api.chooseNoteProject, undefined, ['/tmp/other-project']), /expects 0 arguments/);
  await assert.rejects(api.saveProjectNote('repo', 'a'.repeat(63) + '\n', 'note', true), /Invalid project note edit/);
  await assert.rejects(api.saveProjectNote('repo', 'a'.repeat(64), 'invalid: \uD800', false), /Invalid project note edit/);
  assert.equal(invoke.mock.callCount(), 0);
});

test('project tools reject paths, extra arguments and implicit shell actions before IPC', async () => {
  let active = false;
  const invoke = mock.fn(async () => {});
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail()}, () => active);
  const handle = '00000000-0000-4000-8000-000000000001';
  await assert.rejects(api.terminalStart('harbor', handle), /user gesture/);
  await assert.rejects(api.terminalSubmit('harbor', handle, 'pwd'), /user gesture/);
  active = true;
  await assert.rejects(api.terminalStart('harbor', '../bad'));
  await assert.rejects(api.terminalSubmit('harbor', handle, 'one\ntwo'));
  await assert.rejects(api.projectDiff('/tmp'));
  await assert.rejects(Reflect.apply(api.projectDiff, null, ['harbor', '/tmp']));
  await assert.rejects(api.readProjectFile('harbor', []));
  await assert.rejects(api.listProjectFiles('harbor', ['..']));
  await assert.rejects(api.searchProjectFiles('/tmp', 'calc.py'));
  await assert.rejects(api.searchProjectFiles('harbor', 'src/../calc.py'));
  await assert.rejects(Reflect.apply(api.searchProjectFiles, null, ['harbor', 'calc.py', '/tmp']));
  assert.equal(invoke.mock.callCount(), 0);
});

test('Jam rejects renderer-supplied paths before privileged IPC', async () => {
  const api = createOmguiBridge({
    invoke: async () => assert.fail('Invalid Jam request reached the host'),
    sendSync: () => assert.fail('Unexpected synchronous IPC'),
  }, () => false);
  await assert.rejects(api.jamSnapshot('local-session', '/tmp/other-profile', null, 0), /Invalid Jam revision/);
  await assert.rejects(api.jamSnapshot('local-session', 'root:12', null, 0), /Invalid Jam revision/);
  await assert.rejects(api.jamSnapshot('../other-session', null, null, 0), /Invalid session ID/);
  await assert.rejects(api.jamSnapshot('local-session', null, '../other-run', 0), /Invalid session ID/);
  for (const wait of [NaN, Infinity, -1, 0.5, 30_001, '25000']) {
    await assert.rejects(Reflect.apply(api.jamSnapshot, undefined, ['local-session', null, null, wait]), /Invalid Jam wait/);
  }
  await assert.rejects(api.jamAction('../other-session', {kind: 'resume', run: 'r1'}), /Invalid session ID/);
  await assert.rejects(Reflect.apply(api.jamAction, undefined, ['s', {kind: 'run', command: 'echo test'}]), /Unknown Jam action/);
  await assert.rejects(Reflect.apply(api.jamAction, undefined, ['s', {kind: 'read', ids: ['p4', null]}]), /Invalid Jam text/);
  const resolve = {kind: 'resolve', run: 'r1', incident: 1, action: 'skip'};
  await assert.rejects(Reflect.apply(api.jamAction, undefined, ['s', {...resolve, run: '../other-run'}]), /Invalid session ID/);
  for (const incident of [0, 1.5, 1_000_001, '1']) {
    await assert.rejects(Reflect.apply(api.jamAction, undefined, ['s', {...resolve, incident}]), /Invalid Jam incident ID/);
  }
  await assert.rejects(Reflect.apply(api.jamAction, undefined, ['s', {...resolve, action: 'cancel'}]), /Invalid Jam incident resolution/);
  for (const outcome of ['a'.repeat(257), 'a\0', null]) {
    await assert.rejects(Reflect.apply(api.jamAction, undefined, ['s', {...resolve, outcome}]), /Invalid Jam text/);
  }
});

test('Jam saves, runs and reviews require user input and reject invalid targets', async () => {
  const api = createOmguiBridge({
    invoke: async () => assert.fail('Unsafe request reached the host'),
    sendSync: () => assert.fail('Unexpected synchronous IPC'),
  }, () => false);
  const review = {kind: 'review', run: 'r1', path: 'gate', token: '0123456789abcdef', allow: true} as const;
  await assert.rejects(api.jamAction('s', review), /user gesture/);
  await assert.rejects(api.jamAction('s', {...review, allow: false}), /user gesture/);
  await assert.rejects(api.jamAction('s', {...review, token: ''}), /Invalid Jam program review/);
  await assert.rejects(Reflect.apply(api.jamAction, null, ['s', {...review, allow: 'no'}]), /Invalid Jam program review/);
  await assert.rejects(api.jamLibrary('s', {kind: 'run', name: 'check', source: ''}), /user gesture/);
  await assert.rejects(api.jamLibrary('s', {kind: 'save', name: 'copy', from: 'check', source: ''}), /user gesture/);
  for (const name of ['../escape', 'C:\\\\test', '/other', '..']) {
    await assert.rejects(api.jamLibrary('s', {kind: 'open', name}), /Invalid saved Jam name/);
  }
});

test('Jam accepts empty and board/run revisions for live snapshots', async () => {
  const api = createOmguiBridge({
    invoke: async () => null,
    sendSync: () => assert.fail('Unexpected synchronous IPC'),
  }, () => false);
  assert.equal(await api.jamSnapshot('local-session', '', null, 0), null);
  assert.equal(await api.jamSnapshot('local-session', 'root:12:18446744073709551615', 'run-1', 30_000), null);
});

test('sending a prompt forwards PNG bytes and general files while preserving two-argument text IPC', async () => {
  const invoke = mock.fn(async (..._args: unknown[]) => {});
  const api = createOmguiBridge({ invoke, sendSync: () => assert.fail('Unexpected synchronous IPC') }, () => true);
  const png = Uint8Array.of(0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a);
  const ppt = { name: 'deck.ppt', bytes: Uint8Array.of(0xd0, 0xcf, 0x11, 0xe0) };

  await api.send('local-session', 'Hello');
  await api.send('local-session', '', [png]);
  await api.send('local-session', 'Next', undefined, 'queue');
  await api.send('local-session', 'Instead', [png], 'steer', [ppt], '42');
  await api.send('local-session', 'Inspect', [png], 'queue', [ppt]);
  await assert.rejects(Reflect.apply(api.send, undefined, ['local-session', 'Hello', undefined, 'interrupt']), /Invalid busy send mode/);
  await assert.rejects(Reflect.apply(api.send, undefined, ['local-session', 'Hello', ['/tmp/image.png']]), /Invalid prompt image/);
  await assert.rejects(Reflect.apply(api.send, undefined, ['local-session', 'Hello', undefined, undefined, [{ name: '../bad.txt', bytes: ppt.bytes }]]), /Invalid prompt file name/);
  await assert.rejects(Reflect.apply(api.send, undefined, ['local-session', 'Hello', undefined, undefined, [{ name: 'deck.ppt', bytes: ppt.bytes, path: '/tmp/deck.ppt' }]]), /Invalid prompt file/);

  assert.deepEqual(invoke.mock.calls.map(call => call.arguments), [
    ['omgui:send', 'local-session', 'Hello'],
    ['omgui:send', 'local-session', '', [png]],
    ['omgui:send', 'local-session', 'Next', undefined, 'queue'],
    ['omgui:send', 'local-session', 'Instead', [png], 'steer', [ppt], '42'],
    ['omgui:send', 'local-session', 'Inspect', [png], 'queue', [ppt]],
  ]);
});

test('withdrawal uses the session receipt and rejects transcript row IDs before IPC', async () => {
  const invoke = mock.fn(async (..._args: unknown[]) => {});
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => true);
  const receipt = 'aabbccdd-eeff-0000-1111-222233334444';
  await assert.rejects(api.withdrawQueuedMessage('local-session', 'queue:1'), /Invalid delivery receipt/);
  await api.withdrawQueuedMessage('local-session', receipt);
  assert.deepEqual(invoke.mock.calls.map(call => call.arguments), [
    ['omgui:withdrawQueuedMessage', 'local-session', receipt],
  ]);
});

test('Process Manager controls require user activation and reject arbitrary PIDs before IPC', async () => {
  let active = false;
  const invoke = mock.fn(async (..._args: unknown[]) => ({}));
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => active);
  const ticket = '0123456789abcdef0123456789abcdef';

  await api.processManagerSnapshot();
  await assert.rejects(api.processManagerInterrupt('12'), /requires a user gesture/);
  await assert.rejects(api.processManagerPause('12'), /requires a user gesture/);
  await assert.rejects(api.processManagerResume('12'), /requires a user gesture/);
  await assert.rejects(api.processManagerRequestStop('12'), /requires a user gesture/);
  await assert.rejects(api.processManagerConfirmStop('12', ticket), /requires a user gesture/);
  assert.equal(invoke.mock.callCount(), 1);

  active = true;
  await assert.rejects(api.processManagerInterrupt('0'), /Invalid workload group ID/);
  await assert.rejects(api.processManagerPause('-1'), /Invalid workload group ID/);
  await assert.rejects(api.processManagerConfirmStop('12', 'bad-ticket'), /Invalid workload stop confirmation/);
  await assert.rejects(Reflect.apply(api.processManagerConfirmStop, undefined, ['12', ticket, 'extra']),
    /expects 2 arguments/);
  assert.equal(invoke.mock.callCount(), 1);

  await api.processManagerInterrupt('12');
  await api.processManagerConfirmStop('12', ticket);
  assert.deepEqual(invoke.mock.calls.slice(1).map(call => call.arguments), [
    ['omgui:processManagerInterrupt', '12'],
    ['omgui:processManagerConfirmStop', '12', ticket],
  ]);
});

test('Rust trust and revoke require activation and cannot pass arbitrary paths or approvals', async () => {
  let active = false;
  const invoke = mock.fn(async (..._args: unknown[]) => ({}));
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail()}, () => active);
  await api.processManagerRustStatus();
  await assert.rejects(api.processManagerRustTrust(), /user gesture/);
  await assert.rejects(api.processManagerRustRevoke(0), /user gesture/);
  active = true;
  await assert.rejects(Reflect.apply(api.processManagerRustTrust, undefined, ['/project', '/program', true]), /expects 0/);
  await assert.rejects(Reflect.apply(api.processManagerRustStatus, undefined, ['/project']), /expects 0/);
  for (const bad of [-1, 0.5, '/project', null, [], 1e6]) {
    await assert.rejects(Reflect.apply(api.processManagerRustRevoke, undefined, [bad]), /workspace index/);
  }
  await api.processManagerRustTrust();
  await api.processManagerRustRevoke(2);
  assert.deepEqual(invoke.mock.calls.map(call => call.arguments), [
    ['omgui:processManagerRustStatus'], ['omgui:processManagerRustTrust'], ['omgui:processManagerRustRevoke', 2],
  ]);
});

test('Surfaces open and close only on a user gesture and reject local paths, schemes and stray input before IPC', async () => {
  let active = false;
  const invoke = mock.fn(async (..._args: unknown[]) => null);
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => active);
  const uri = 'surface://browser/1';

  // Reads, pictures and input follow the pointer, which is not a user activation.
  await api.surfacesSnapshot('local-session', null, 0);
  await api.surfacesFrame(null, uri, 3, 1_000);
  await api.surfacesInput('local-session', uri, {kind: 'mouseMove', x: 4, y: 5});
  await api.surfacesRelease('local-session', uri);
  assert.equal(invoke.mock.callCount(), 4);
  await assert.rejects(api.surfacesOpenUrl(null, 'example.com'), /requires a user gesture/);
  await assert.rejects(api.surfacesOpenFile(null), /requires a user gesture/);
  await assert.rejects(api.surfacesConnect(null, 'localhost:5900', ''), /requires a user gesture/);
  await assert.rejects(api.surfacesOpenAvailable(null, uri), /requires a user gesture/);
  await assert.rejects(api.surfacesClose(null, uri), /requires a user gesture/);
  await assert.rejects(api.surfacesSetCapture('screencast'), /requires a user gesture/);
  await assert.rejects(api.surfacesOpenLink(null, 'surface://docs/1', 0, 0, 0), /requires a user gesture/);
  assert.equal(invoke.mock.callCount(), 4);

  active = true;
  await assert.rejects(api.surfacesOpenUrl(null, 'file:///etc/passwd'), /Only http and https/);
  await assert.rejects(api.surfacesOpenUrl(null, 'chrome://settings'), /Only http and https/);
  await assert.rejects(api.surfacesOpenFile('../escape'), /Invalid session ID/);
  await assert.rejects(api.surfacesClose(null, '/etc/passwd'), /Invalid surface/);
  await assert.rejects(api.surfacesConnect(null, 'host 5900', ''), /host:port/);
  await assert.rejects(Reflect.apply(api.surfacesInput, undefined,
    [null, uri, {kind: 'mouseMove', x: 1, y: 2, command: 'calc'}]), /Invalid surface input/);
  await assert.rejects(api.surfacesPage(null, 'surface://docs/1', 0, 0, 100), /Invalid page scale/);
  assert.equal(invoke.mock.callCount(), 4);

  await api.surfacesOpenUrl('local-session', ' example.com ');
  await api.surfacesClose('local-session', uri);
  assert.deepEqual(invoke.mock.calls.slice(4).map(call => call.arguments), [
    ['omgui:surfacesOpenUrl', 'local-session', 'example.com'],
    ['omgui:surfacesClose', 'local-session', uri],
  ]);
});

test('session import/export and project folder dialogs require a user gesture and reject malformed args before IPC', async () => {
  let active = false;
  const invoke = mock.fn(async () => null);
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => active);

  await assert.rejects(api.importSession(), /requires a user gesture/);
  await assert.rejects(api.exportSession('s1', 'native'), /requires a user gesture/);
  await assert.rejects(api.chooseProjectFolder(), /requires a user gesture/);
  await assert.rejects(api.setProjectFolder('Orchard'), /requires a user gesture/);
  assert.equal(invoke.mock.callCount(), 0);

  active = true;
  await assert.rejects(api.exportSession('../s1', 'native'), /Invalid session ID/);
  await assert.rejects(Reflect.apply(api.exportSession, undefined, ['s1', 'html']), /Invalid session export format/);
  await assert.rejects(api.setProjectFolder(''), /Invalid project name/);
  await assert.rejects(Reflect.apply(api.chooseProjectFolder, undefined, ['/tmp/other']), /expects 0 arguments/);
  assert.equal(invoke.mock.callCount(), 0);

  await api.importSession();
  await api.exportSession('s1', 'xml');
  await api.chooseProjectFolder();
  await api.setProjectFolder('Orchard');
  assert.equal(invoke.mock.callCount(), 4);
});

test('profile file dialogs and deletion require a user gesture and never take a path from the renderer', async () => {
  let active = false;
  const invoke = mock.fn(async () => null);
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => active);

  await assert.rejects(api.profilesExport('work'), /requires a user gesture/);
  await assert.rejects(api.profilesImport(), /requires a user gesture/);
  await assert.rejects(api.profilesOpenFolder(), /requires a user gesture/);
  await assert.rejects(api.profilesDelete('work'), /requires a user gesture/);
  assert.equal(invoke.mock.callCount(), 0);

  active = true;
  await assert.rejects(api.profilesExport('../work'), /Invalid profile slug/);
  await assert.rejects(api.profilesDelete('con'), /Invalid profile slug/);
  await assert.rejects(Reflect.apply(api.profilesImport, undefined, ['C:/evil.omgui-profile']), /expects 0 arguments/);
  await assert.rejects(Reflect.apply(api.profilesExport, undefined, ['work', '/tmp/out.omgui-profile']), /expects 1 arguments/);
  assert.equal(invoke.mock.callCount(), 0);

  await api.profilesExport('work');
  await api.profilesImport();
  assert.deepEqual(invoke.mock.calls.map(call => call.arguments), [['omgui:profilesExport', 'work'], ['omgui:profilesImport']]);
});

test('peer and remote shell actions require a gesture and validate keys, paths and hosts before IPC', async () => {
  let active = false;
  const key = 'a'.repeat(64);
  const invoke = mock.fn(async () => '1');
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => active);

  await assert.rejects(api.peersCopyKey(key), /requires a user gesture/);
  await assert.rejects(api.peersRemovePeer(key), /requires a user gesture/);
  await assert.rejects(api.peersSendRemotePrompt('1', 'hello'), /requires a user gesture/);
  await assert.rejects(api.peersRenewGrant('g1'), /requires a user gesture/);
  await assert.rejects(api.peersAnswerRemoteDecision('1', 'd1', [], ''), /requires a user gesture/);
  await assert.rejects(api.remoteShellOpen('build-box'), /requires a user gesture/);
  await assert.rejects(api.remoteShellSubmit('1', 'uptime'), /requires a user gesture/);
  assert.equal(invoke.mock.callCount(), 0);

  active = true;
  await assert.rejects(api.peersCopyKey('not-a-key'), /Invalid public key/);
  await assert.rejects(api.peersOpenFolder('bad-key', '/srv/share'), /Invalid public key/);
  await assert.rejects(api.peersSaveFolderFile('1', '../secret', ''), /Invalid folder path/);
  await assert.rejects(api.peersListFolder('1', '../secret'), /Invalid folder path/);
  await assert.rejects(api.peersListFolder('0', 'docs'), /Invalid folder screen/);
  await assert.rejects(api.remoteShellOpen('/bin/sh'), /Invalid remote host/);
  await assert.rejects(api.remoteShellRead('0', 0), /Invalid remote shell id/);
  await assert.rejects(api.peersIssueGrant({peer: key, resource: 'folder', permission: 'view', ttlHours: 0, reshare: false, futureSessions: false, sshConfirmed: false}),
    /between 1 and 87600 hours/);
  assert.equal(invoke.mock.callCount(), 0);

  await api.peersCopyKey(key);
  await api.remoteShellOpen('build-box');
  assert.deepEqual(invoke.mock.calls.map(call => call.arguments), [
    ['omgui:peersCopyKey', key],
    ['omgui:remoteShellOpen', 'build-box'],
  ]);
});

test('a native gesture in a detached popup waives activation only for its own tile actions', async () => {
  let active = false;
  let borrowed: string | undefined;
  const invoke = mock.fn(async () => null);
  const api = createOmguiBridge(
    {invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')},
    () => active,
    action => {
      borrowed = action;
      return action === 'surfacesOpenFile';
    },
  );

  assert.equal(await api.surfacesOpenFile(null), null);
  assert.equal(borrowed, 'surfacesOpenFile');
  assert.deepEqual(invoke.mock.calls.map(call => call.arguments), [['omgui:surfacesOpenFile', null]]);

  borrowed = undefined;
  await assert.rejects(api.surfacesOpenUrl(null, 'example.com'), /requires a user gesture/);
  assert.equal(borrowed, 'surfacesOpenUrl', 'main refused to lend this gesture');

  borrowed = undefined;
  await assert.rejects(api.terminalStart('harbor', '00000000-0000-4000-8000-000000000001'), /user gesture/);
  assert.equal(borrowed, undefined, 'actions outside the detached tile allow list never ask for a borrowed gesture');

  active = true;
  borrowed = undefined;
  await api.peersCopyKey('a'.repeat(64));
  assert.equal(borrowed, undefined, 'the original user activation path still settles the request first');
  assert.equal(invoke.mock.callCount(), 2);
});

test('sandbox patch application requires activation and accepts only a retained run id', async () => {
  let active = false;
  const invoke = mock.fn(async () => null);
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => active);

  await assert.rejects(api.sandboxRunApply(3), /requires a user gesture/);
  active = true;
  await assert.rejects(api.sandboxRunApply(-1), /sandbox run/);
  await assert.rejects(Reflect.apply(api.sandboxRunApply, undefined, [3, 'C:/other-checkout']), /expects 1 arguments/);
  assert.equal(invoke.mock.callCount(), 0);

  await api.sandboxRunApply(3);
  assert.deepEqual(invoke.mock.calls.map(call => call.arguments), [['omgui:sandboxRunApply', 3]]);
});

test('saving sandbox guest files requires a gesture and refuses disguised paths', async () => {
  let active = false;
  const invoke = mock.fn(async () => null);
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => active);
  const settings = {
    dockerImage: '', dockerNetwork: false, sshHosts: [], firecrackerKernel: '',
    firecrackerRootfs: '', vmDisk: '/test/guest disk.raw', vmKernel: '',
  };
  const revision = 'a'.repeat(64);
  await assert.rejects(api.sandboxSave(settings, revision), /requires a user gesture/);
  active = true;
  for (const disk of ['guest\nfile', 'guest\u202Efile', 'guest\0file']) {
    await assert.rejects(api.sandboxSave({...settings, vmDisk: disk}, revision), /QEMU disk path/);
  }
  await assert.rejects(api.sandboxSave(settings, revision.slice(1)), /sandbox revision/);
  await assert.rejects(api.sandboxSave(settings, 'x'.repeat(64)), /sandbox revision/);
  assert.equal(invoke.mock.callCount(), 0);
  await api.sandboxSave(settings, revision);
  assert.deepEqual(invoke.mock.calls.map(call => call.arguments), [['omgui:sandboxSave', settings, revision]]);
});

test('a failing detached gesture lookup rejects instead of reaching privileged IPC', async () => {
  const invoke = mock.fn(async () => assert.fail('Unexpected asynchronous IPC'));
  const api = createOmguiBridge({invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')}, () => false, () => {
    throw new Error('the popup closed');
  });
  await assert.rejects(api.profilesDelete('work'), /requires a user gesture/);
  assert.equal(invoke.mock.callCount(), 0);
});

test('preparing a profile button requires a user gesture, including the Buttons tile gesture', async () => {
  const context = {
    session: null, busy: false, project: null, cwd: '', profile: 'work',
    theme: 'dark', tiles: ['chat'], draft: '',
  };
  let active = false;
  let detachedAllowed = false;
  let detached = false;
  const invoke = mock.fn(async (..._args: unknown[]) => null);
  const api = createOmguiBridge(
    {invoke, sendSync: () => assert.fail('Unexpected synchronous IPC')},
    () => active,
    action => {
      detached = detachedAllowed && action === 'profilesPrepareButton';
      return detached;
    },
  );

  await assert.rejects(api.profilesPrepareButton('work', 'run', context), /requires a user gesture/);
  assert.equal(invoke.mock.callCount(), 0);

  active = true;
  await api.profilesPrepareButton('work', 'run', context);
  assert.deepEqual(invoke.mock.calls[0].arguments, [
    'omgui:profilesPrepareButton', 'work', 'run', context,
  ]);

  active = false;
  detachedAllowed = true;
  await api.profilesPrepareButton('work', 'run', context);
  assert.equal(detached, true);
  assert.equal(invoke.mock.callCount(), 2);
  await assert.rejects(api.profilesPrepareButton('Work', 'run', context), /Invalid profile slug/);
  await assert.rejects(Reflect.apply(api.profilesPrepareButton, undefined, ['work', 'run', context, '/tmp']),
    /expects 3 arguments/);
});

test('session subscriptions reconcile a push before the initial reply, then see failure and recovery', async () => {
  const events = new EventEmitter();
  const initial = Promise.resolve({revision: 0, changes: null});
  const watch = createSessionChangesBridge({
    invoke: () => initial, on: events.on.bind(events), removeListener: events.removeListener.bind(events),
  });
  const seen: unknown[] = [];
  const stop = watch(changes => seen.push(changes));
  const delta = {cursor: 'one', resync: false, changed: ['edited'], removed: []};
  events.emit(SESSION_CHANGES_CHANNEL, {}, {revision: 1, changes: delta});
  await initial;
  const baseline = {cursor: 'one', resync: true, changed: [], removed: []};
  assert.deepEqual(seen, [baseline]);

  const recovery = {cursor: 'two', resync: true, changed: [], removed: []};
  events.emit(SESSION_CHANGES_CHANNEL, {}, {revision: 2, changes: null});
  events.emit(SESSION_CHANGES_CHANNEL, {}, {revision: 3, changes: recovery});
  assert.deepEqual(seen, [baseline, null, recovery]);

  const latest = {cursor: 'three', resync: true, changed: [], removed: []};
  events.emit(SESSION_CHANGES_CHANNEL, {}, {revision: 5, changes: {...delta, cursor: 'three'}});
  events.emit(SESSION_CHANGES_CHANNEL, {}, {revision: 4, changes: null});
  assert.deepEqual(seen, [baseline, null, recovery, latest]);

  stop();
  events.emit(SESSION_CHANGES_CHANNEL, {}, {revision: 6, changes: delta});
  assert.deepEqual(seen, [baseline, null, recovery, latest]);
});

test('disposing a session subscription suppresses its late initial reply', async () => {
  const events = new EventEmitter();
  const snapshot = {cursor: 'one', resync: true, changed: [], removed: []};
  const initial = Promise.resolve({revision: 1, changes: snapshot});
  const watch = createSessionChangesBridge({
    invoke: () => initial, on: events.on.bind(events), removeListener: events.removeListener.bind(events),
  });
  const disposed: unknown[] = [];
  watch(changes => disposed.push(changes))();
  const seen: unknown[] = [];
  const stop = watch(changes => seen.push(changes));
  await initial;
  assert.deepEqual(disposed, []);
  assert.deepEqual(seen, [snapshot]);
  stop();
});
