import assert from 'node:assert/strict';
import { test } from 'node:test';
import { setImmediate } from 'node:timers/promises';
import { createSessionHistoryLoader, groupSessions, sessionSections, sessionTitle, showSession, type HistoryState } from './history';
import { sessionDestination } from './sessionNavigation';
import type { SessionRow } from '../shared/api';

const row: SessionRow = {
  id: 'session-id',
  title: 'Example session',
  project: null,
  harness: null,
  node: 'local',
  waiting: false,
  bound: false,
  updated: 0,
};

test('saved pins appear exactly once and keep history order within each section', () => {
  const station = {...row, id: 'newer', title: 'Map the station routes'};
  const orchard = {...row, id: 'older', title: 'Plan the orchard pilot'};
  const project = {...row, id: 'project', project: 'Garden'};
  const rows = [station, orchard, project];
  const pins = new Set(['project', 'missing', 'older']);
  assert.deepEqual(groupSessions(rows, [], pins), {pinned: [orchard, project], projects: new Map(), recent: [station]});
  assert.deepEqual(groupSessions(rows, ['orchard'], pins), {pinned: [orchard], projects: new Map(), recent: []});
  pins.clear();
  assert.deepEqual(groupSessions(rows, [], pins), {pinned: [], projects: new Map([['Garden', [project]]]), recent: [station, orchard]});
});

test('history, Sessions and navigation hide both project and unfiled delegated children, without hiding pins', () => {
  const parent = {...row, id: 'parent', project: 'Garden'};
  const child = {...parent, id: 'child', title: 'Inspect soil', delegated: true};
  const unfiled = {...child, id: 'unfiled', project: null};
  const rows = [child, unfiled, parent];
  const hidden = groupSessions(rows, [], null);
  assert.deepEqual(hidden.projects.get('Garden'), [parent]);
  assert.deepEqual(hidden.recent, []);
  assert.deepEqual(rows.filter(row => showSession(row, new Set([unfiled.id]), false)).map(sessionTitle),
    ['Inspect soil', parent.title]);
  assert.equal(sessionDestination(sessionSections(hidden, false, new Map(), parent.id), parent.id, 'session.previous'), undefined);
  const shown = groupSessions(rows, [], null, true);
  assert.deepEqual(shown.projects.get('Garden'), [child, parent]);
  assert.deepEqual(shown.recent, [unfiled]);
  assert.deepEqual(rows.filter(row => showSession(row, null, true)), rows);
  assert.deepEqual(groupSessions(rows, ['soil'], null, true).projects.get('Garden'), [child]);
  assert.deepEqual(groupSessions(rows, [], new Set([child.id])).pinned, [child]);
});

test('previous session wraps from the first pin to recents in displayed order', () => {
  const station = {...row, id: 'station'};
  const orchard = {...row, id: 'orchard'};
  const groups = groupSessions([station, orchard], [], new Set([orchard.id]));
  const expanded = new Map();
  assert.equal(sessionDestination(sessionSections(groups, false, expanded, orchard.id), orchard.id, 'session.previous'), station.id);
  assert.equal(sessionDestination(sessionSections(groups, false, expanded, station.id), station.id, 'session.previous'), orchard.id);
});

test('previous session skips collapsed projects but includes their matches during search', () => {
  const pin = {...row, id: 'pin', title: 'Orchard plans'};
  const shown = {...row, id: 'shown', title: 'Orchard estimates', project: 'A'};
  const hidden = {...row, id: 'hidden', title: 'Orchard expenses', project: 'B'};
  const recent = {...row, id: 'recent', title: 'Station plans'};
  const rows = [recent, shown, hidden, pin];
  const pins = new Set([pin.id]);
  const expanded = new Map([['A', true], ['B', false]]);
  const visible = sessionSections(groupSessions(rows, [], pins), false, expanded, recent.id);
  assert.equal(sessionDestination(visible, recent.id, 'session.previous'), shown.id);
  assert.equal(sessionDestination(visible, shown.id, 'session.previous'), pin.id);

  const filtered = sessionSections(groupSessions(rows, ['orchard'], pins), true, expanded, pin.id);
  assert.equal(sessionDestination(filtered, pin.id, 'session.previous'), hidden.id);
  assert.equal(sessionDestination(filtered, recent.id, 'session.previous'), hidden.id);

  const oneMatch = sessionSections(groupSessions(rows, ['station'], pins), true, expanded, recent.id);
  assert.equal(sessionDestination(oneMatch, recent.id, 'session.previous'), undefined);
  const noMatches = sessionSections(groupSessions(rows, ['no match'], pins), true, expanded, recent.id);
  assert.equal(sessionDestination(noMatches, recent.id, 'session.previous'), undefined);
});

test('changes during a history read coalesce into one trailing read', async t => {
  t.mock.timers.enable({apis: ['setTimeout']});
  let resolveFirst!: (rows: SessionRow[]) => void;
  const first = new Promise<SessionRow[]>(resolve => { resolveFirst = resolve; });
  let calls = 0;
  const states: HistoryState[] = [];
  const loader = createSessionHistoryLoader(() => ++calls === 1 ? first : Promise.resolve([row]),
    state => states.push(state));

  const initial = loader.refresh();
  await Promise.resolve();
  loader.invalidate();
  loader.invalidate();
  t.mock.timers.tick(500);
  loader.invalidate();
  t.mock.timers.tick(500);
  assert.equal(calls, 1);

  resolveFirst([]);
  await initial;
  assert.equal(calls, 2);
  assert.deepEqual(states.at(-1), {status: 'ready', rows: [row]});
});

test('a failed history read can be retried to recover the session list', async () => {
  let fail = true;
  const states: HistoryState[] = [];
  const loader = createSessionHistoryLoader(async () => {
    if (fail) throw new Error('History unavailable');
    return [row];
  }, state => states.push(state));

  await loader.refresh();
  assert.deepEqual(states.splice(0), [{ status: 'loading' }, { status: 'error', detail: 'History unavailable' }]);

  fail = false;
  const retry = loader.refresh();
  assert.deepEqual(states.at(-1), { status: 'loading' });
  await retry;
  assert.deepEqual(states.at(-1), { status: 'ready', rows: [row] });
});

test('a background read failure leaves the last usable session rows available', async () => {
  let fail = false;
  const states: HistoryState[] = [];
  const loader = createSessionHistoryLoader(async () => {
    if (fail) throw new Error('History unavailable');
    return [row];
  }, state => states.push(state));
  await loader.refresh();

  fail = true;
  const refresh = loader.refresh({background: true});
  assert.deepEqual(states.at(-1), { status: 'ready', rows: [row] });
  await refresh;
  assert.deepEqual(states.at(-1), { status: 'error', detail: 'History unavailable', rows: [row] });
});

test('a deleted session does not return when a history request settles later or a reread fails', async () => {
  let response = Promise.resolve([row]);
  const states: HistoryState[] = [];
  const loader = createSessionHistoryLoader(() => response, state => states.push(state));
  await loader.refresh();
  response = setImmediate([row]);
  const stale = loader.refresh({background: true});
  await Promise.resolve();
  loader.remove(row.id);
  await stale;
  assert.deepEqual(states.at(-1), {status: 'ready', rows: []});
  response = Promise.reject(new Error('History unavailable'));
  await loader.refresh({background: true});
  assert.deepEqual(states.at(-1), {status: 'error', detail: 'History unavailable', rows: []});
});

test('only unseen completions get a done marker until the session is opened', async () => {
  const selected = {...row, id: 'selected', bound: true, working: true};
  const background = {...selected, id: 'background'};
  const old = {...row, id: 'old'};
  const quick = {...background, id: 'quick', working: false};
  const dropped = {...background, id: 'dropped'};
  let response = [selected, background, old, quick, dropped];
  let state: HistoryState = {status: 'loading'};
  const loader = createSessionHistoryLoader(async () => response, value => { state = value; });
  const done = () => 'rows' in state ? state.rows?.filter(session => session.done).map(session => session.id) : [];

  loader.markSeen(selected.id);
  await loader.refresh();
  assert.deepEqual(done(), []);
  response = response.map(session => session.id === old.id ? session
    : {...session, working: false, bound: session.id !== dropped.id, updated: 1});
  await loader.refresh({background: true});
  assert.deepEqual(done(), [background.id, quick.id]);
  loader.markSeen(background.id);
  assert.deepEqual(done(), [quick.id]);
  await loader.refresh({background: true});
  assert.deepEqual(done(), [quick.id]);
});
