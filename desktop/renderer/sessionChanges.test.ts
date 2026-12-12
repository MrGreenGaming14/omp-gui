import assert from 'node:assert/strict';
import {test} from 'node:test';
import type {SessionChanges} from '../shared/api';
import {createSessionChangeFeed, type SessionInvalidation} from './sessionChanges';

test('the fallback resyncs during outages and stops after the feed recovers', t => {
  t.mock.timers.enable({apis: ['setInterval']});
  const feed = createSessionChangeFeed(async () => assert.fail());
  const updates: SessionInvalidation[] = [];
  feed.subscribe(changes => updates.push(changes));
  let receive!: (changes: SessionChanges | null) => void;
  const disconnect = feed.connect(listener => {
    receive = listener;
    return () => {};
  });
  const baseline = {cursor: '1', resync: true, changed: [], removed: []};
  receive(baseline);
  t.mock.timers.tick(60_000);
  assert.deepEqual(updates.splice(0), [baseline]);

  receive(null);
  receive(null);
  assert.deepEqual(updates.splice(0), [{resync: true, changed: [], removed: []}]);
  t.mock.timers.tick(4_000);
  assert.deepEqual(updates.splice(0), [{resync: true, changed: [], removed: []}]);

  const recovered = {...baseline, cursor: '2'};
  const change = {cursor: '3', resync: false, changed: ['a'], removed: ['b']};
  receive(recovered);
  receive(change);
  t.mock.timers.tick(60_000);
  assert.deepEqual(updates.splice(0), [recovered, change]);
  disconnect();
});

test('recovery without a baseline invalidates stale controls even on an empty push', () => {
  const feed = createSessionChangeFeed(async () => assert.fail());
  const updates: SessionInvalidation[] = [];
  feed.subscribe(change => updates.push(change), 'active');
  const disconnect = feed.connect(receive => {
    receive(null);
    receive({cursor: '2', resync: false, changed: [], removed: []});
    return () => {};
  });
  disconnect();
  assert.deepEqual(updates.map(change => change.resync), [true, true]);
});

test('only transcripts see streaming text, even alongside another session finishing or disappearing', async () => {
  const feed = createSessionChangeFeed(async sessionId => ({sessionId, waitBlocked: false, nowMs: 0, agents: [], jobs: []}));
  const delta = {session: 'a', stream: 'stream', from: 0, to: 1, id: '2', role: 'assistant', text: 'reply'} as const;
  const text = {changed: ['a'], removed: [], resync: false, deltas: [delta]};
  const mixed = {...text, changed: ['a', 'b'], removed: ['c']};
  const transcripts: SessionInvalidation[] = [];
  const catalog: SessionInvalidation[] = [];
  const refreshed: string[] = [];
  feed.subscribeTranscript(changes => transcripts.push(changes));
  feed.subscribe(changes => catalog.push(changes));
  for (const id of ['a', 'b', 'c']) feed.subscribe(() => refreshed.push(id), id);
  const pending = feed.activity('a');
  feed.publish(text);
  assert.equal(feed.activity('a'), pending);
  feed.publish(mixed);
  assert.deepEqual(transcripts, [text, mixed]);
  assert.deepEqual(catalog, [{changed: ['b'], removed: ['c'], resync: false}]);
  assert.deepEqual(refreshed, ['b', 'c']);
  await pending;
});

test('panels share pending reads, not stale reads after child changes or manual refreshes', async () => {
  const ids: string[] = [];
  const feed = createSessionChangeFeed(async id => {
    ids.push(id);
    const attempt = ids.length;
    await Promise.resolve();
    throw new Error(`offline ${attempt}`);
  });
  const first = feed.activity('a');
  await Promise.resolve();
  assert.equal(feed.activity('a'), first);
  const other = feed.activity('b');
  feed.publish({changed: ['a'], removed: [], resync: false});
  const next = feed.activity('a');
  assert.notEqual(next, first);
  const afterChildChange = feed.activity('b');
  assert.notEqual(afterChildChange, other);
  feed.invalidateActivity('a');
  const manual = feed.activity('a');
  await Promise.all([assert.rejects(first, /offline 1/), assert.rejects(other, /offline 2/),
    assert.rejects(next, /offline 3/), assert.rejects(afterChildChange, /offline 4/), assert.rejects(manual, /offline 5/)]);
  await assert.rejects(feed.activity('a'), /offline 6/);
  assert.deepEqual(ids, ['a', 'b', 'a', 'b', 'a', 'a']);
});
