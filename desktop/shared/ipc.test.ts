import assert from 'node:assert/strict';
import { test } from 'node:test';
import type { SessionRow } from './api';
import {
  assertRendererSender, MAX_LAYOUT_BYTES, parseHarnesses, parseSessionChanges, parseSessionRows, parseStoredLayout, parseTileNode,
  bridgeRequests, parseTranscript, parseUserTileReview, parseUserTiles, requests, tileWindowPolicy,
} from './ipc';
import { MAX_PROMPT_IMAGES, MAX_PROMPT_IMAGE_BYTES } from './promptImages';
import { MAX_PROMPT_FILES, MAX_PROMPT_FILE_BYTES, MAX_PROMPT_FILE_NAME_BYTES } from './promptFiles';

const expectedURL = 'file:///app/desktop/dist/renderer/index.html';

const row: SessionRow = {
  id: 'session-id',
  title: 'Example session',
  project: null,
  delegated: false,
  harness: null,
  node: 'local',
  waiting: false,
  working: false,
  bound: true,
  updated: -1,
};

function withWireSeq(seq: string): string {
  return `{"seq":${seq},${JSON.stringify({ ...row, extra: 'not public' }).slice(1)}`;
}

test('streamed text belongs to a changed session and has an ordered, safe range', () => {
  const delta = {session: 's', stream: 'token', from: 0, to: 1, id: '42', role: 'assistant', text: 'hello'};
  const batch = {cursor: '1', resync: false, changed: ['s'], removed: [], deltas: [delta]};
  assert.deepEqual(parseSessionChanges(batch), batch);
  for (const bad of [{session: 'other'}, {stream: ''}, {id: '0'}, {role: 'tool'}, {to: 0}, {from: -1},
    {to: 1.5}, {to: Number.MAX_SAFE_INTEGER + 1}, {text: []}, {raw: 'internal'}]) {
    assert.throws(() => parseSessionChanges({...batch, deltas: [{...delta, ...bad}]}), /Invalid transcript/);
  }
  assert.throws(() => parseSessionChanges({...batch, resync: true}), /Invalid session/);
  assert.throws(() => parseSessionChanges({...batch, removed: ['s']}), /Invalid transcript/);
});

test('rejects a sender that is not the expected main frame, even at the right URL', () => {
  assert.throws(() => assertRendererSender(false, expectedURL, expectedURL), /Unauthorized/);
});

test('requires the exact local renderer URL for the expected main frame', () => {
  assertRendererSender(true, expectedURL, expectedURL);
  for (const url of [undefined, 'about:blank', `${expectedURL}?view=history`, `${expectedURL}#history`, 'file:///elsewhere/index.html']) {
    assert.throws(() => assertRendererSender(true, url, expectedURL), /Unauthorized/);
  }
});

test('rejects unexpected IPC arguments, including a renderer-supplied project or data directory', () => {
  const unexpected = [
    [requests.listSessions, ['/tmp/session-store']],
    [requests.listSessionPins, ['/tmp/session-store']],
    [requests.setSessionPinned, [row.id]],
    [requests.setSessionPinned, [row.id, false, '/tmp/session-store']],
    [requests.renameSession, [row.id, 'Name', '/tmp/session-store']],
    [requests.moveSession, [row.id]],
    [requests.deleteSession, [row.id, '/tmp/session-store']],
    [requests.harnesses, [undefined]],
    [requests.transcript, []],
    [requests.transcript, [row.id, '/tmp/session-store']],
    [requests.send, [row.id]],
    [requests.send, [row.id, 'Hello', [], 'steer', [], '42', '/tmp/session-store']],
    [requests.reconnectSession, [row.id, 'do not send this draft']],
    [requests.awaitDelivery, [row.id, 'aabbccdd-eeff-0000-1111-222233334444', '/tmp/session-store']],
    [requests.withdrawQueuedMessage, [row.id, 'aabbccdd-eeff-0000-1111-222233334444', '/tmp/session-store']],
    [requests.interrupt, []],
    [requests.answer, [row.id, '1', ['deny'], '', '/tmp/session-store']],
    [requests.loadLayout, ['/tmp/layout.json']],
    [requests.saveLayout, [{}, '/tmp/layout.json']],
    [bridgeRequests.authorizeTileWindow, ['sidebar', 'file:///elsewhere/index.html']],
    [requests.userTiles, [null, '/tmp/tile-store']],
    [requests.userTilePreview, ['fn view(s, c) { 0 }', true, '/tmp/tile-store']],
    [requests.saveUserTile, [{}, '/tmp/tile-store']],
    [requests.grantUserTile, ['counter', true, 'renderer-supplied-review']],
    [requests.runUserTile, ['counter', null, null, 'a'.repeat(64), '/tmp/tile-store']],
  ] as const;
  for (const [request, args] of unexpected) {
    assert.throws(() => request.parse(args), /arguments/);
  }
  assert.throws(() => requests.startSession.parse(['omp', '/tmp/project']), /launch choices/);
});

const layout = {
  root: { type: 'pane', id: 'session', tabs: ['chat', 'composer'], active: 'chat' },
  focus: 'session',
  locked: false,
  maximized: null,
};

test('saves a valid layout but rejects malformed or unbounded layout IPC payloads', () => {
  assert.deepEqual(requests.saveLayout.parse([layout]), [layout]);
  const malformed = [
    null,
    JSON.stringify(layout),
    { ...layout, focus: 'missing' },
    { ...layout, root: { ...layout.root, active: 'decisions' } },
    { ...layout, root: { ...layout.root, tabs: ['chat', 'chat'] } },
    { ...layout, root: { ...layout.root, id: 'x'.repeat(MAX_LAYOUT_BYTES) } },
    { ...layout, path: '/tmp/other-config' },
  ];
  for (const value of malformed) assert.throws(() => requests.saveLayout.parse([value]), /Invalid desktop layout/);
});

test('preserves the original placement of a hidden pane in storage and IPC', () => {
  const withHidden = {
    ...layout,
    hidden: [{
      type: 'pane', id: 'rail', tabs: ['sidebar'], active: 'sidebar',
      placement: { split: 'workspace', beside: 'session', axis: 'row', ratio: 0.21, after: false },
    }],
  };
  assert.deepEqual(requests.saveLayout.parse([withHidden]), [withHidden]);
  assert.deepEqual(parseStoredLayout(Buffer.from(JSON.stringify(withHidden))), withHidden);
});

test('corrupt and oversized stored layouts fall back without accepting a partial layout', () => {
  const json = JSON.stringify(layout);
  assert.deepEqual(parseStoredLayout(Buffer.from(json)), layout);
  assert.equal(parseStoredLayout(Buffer.alloc(0)), null);
  assert.equal(parseStoredLayout(Buffer.from(json.slice(0, -1))), null);
  assert.equal(parseStoredLayout(Buffer.from(JSON.stringify({ ...layout, maximized: 'missing' }))), null);
  assert.equal(parseStoredLayout(Buffer.from(json.padEnd(MAX_LAYOUT_BYTES + 1))), null);
});

const blankPopup = { url: 'about:blank', frameName: 'omgui-tile-chat', features: '', disposition: 'foreground-tab' };

test('opens only a granted tile window and consumes that grant once', () => {
  const policy = tileWindowPolicy();
  assert.equal(policy.take(blankPopup, 0), null);
  const frameName = policy.authorize('chat', 'only-once', 1);
  assert.equal(policy.take({ ...blankPopup, frameName }, 2), 'chat');
  assert.equal(policy.take({ ...blankPopup, frameName }, 2), null);
  const expired = policy.authorize('chat', 'too-old', 3);
  assert.equal(policy.take({ ...blankPopup, frameName: expired }, 10_000), null);
  assert.throws(() => bridgeRequests.authorizeTileWindow.parse(['../sidebar']), /Invalid desktop tile/);
});

test('denies alternate popup targets, dangerous options and form or download windows even with a grant', () => {
  const policy = tileWindowPolicy();
  for (const changes of [
    { frameName: '_blank' },
    { url: expectedURL },
    { url: 'about:blank#somewhere' },
    { url: 'https://example.com/' },
    { features: 'noopener,nodeIntegration=yes,webviewTag=yes' },
    { disposition: 'save-to-disk' },
    { postBody: {} },
  ]) {
    const frameName = policy.authorize('chat', 'tile', 1);
    assert.equal(policy.take({ ...blankPopup, frameName, ...changes }, 2), null);
    assert.equal(policy.take({ ...blankPopup, frameName }, 2), null);
  }
});

test('rejects empty, oversized and nonlocal IDs on session requests', () => {
  for (const id of [null, 42, '', '.', '..', '.hidden', '../session', 'a/b', 'a\\b',
    'remote:peer:session', 'session\n', 'x'.repeat(129)]) {
    assert.throws(() => requests.transcript.parse([id]), /session ID/);
    assert.throws(() => requests.send.parse([id, 'Hello']), /session ID/);
    assert.throws(() => requests.reconnectSession.parse([id]), /session ID/);
    assert.throws(() => requests.interrupt.parse([id]), /session ID/);
    assert.throws(() => requests.setSessionPinned.parse([id, true]), /session ID/);
    assert.throws(() => requests.renameSession.parse([id, 'Name']), /session ID/);
    assert.throws(() => requests.moveSession.parse([id, null]), /session ID/);
    assert.throws(() => requests.deleteSession.parse([id]), /session ID/);
  }
  assert.deepEqual(requests.transcript.parse(['hello-1_2.v3']), ['hello-1_2.v3']);
});

test('delivery lookup and withdrawal require a session and the exact opaque receipt, not a path or row ID', () => {
  const receipt = 'aabbccdd-eeff-0000-1111-222233334444';
  for (const request of [requests.awaitDelivery, requests.withdrawQueuedMessage]) {
    assert.deepEqual(request.parse([row.id, receipt]), [row.id, receipt]);
    assert.throws(() => request.parse(['../session', receipt]), /session ID/);
    for (const invalid of [null, '', '../delivery', 'queue:1', `${receipt}\n`]) {
      assert.throws(() => request.parse([row.id, invalid]), /Invalid delivery receipt/);
    }
  }
});

test('session pins require an explicit boolean and preserve unpin requests', () => {
  assert.deepEqual(requests.setSessionPinned.parse([row.id, true]), [row.id, true]);
  assert.deepEqual(requests.setSessionPinned.parse([row.id, false]), [row.id, false]);
  for (const value of [null, undefined, 0, 1, 'true', 'false', {}]) {
    assert.throws(() => requests.setSessionPinned.parse([row.id, value]), /session pin state/);
  }
});

test('session titles are bounded and moves distinguish detaching from an invalid project', () => {
  assert.deepEqual(requests.renameSession.parse([row.id, '  Orchard diary  ']), [row.id, 'Orchard diary']);
  for (const title of ['', ' \t ', 'a\nb', '🌳'.repeat(1025)]) {
    assert.throws(() => requests.renameSession.parse([row.id, title]), /session title/);
  }
  assert.deepEqual(requests.moveSession.parse([row.id, null]), [row.id, null]);
  assert.deepEqual(requests.moveSession.parse([row.id, 'Release / plan']), [row.id, 'Release / plan']);
  assert.throws(() => requests.moveSession.parse([row.id, '']), /project name/);
});

test('rejects project paths and oversized or malformed harness names', () => {
  for (const harness of [null, '', '/tmp/omp', 'C:\\omp', '../omp', 'o mp', 'omp\n', 'x'.repeat(65)]) {
    assert.throws(() => requests.startSession.parse([harness]), /harness ID/);
  }
  assert.deepEqual(requests.startSession.parse(['omp2']), ['omp2']);
  assert.deepEqual(requests.startSession.parse(['omp2', undefined, 'Release / plan']), ['omp2', undefined, 'Release / plan']);
});

test('rejects invalid message text without trimming a valid draft', () => {
  for (const text of [null, {}, '', ' \t\n', 'a\0b', 'x'.repeat(65_537)]) {
    assert.throws(() => requests.send.parse([row.id, text]), /Invalid message/);
  }
  assert.deepEqual(requests.send.parse([row.id, '  code\n    here  ']), [row.id, '  code\n    here  ']);
});

const png = Uint8Array.of(0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a);

test('accepts image-only and mixed prompts but not empty submissions', () => {
  assert.deepEqual(requests.send.parse([row.id, '', [png]]), [row.id, '', [png]]);
  assert.deepEqual(requests.send.parse([row.id, '  Hello\n', [png]]), [row.id, '  Hello\n', [png]]);
  assert.deepEqual(requests.send.parse([row.id, 'Hello', undefined]), [row.id, 'Hello']);
  assert.throws(() => requests.send.parse([row.id, ' \t', []]), /Invalid message/);
  for (const text of [null, 'a\0b', 'x'.repeat(65_537)]) {
    assert.throws(() => requests.send.parse([row.id, text, [png]]), /Invalid message/);
  }
});

test('rejects paths and non-PNG byte values as prompt images', () => {
  for (const images of [null, png, '/tmp/image.png', ['/tmp/image.png'], [{ path: '/tmp/image.png' }],
    [Array.from(png)], [Uint8ClampedArray.from(png)], [png.subarray(0, -1)], [new Uint8Array(png.length)], Array(1)]) {
    assert.throws(() => requests.send.parse([row.id, 'Hello', images]), /Invalid prompt image/);
  }
});

test('enforces both prompt image count and aggregate byte limits', () => {
  const images = Array<Uint8Array>(MAX_PROMPT_IMAGES).fill(png);
  assert.equal(requests.send.parse([row.id, '', images])[2]?.length, MAX_PROMPT_IMAGES);
  assert.throws(() => requests.send.parse([row.id, '', [...images, png]]), /at most/);

  const half = new Uint8Array(MAX_PROMPT_IMAGE_BYTES / 2);
  half.set(png);
  assert.equal(requests.send.parse([row.id, '', [half, half]])[2]?.[1]?.byteLength, half.byteLength);
  assert.throws(() => requests.send.parse([row.id, '', [half, half, png]]), /total size exceeds/);
});

test('only a steer can target a valid active journal turn', () => {
  const target = '18446744073709551615';
  const args = [row.id, 'Focus on the west beds', undefined, 'steer', undefined, target] as const;
  assert.deepEqual(requests.send.parse(args), args);
  assert.throws(() => requests.send.parse([row.id, 'Later', undefined, 'queue', undefined, target]), /steer turn ID/);
  for (const invalid of [42, '0', '042', `${target}0`, '/tmp/session-store']) {
    assert.throws(() => requests.send.parse([...args.slice(0, -1), invalid]), /steer turn ID/);
  }
});

test('accepts valid file-only and mixed prompts while rejecting unsafe filenames, extra keys, and raw paths', () => {
  const txt = { name: 'notes.txt', bytes: new TextEncoder().encode('hello') };
  const emptyFile = { name: 'Makefile', bytes: new Uint8Array(0) };
  const ppt = { name: 'deck.ppt', bytes: Uint8Array.of(0xd0, 0xcf, 0x11, 0xe0) };
  const xslx = { name: 'sheet.xslx', bytes: Uint8Array.of(0x50, 0x4b, 0x03, 0x04) };
  assert.deepEqual(requests.send.parse([row.id, '', undefined, undefined, [txt, emptyFile]]),
    [row.id, '', undefined, undefined, [txt, emptyFile]]);
  assert.deepEqual(requests.send.parse([row.id, 'Review', [png], 'steer', [ppt, xslx]]),
    [row.id, 'Review', [png], 'steer', [ppt, xslx]]);

  assert.throws(() => requests.send.parse([row.id, ' \t', undefined, undefined, []]), /Invalid message/);

  for (const invalid of [
    null,
    '/tmp/notes.txt',
    ['/tmp/notes.txt'],
    [{ name: 'notes.txt', bytes: txt.bytes, path: '/tmp/notes.txt' }],
    [{ name: 'notes.txt', bytes: txt.bytes, mime: 'text/plain' }],
    [{ name: 'notes.txt', bytes: Array.from(txt.bytes) }],
    [{ name: 'notes.txt', bytes: Uint8ClampedArray.from(txt.bytes) }],
  ]) {
    assert.throws(() => requests.send.parse([row.id, 'Hello', undefined, undefined, invalid]), /Invalid prompt file/);
  }
  assert.throws(
    () => requests.send.parse([row.id, 'Hello', undefined, undefined,
      [{ name: 'notes.txt', bytes: Uint8Array.of(0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a) }]]),
    /Send PNG attachments as images/,
  );

  for (const badName of [
    '', '.', '..', 'notes.', ' lead.txt', 'trail.txt ',
    'sub/notes.txt', 'sub\\notes.txt', 'C:notes.txt', 'notes.txt:stream',
    'bad<file>.txt', 'bad|file.txt', 'bad"file.txt', 'bad?file.txt', 'bad*file.txt',
    'CON', 'con.txt', 'NUL.docx', 'PRN.ppt', 'aux.xlsx', 'COM1', 'lpt9.pdf',
    'line\nbreak.txt', 'nul\0.txt', '\u202Etxt.exe', 'a'.repeat(MAX_PROMPT_FILE_NAME_BYTES + 1),
  ]) {
    assert.throws(
      () => requests.send.parse([row.id, 'Hello', undefined, undefined, [{ name: badName, bytes: txt.bytes }]]),
      /Invalid prompt file name/,
    );
  }
});

test('enforces prompt file count and aggregate byte limits', () => {
  const file = { name: 'notes.txt', bytes: Uint8Array.of(1, 2, 3) };
  const files = Array.from({ length: MAX_PROMPT_FILES }, () => file);
  assert.equal(requests.send.parse([row.id, '', undefined, undefined, files])[4]?.length, MAX_PROMPT_FILES);
  assert.throws(() => requests.send.parse([row.id, '', undefined, undefined, [...files, file]]), /at most 16 files/);

  const half = { name: 'part.bin', bytes: new Uint8Array(MAX_PROMPT_FILE_BYTES / 2) };
  assert.equal(requests.send.parse([row.id, '', undefined, undefined, [half, half]])[4]?.[1]?.bytes.byteLength, half.bytes.byteLength);
  assert.throws(() => requests.send.parse([row.id, '', undefined, undefined, [half, half, file]]), /total size exceeds/);
});

test('transcript files retain safe display metadata without exposing host paths or raw bytes', () => {
  const safe = { name: 'deck.ppt', kind: 'Legacy PowerPoint (.ppt)', bytes: 128 };
  const transcript = { status: '', working: false, decisions: [] };
  const parsed = parseTranscript(JSON.stringify({
    ...transcript,
    messages: [{ id: '1', role: 'user', text: '', files: [{ ...safe, path: '/private/files-abc/1/deck.ppt', raw: [1, 2] }] }],
  }));
  assert.deepEqual(parsed.messages[0]?.files, [safe]);
  assert.throws(() => parseTranscript(JSON.stringify({
    ...transcript,
    messages: [{ id: '1', role: 'user', text: '', files: [{ name: '../escape.txt', kind: 'Text file', bytes: 10 }] }],
  })), /Invalid transcript file/);
});

test('preserves harness readiness and rejects malformed choices', () => {
  const choices = [{id: 'omp', unavailableReason: null}, {id: 'codex', unavailableReason: '`codex` not found'}];
  assert.deepEqual(parseHarnesses(JSON.stringify(choices)), choices);
  for (const json of ['{}', '[null]', '["omp"]', '[{"id":"omp"}]', '[{"id":"/usr/bin/omp","unavailableReason":null}]']) {
    assert.throws(() => parseHarnesses(json), /Invalid harness list/);
  }
});

test('rejects unbounded or malformed decision answers without coercing IDs or text', () => {
  for (const id of [1, '', '0', '01', '-1', '1\n', '18446744073709551616', '1'.repeat(100)]) {
    assert.throws(() => requests.answer.parse([row.id, id, ['deny'], '']), /decision ID/);
  }
  for (const [values, reason] of [
    ['deny', ''],
    [[false], ''],
    [Array.from({ length: 257 }, () => 'x'), ''],
    [['x'.repeat(524_288), 'y'.repeat(524_289)], ''],
    [[], 'x'.repeat(1_048_577)],
    [['deny'], null],
  ] as const) {
    assert.throws(() => requests.answer.parse([row.id, '1', values, reason]), /decision answer/);
  }
  const response = [row.id, '18446744073709551615', ['deny'], '  reason\n'] as const;
  assert.deepEqual(requests.answer.parse(response), response);
});

test('projects transcript data and rejects malformed messages or status', () => {
  const message = { id: 'm1', role: 'assistant', text: 'Hello' };
  assert.deepEqual(
    parseTranscript(JSON.stringify({
      messages: [{ ...message, hidden: true }], status: 'Working', working: true, activeTurn: '42', decisions: [], hidden: true,
    })),
    { messages: [message], status: 'Working', working: true, activeTurn: '42', decisions: [] },
  );
  for (const transcript of [
    null,
    { messages: {}, status: '', working: false, decisions: [] },
    { messages: [null], status: '', working: false, decisions: [] },
    { messages: [{ ...message, text: 42 }], status: '', working: false, decisions: [] },
    { messages: [], status: null, working: false, decisions: [] },
    { messages: [], status: '', working: 'false', decisions: [] },
    { messages: [], status: 'Working', working: true, activeTurn: 42, decisions: [] },
    { messages: [], status: '', working: false },
  ]) {
    assert.throws(() => parseTranscript(JSON.stringify(transcript)), /Invalid transcript/);
  }
});

test('transcript commands keep raw names, descriptions and alias order', () => {
  const transcript = {messages: [], status: '', working: false, decisions: []};
  const parse = (commands: unknown) => parseTranscript(JSON.stringify({...transcript, commands}));
  const command = {name: '/skill:Docs/write', description: 'Write docs', aliases: ['Raw', 'write-docs']};
  const commands = [command, {name: 'resume'}, {name: 'branch'}];
  assert.deepEqual(parse([{...command, internal: true}, ...commands.slice(1)]), {...transcript, commands});
  assert.deepEqual(parse(undefined), transcript);
  assert.deepEqual(parse([]), {...transcript, commands: []});
  for (const invalid of [null, {}, [null], [[]], [{...command, name: 3}],
    [{...command, description: null}], [{...command, aliases: 'Raw'}], [{...command, aliases: [null]}]]) {
    assert.throws(() => parse(invalid), /Invalid transcript command/);
  }
});

test('transcript todos preserve order, state and optional phase without forwarding extra fields', () => {
  const transcript = {messages: [], status: '', working: false, decisions: []};
  const parse = (todos: unknown) => parseTranscript(JSON.stringify({...transcript, todos}));
  const active = {id: '9', text: 'Review changes', state: 'in_progress', phase: ' Phase 2 '};
  const todos = [
    active,
    {id: '5', text: 'Write tests', state: 'pending'},
    {id: '4', text: 'First draft', state: 'done'},
    {id: '7', text: 'Await credentials', state: 'blocked'},
    {id: '6', text: 'Superseded task', state: 'cancelled'},
  ];
  assert.deepEqual(parse([{...active, internal: true}, ...todos.slice(1)]), {...transcript, todos});
  assert.deepEqual(parse(undefined), transcript);
  assert.deepEqual(parse([]), {...transcript, todos: []});
  for (const invalid of [
    null, {}, [null], [[]], [{...active, id: 9}], [{...active, text: false}],
    [{...active, state: 'running'}], [{...active, phase: null}],
  ]) {
    assert.throws(() => parse(invalid), /Invalid transcript todo/);
  }
});

test('transcript activities preserve ordered summaries and distinguish unknown from a zero duration', () => {
  const read = {id: '1', role: 'tool', text: 'read\n\nResult:\nFull file content',
    activity: {kind: 'file', label: 'Read 1 file', status: 'done', durationMs: 0}};
  const thought = {id: '2', role: 'reasoning', text: 'Private to the expanded row',
    activity: {kind: 'thought', label: 'Thought', status: null, durationMs: null}};
  const transcript = {status: '', working: false, decisions: []};
  const parse = (activity: unknown) => parseTranscript(JSON.stringify({
    ...transcript, messages: [{...read, activity}, thought],
  }));
  assert.deepEqual(parse({...read.activity, raw: {path: '/private'}}), {...transcript, messages: [read, thought]});
  for (const invalid of [{kind: 'markdown'}, {status: 'success'}, {durationMs: -1}, {durationMs: '4'}]) {
    assert.throws(() => parse({...read.activity, ...invalid}), /Invalid transcript activity/);
  }
});

test('transcript activities preserve awaiting approval and denied states', () => {
  for (const status of ['awaiting-approval', 'denied']) {
    const activity = {kind: 'command', label: 'Bash: pwd', status, durationMs: null};
    const transcript = parseTranscript(JSON.stringify({
      messages: [{id: '1', role: 'tool', text: '', activity}], status: '', working: true, decisions: [],
    }));
    assert.deepEqual(transcript.messages[0]?.activity, activity);
  }
});

test('transcript previews preserve literal input, streamed output, file paths and actual start timestamps', () => {
  const command = {kind: 'command', input: "printf '<tool>\\n'", output: '<tool>\n', startedAt: 1_771_236_000_000};
  const edit = {kind: 'edit', input: '*** Update File: notes.md\n-old\n+new', output: ''};
  const write = {kind: 'write', input: 'Title\n\nText', output: '', path: 'orchard.ts'};
  const call = (preview: unknown) => ({
    id: 'call', role: 'tool', text: '',
    activity: {kind: 'tool', label: 'Call', status: 'pending', durationMs: null, preview},
  });
  const base = {status: '', working: true, decisions: []};
  const parse = (...previews: unknown[]) => parseTranscript(JSON.stringify({
    ...base, messages: previews.map(call),
  }));
  assert.deepEqual(parse({...command, raw: ['not public']}, edit, write), {
    ...base, messages: [call(command), call(edit), call(write)],
  });
  for (const invalid of [
    null, [], {...command, kind: 'read'}, {...command, input: null}, {...command, output: []},
    {...command, startedAt: null}, {...command, startedAt: -1}, {...command, startedAt: 1.5},
    {...command, startedAt: Number.MAX_SAFE_INTEGER + 1}, {...write, path: {}},
  ]) {
    assert.throws(() => parse(invalid), /Invalid transcript activity preview/);
  }
});

test('composer activity is independent from historical transcript messages', () => {
  const transcript = {status: 'Running', working: true, messages: [], decisions: []};
  const parse = (composerActivity: unknown) => parseTranscript(JSON.stringify({...transcript, composerActivity}));
  const retry = {kind: 'retry', detail: 'Connection reset (attempt 2/3)'};
  assert.deepEqual(parse({...retry, internal: 'not for display'}), {...transcript, composerActivity: retry});
  assert.equal(parse({kind: 'thinking'}).composerActivity?.kind, 'thinking');
  assert.equal(parse(undefined).composerActivity, undefined);
  for (const activity of [null, {kind: 'unknown'}, {kind: 'tool', detail: 3}]) {
    assert.throws(() => parse(activity), /Invalid composer activity/);
  }
});

test('transcript images retain journal order, not local paths or bytes', () => {
  const first = {key: 'a'.repeat(24) + '1', label: 'Image 1'};
  const second = {key: null, label: 'Image 2'};
  const message = {id: '1', role: 'user', text: ''};
  const transcript = {status: '', working: false, decisions: []};
  const parse = (images: unknown) => parseTranscript(JSON.stringify({
    ...transcript, messages: [{...message, images}],
  }));
  assert.deepEqual(parse([{...first, path: '/private/file.png', bytes: [1, 2, 3]}, second]), {
    ...transcript, messages: [{...message, images: [first, second]}],
  });
  for (const key of ['../1.png', 'file:///tmp/1.png', 'a'.repeat(24) + '9', 'a'.repeat(24) + '\n']) {
    assert.throws(() => requests.sentImage.parse([row.id, key]), /Invalid sent image key/);
    assert.throws(() => parse([{...first, key}]), /Invalid sent image key/);
  }
  assert.throws(() => requests.sentImage.parse(['../sessions', first.key]), /Invalid session ID/);
  assert.throws(() => requests.sentImage.parse([row.id, first.key, '/tmp/profile']), /expects 2 arguments/);
});

test('projects pending decisions and rejects malformed decision options', () => {
  const decision = {
    id: '18446744073709551615', kind: 'approval', title: 'Approve command?', body: 'Command details',
    options: [{ value: 'deny', label: 'Deny' }], multi: false, fields: null,
    target: null, sessionScope: null, status: 'waiting', reason: null,
  };
  const transcript = { messages: [], status: 'Waiting', working: false };
  assert.deepEqual(parseTranscript(JSON.stringify({
    ...transcript, decisions: [{ ...decision, options: [{ ...decision.options[0], hidden: true }], hidden: true }],
  })), { ...transcript, decisions: [decision] });
  for (const invalid of [
    { id: 1 }, { title: null }, { kind: true }, { body: null }, { multi: 'false' },
    { fields: {} }, { options: [null] }, { options: [{ value: 'deny', label: 1 }] },
  ]) {
    assert.throws(
      () => parseTranscript(JSON.stringify({ ...transcript, decisions: [{ ...decision, ...invalid }] })),
      /pending decision/,
    );
  }
});

test('keeps a decision target and a settled reason, and defaults what older peers omit', () => {
  const base = {
    id: '12', kind: 'approval', title: 'read', body: 'Allow tool: read\nPath: /workspace/proj',
    options: [{ value: 'allow_once', label: 'Allow once' }], multi: false, fields: null,
  };
  const parse = (row: unknown) => parseTranscript(JSON.stringify({messages: [], status: 'Waiting', working: false, decisions: [row]}));
  assert.deepEqual(parse(base).decisions[0], {...base, target: null, sessionScope: null, status: 'waiting', reason: null});
  const settled = {...base, target: '/workspace/proj/README.md:1', sessionScope: 'file', status: 'cancelled', reason: 'omp stopped before this was answered'};
  assert.deepEqual(parse(settled).decisions[0], settled);
  for (const invalid of [{status: 'answered'}, {reason: 1}, {target: 2}, {sessionScope: 2}]) {
    assert.throws(() => parse({...base, ...invalid}), /pending decision/);
  }
});

test('rejects malformed native session lists and rows', () => {
  for (const json of ['[', 'null', '{}', '[null]', '[[]]', JSON.stringify([row])]) {
    assert.throws(() => parseSessionRows(json), `accepted ${json}`);
  }
  for (const wrongField of [
    { id: 1 }, { title: null }, { project: false }, { harness: {} }, { node: null },
    { delegated: 'false' },
    { waiting: 'false' }, { working: 'true' }, { bound: 1 }, { updated: '1' }, { updated: 1.5 },
  ]) {
    const json = JSON.stringify([{ ...row, seq: 0, ...wrongField }]);
    assert.throws(() => parseSessionRows(json), `accepted ${json}`);
  }
  for (const seq of ['"1"', 'null', '-1', '1.5', '1e400']) {
    assert.throws(() => parseSessionRows(`[${withWireSeq(seq)}]`), `accepted seq ${seq}`);
  }
});

test('projects only renderer fields while accepting the maximum native sequence', () => {
  const named = { ...row, id: 'second', project: 'work', delegated: true, harness: 'example', working: true };
  const json = `[${withWireSeq('18446744073709551615')},${JSON.stringify({ ...named, seq: 0 })}]`;
  assert.deepEqual(parseSessionRows(json), [row, named]);
  assert.deepEqual(parseSessionRows('[]'), []);
});

const instance = 'user:counter:00000000-0000-4000-8000-000000000001';
const definition = { id: 'counter', title: 'Counter', source: '  fn init(p, s) { 0 }\n', sessionRead: false };
const tileRevision = 'a'.repeat(64);

test('a user tile instance survives storage and can use the existing one-time popup policy', () => {
  const withTile = {
    ...layout,
    root: { ...layout.root, tabs: ['chat', instance], active: instance },
  };
  assert.deepEqual(requests.saveLayout.parse([withTile]), [withTile]);
  assert.deepEqual(parseStoredLayout(Buffer.from(JSON.stringify(withTile))), withTile);
  const [tile] = bridgeRequests.authorizeTileWindow.parse([instance]);
  const policy = tileWindowPolicy();
  const frameName = policy.authorize(tile, 'nonce', 0);
  assert.equal(policy.take({ ...blankPopup, frameName }, 1), instance);
  assert.equal(policy.take({ ...blankPopup, frameName }, 2), null);
});

test('rejects filesystem-like, builtin, and ambiguous user tile instance IDs', () => {
  for (const id of [
    null, 'chat', instance.replace('counter', '../counter'), instance.replace('counter', 'COM1'),
    instance.replace('counter', 'com1'), instance.replace('counter', 'a'.repeat(65)),
    `${instance}\n`, instance.replace('4000', 'ABCD'), 'user:counter:1', instance.replace('counter', 'other:counter'),
  ]) {
    assert.throws(() => requests.runUserTile.parse([id, null, null, tileRevision]), /Invalid user tile instance/);
    if (id !== 'chat') assert.throws(() => bridgeRequests.authorizeTileWindow.parse([id]), /Invalid desktop tile/);
  }
  assert.throws(() => requests.runUserTile.parse([instance, '../other', null, tileRevision]), /Invalid session ID/);
  assert.throws(() => requests.runUserTile.parse([instance, null, null, '42']), /Invalid user tile revision/);
  assert.deepEqual(requests.runUserTile.parse([instance, null, null, tileRevision]), [instance, null, null, tileRevision]);
});

test('save cannot include grants or paths; grant accepts only a definition ID and explicit boolean', () => {
  const requested = { ...definition, sessionRead: true };
  assert.deepEqual(requests.saveUserTile.parse([requested]), [requested]);
  assert.deepEqual(requests.grantUserTile.parse([definition.id, true]), [definition.id, true]);
  assert.deepEqual(requests.grantUserTile.parse([definition.id, false]), [definition.id, false]);
  for (const extra of [{ granted: true }, { capabilities: ['shell'] }, { reviewed: {} }, { path: '../profile' }]) {
    assert.throws(() => requests.saveUserTile.parse([{ ...requested, ...extra }]), /Invalid user tile definition/);
  }
  assert.throws(() => requests.grantUserTile.parse([instance, true]), /definition ID/);
  assert.throws(() => requests.grantUserTile.parse([definition.id, 'true']), /permission/);
});

test('checks source and title UTF-8 bounds without rewriting source', () => {
  const source = '💬'.repeat(16_384);
  const title = 'é'.repeat(64);
  assert.deepEqual(requests.saveUserTile.parse([{ ...definition, source, title }]), [{ ...definition, source, title }]);
  for (const fields of [{ source: `${source}x` }, { title: `${title}x` }, { title: ' ' }, { source: ' \n' }]) {
    assert.throws(() => requests.saveUserTile.parse([{ ...definition, ...fields }]), /Invalid user tile definition/);
  }
});

test('only accepts bounded v1 control events, never host-generated session or effect events', () => {
  const valid = { kind: 'sort', id: 'items', value: { column: 'status', desc: true } };
  assert.deepEqual(requests.runUserTile.parse([instance, row.id, valid, tileRevision]), [instance, row.id, valid, tileRevision]);
  for (const event of [
    { kind: 'session', id: 'session', value: { session: row.id } },
    { kind: 'effect_result', id: 'read', value: null },
    { kind: 'press', id: 'increment', value: true },
    { kind: 'press', id: 'increment', value: null, sessionRead: true },
    { kind: 'change', id: 'draft', value: Infinity },
    { kind: 'change', id: 'draft', value: '💬'.repeat(4_096) },
    { kind: 'change', id: 'draft', value: '\t'.repeat(9_000) },
    { kind: 'expand', id: 'tree', value: { id: 'row', open: true, extra: true } },
  ]) {
    assert.throws(() => requests.runUserTile.parse([instance, row.id, event, tileRevision]), /Invalid user tile event/);
  }
});

test('does not expose the host review binding or undeclared native definition fields', () => {
  const publicDefinition = { ...definition, multiple: true, granted: false, revision: tileRevision };
  const review = { ...publicDefinition, grant_revision: 'b'.repeat(64) };
  assert.deepEqual(parseUserTileReview(JSON.stringify(review)), publicDefinition);
  const catalog = {revision: '1', definitions: [publicDefinition], unavailable: [], notices: []};
  assert.deepEqual(parseUserTiles(JSON.stringify({...catalog, definitions: [review]})), catalog);
  assert.throws(() => parseUserTiles(JSON.stringify({...catalog, definitions: new Array(65).fill(publicDefinition)})),
    /Invalid native user tile catalog/);
  assert.throws(() => parseUserTiles(JSON.stringify({...catalog, notices: ['a'.repeat(1025)]})),
    /Invalid native user tile catalog/);
});

test('carries a missing script location separately without exposing executable tile fields', () => {
  const publicDefinition = { ...definition, multiple: true, granted: false, revision: tileRevision };
  const missing = {id: 'ferry-reader', title: 'Ferry reader', scriptPath: 'scripts/tools/lecteur été.RHAI'};
  const catalog = {revision: '2', definitions: [publicDefinition], unavailable: [missing], notices: []};
  assert.deepEqual(parseUserTiles(JSON.stringify(catalog)), catalog);
  assert.throws(() => parseUserTiles(JSON.stringify({...catalog, unavailable: [{...missing, granted: true}]})),
    /Invalid unavailable user tile/);
  assert.throws(() => parseUserTiles(JSON.stringify({...catalog, unavailable: new Array(64).fill(missing)})),
    /Invalid native user tile catalog/);
  for (const scriptPath of [
    '/profile/scripts/reader.rhai', 'C:/profile/scripts/reader.rhai', 'scripts\\reader.rhai',
    'scripts/../reader.rhai', 'scripts/./reader.rhai', 'scripts//reader.rhai', 'scripts/C:/reader.rhai',
  ]) {
    assert.throws(() => parseUserTiles(JSON.stringify({...catalog, unavailable: [{...missing, scriptPath}]})),
      /Invalid unavailable user tile/);
  }
});

test('preview accepts only bounded source and a capability declaration, never session access', () => {
  assert.deepEqual(requests.userTilePreview.parse([definition.source, true]), [definition.source, true]);
  for (const args of [
    [' ', true], ['💬'.repeat(16_385), true], [definition.source, {session: row.id, granted: true}],
  ]) {
    assert.throws(() => requests.userTilePreview.parse(args), /Invalid user tile preview/);
  }
  assert.throws(() => requests.userTiles.parse(['/tmp/tile-store']), /Invalid user tile catalog revision/);
});

test('rejects malformed or unbounded tile views before forwarding them', () => {
  const node = { type: 'text', props: { text: '1' } };
  const view = { type: 'column', children: [node] };
  assert.deepEqual(parseTileNode(JSON.stringify(view)), view);
  for (const invalid of [
    { ...node, props: [] },
    { ...node, id: 4 },
    { ...node, children: { type: 'text' } },
    { ...node, hidden: true },
    { ...node, props: { text: 'x'.repeat(1_048_576) } },
    { ...view, children: new Array(2_000).fill(node) },
  ]) {
    assert.throws(() => parseTileNode(JSON.stringify(invalid)), /Invalid user tile view/);
  }
});

test('detached gesture requests carry only an allowlisted tile action', () => {
  assert.deepEqual(bridgeRequests.detachedGesture.parse(['surfacesOpenFile']), ['surfacesOpenFile']);
  assert.deepEqual(bridgeRequests.detachedGesture.parse(['peersAnswerRemoteDecision']), ['peersAnswerRemoteDecision']);
  for (const action of ['terminalStart', 'deleteSession', 'authorizeTileWindow', 'surfaceOpenFile', '', null, 1]) {
    assert.throws(() => bridgeRequests.detachedGesture.parse([action]), /Invalid detached gesture action/);
  }
  assert.throws(() => bridgeRequests.detachedGesture.parse(['surfacesOpenFile', 'extra']), /expects 1 arguments/);
});

test('notes close IPC accepts only correlated decisions and explicit readiness', () => {
  assert.deepEqual(requests.answerNotesClose.parse([1, 'cancel']), [1, 'cancel']);
  assert.deepEqual(bridgeRequests.notesCloseReady.parse([false]), [false]);
  for (const id of [null, '1', 0, -1, 1.5, NaN, Infinity, Number.MAX_SAFE_INTEGER + 1]) {
    assert.throws(() => requests.answerNotesClose.parse([id, 'allow']), /Invalid notes close answer/);
  }
  assert.throws(() => requests.answerNotesClose.parse([1, 'save']), /Invalid notes close answer/);
  assert.throws(() => bridgeRequests.notesCloseReady.parse([1]), /Invalid notes close readiness/);
});
