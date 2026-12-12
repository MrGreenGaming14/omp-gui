import assert from 'node:assert/strict';
import { test } from 'node:test';
import type {ProfileLayout} from '../../shared/profiles';
import {
  BUILTIN_TILES, decodeLayout, defaultLayout, isBuiltinTile, LEGACY_TILE_IDS, MAX_LAYOUT_TILES, parseLayout,
  type LayoutState, type Pane, type Split, type Tile, type Tree,
} from '../../shared/layout';
import {TILE_CATALOG} from './catalog';
import {adjacentPaneInDirection, reducer, updateLayout, type LayoutAction} from './model';
import {electronLayoutToProfileLayout, profileLayoutForSave, profileLayoutToElectronLayout, profileTabToTile} from './profileLayout';

function pane(tree: Tree): Pane {
  assert.ok(tree.type === 'pane');
  return tree;
}

function split(tree: Tree): Split {
  assert.ok(tree.type === 'split');
  return tree;
}

test('a blank pane survives reload and is filled, not stacked, by the first open or drop', () => {
  const layout = {main: {tabs: ['blank'], active: 0}, hidden: [], windows: []};
  const state = decodeLayout(profileLayoutToElectronLayout(layout));
  assert.deepEqual(electronLayoutToProfileLayout(state), layout);
  const opened = reducer(state, {type: 'open', pane: state.focus, tile: 'chat'});
  assert.deepEqual(pane(opened.root).tabs, ['chat']);
  const beside = reducer(state, {type: 'move', pane: state.focus, tile: 'files', zone: 'right'});
  const dropped = reducer(beside, {type: 'move', pane: state.focus, tile: 'files', zone: 'center'});
  assert.deepEqual(pane(dropped.root).tabs, ['files']);
  assert.deepEqual(electronLayoutToProfileLayout(state), layout);
});

test('same-pane drops insert before the named tab in either direction', () => {
  let state = defaultLayout();
  state = reducer(state, {type: 'open', pane: 'chat', tile: 'composer'});
  state = reducer(state, {type: 'open', pane: 'chat', tile: 'decisions'});
  const original = state;
  state = reducer(state, {type: 'move', tile: 'chat', pane: 'chat', zone: 'center', before: 'decisions'});
  assert.deepEqual(pane(split(state.root).second).tabs, ['composer', 'chat', 'decisions']);
  state = reducer(state, {type: 'move', tile: 'decisions', pane: 'chat', zone: 'center', before: 'composer'});
  assert.deepEqual(pane(split(state.root).second).tabs, ['decisions', 'composer', 'chat']);
  state = reducer(state, {type: 'move', tile: 'decisions', pane: 'chat', zone: 'center'});
  assert.deepEqual(pane(split(state.root).second).tabs, ['composer', 'chat', 'decisions']);
  state = reducer(state, {type: 'move', tile: 'chat', pane: 'chat', zone: 'center', before: 'chat'});
  assert.deepEqual(pane(split(state.root).second).tabs, ['composer', 'chat', 'decisions']);
  assert.equal(pane(split(state.root).second).active, 'chat');
  assert.deepEqual(pane(split(original.root).second).tabs, ['chat', 'composer', 'decisions']);
});

test('cross-pane drops that empty the source collapse the divider without losing the destination', () => {
  let state = reducer(defaultLayout(), {type: 'open', pane: 'chat', tile: 'composer'});
  state = reducer(state, {type: 'move', pane: 'chat', tile: 'sidebar', zone: 'center', before: 'composer'});
  assert.deepEqual(state.root, {type: 'pane', id: 'chat', tabs: ['chat', 'sidebar', 'composer'], active: 'sidebar'});
  assert.equal(state.focus, 'chat');
  state = reducer(state, {type: 'open', pane: 'chat', tile: 'composer'});
  assert.deepEqual(pane(state.root).tabs, ['chat', 'sidebar', 'composer']);
  assert.equal(pane(state.root).active, 'composer');
});

test('each edge splits only its target and places the new tile on the requested side', () => {
  const state = defaultLayout();
  for (const [zone, axis, newFirst] of [
    ['left', 'row', true], ['right', 'row', false], ['top', 'column', true], ['bottom', 'column', false],
  ] as const) {
    const action = {type: 'move', tile: 'composer', pane: 'chat', zone} as const;
    const moved = reducer(state, action);
    const root = split(moved.root);
    const nested = split(root.second);
    const composer = pane(newFirst ? nested.first : nested.second);
    const chat = pane(newFirst ? nested.second : nested.first);
    assert.equal(nested.axis, axis, zone);
    assert.equal(chat.id, 'chat', zone);
    assert.equal(composer.active, 'composer', zone);
    assert.equal(moved.focus, composer.id, zone);
    assert.equal(pane(root.first).active, 'sidebar', zone);
    assert.deepEqual(moved, reducer(state, action), zone);
  }
});

test('a saved Notes split reopens beside Chat without replacing it', () => {
  const state = reducer(defaultLayout(), {type: 'move', tile: 'notes', pane: 'chat', zone: 'right'});
  const restored = decodeLayout(JSON.parse(JSON.stringify(state)));
  const pair = split(split(restored.root).second);
  assert.equal(pane(pair.first).active, 'chat');
  assert.equal(pane(pair.second).active, 'notes');
  assert.equal(pair.axis, 'row');
});

test('edge drops never leave an empty source pane or duplicate an existing tile', () => {
  const initial = defaultLayout();
  assert.strictEqual(reducer(initial, {type: 'move', tile: 'chat', pane: 'chat', zone: 'bottom'}), initial);
  let state = reducer(initial, {type: 'open', pane: 'chat', tile: 'composer'});
  state = reducer(state, {type: 'move', tile: 'composer', pane: 'chat', zone: 'bottom'});
  const splitChat = split(split(state.root).second);
  assert.deepEqual(pane(splitChat.first).tabs, ['chat']);
  assert.deepEqual(pane(splitChat.second).tabs, ['composer']);
  state = reducer(state, {type: 'move', tile: 'sidebar', pane: 'chat', zone: 'top'});
  const root = split(state.root);
  assert.equal(root.id, splitChat.id);
  assert.deepEqual(pane(root.second), pane(splitChat.second));
  assert.deepEqual(pane(split(root.first).first).tabs, ['sidebar']);
  assert.deepEqual(pane(split(root.first).second).tabs, ['chat']);
});

test('closing a tab retains the active neighbor, and closing a pane hands focus to its sibling', () => {
  let state = defaultLayout();
  state = reducer(state, {type: 'open', pane: 'chat', tile: 'composer'});
  state = reducer(state, {type: 'open', pane: 'chat', tile: 'decisions'});
  state = reducer(state, {type: 'select', pane: 'chat', tile: 'composer'});
  const closedInactive = reducer(state, {type: 'close', tile: 'chat'});
  assert.equal(pane(split(closedInactive.root).second).active, 'composer');
  state = reducer(state, {type: 'close', tile: 'composer'});
  assert.equal(pane(split(state.root).second).active, 'decisions');
  state = reducer(state, {type: 'close', tile: 'decisions'});
  assert.equal(pane(split(state.root).second).active, 'chat');
  state = reducer(state, {type: 'maximize', pane: 'chat'});
  state = reducer(state, {type: 'close', tile: 'chat'});
  assert.equal(pane(state.root).active, 'sidebar');
  assert.equal(state.focus, 'sidebar');
  assert.equal(state.maximized, null);
  assert.strictEqual(reducer(state, {type: 'close', tile: 'sidebar'}), state);
});

test('resizing a nested divider clamps the ratio while leaving its outer divider intact', () => {
  const state = reducer(defaultLayout(), {type: 'move', tile: 'composer', pane: 'chat', zone: 'bottom'});
  const root = split(state.root);
  const nested = split(root.second);
  const small = reducer(state, {type: 'resize', split: nested.id, ratio: -0.1});
  const large = reducer(small, {type: 'resize', split: nested.id, ratio: 1.1});
  assert.equal(split(split(small.root).second).ratio, 0.05);
  assert.equal(split(split(large.root).second).ratio, 0.95);
  assert.equal(split(large.root).ratio, root.ratio);
  assert.strictEqual(reducer(large, {type: 'resize', split: nested.id, ratio: NaN}), large);
});

test('locked layouts still allow tab selection and pane focus but reject edit actions', () => {
  let state = reducer(defaultLayout(), {type: 'open', pane: 'chat', tile: 'composer'});
  state = reducer(state, {type: 'move', pane: 'chat', tile: 'decisions', zone: 'bottom'});
  const root = split(state.root);
  const decisions = pane(split(root.second).second);
  state = reducer(state, {type: 'hide', pane: decisions.id});
  state = reducer(state, {type: 'lock'});
  const edits: LayoutAction[] = [
    {type: 'move', pane: 'sidebar', tile: 'composer', zone: 'center'},
    {type: 'resize', split: root.id, ratio: 0.7},
    {type: 'open', pane: 'sidebar', tile: 'decisions'},
    {type: 'replace', pane: 'chat', tile: 'decisions'},
    {type: 'swap', pane: 'chat', target: 'sidebar'},
    {type: 'close', tile: 'composer'},
    {type: 'maximize', pane: 'chat'},
    {type: 'hide', pane: 'sidebar'},
    {type: 'restore', pane: decisions.id},
    {type: 'reset'},
  ];
  for (const action of edits) assert.strictEqual(reducer(state, action), state, action.type);
  state = reducer(state, {type: 'select', pane: 'chat', tile: 'chat'});
  assert.equal(pane(split(state.root).second).active, 'chat');
  state = reducer(state, {type: 'focus', pane: 'sidebar'});
  assert.equal(state.focus, 'sidebar');
  assert.deepEqual(reducer(reducer(state, {type: 'lock'}), {type: 'reset'}), defaultLayout());
});

test('maximize toggles without flattening splits and focusing another pane restores the grid', () => {
  const state = defaultLayout();
  const maximized = reducer(state, {type: 'maximize', pane: 'sidebar'});
  assert.equal(maximized.maximized, 'sidebar');
  const restored = reducer(maximized, {type: 'maximize', pane: 'sidebar'});
  assert.equal(restored.maximized, null);
  assert.deepEqual(restored.root, state.root);
  const focused = reducer(maximized, {type: 'select', pane: 'chat', tile: 'chat'});
  assert.equal(focused.maximized, null);
  assert.equal(focused.focus, 'chat');
});

test('hiding and restoring a stack round-trips its order, active tile and original placement', () => {
  let state = reducer(defaultLayout(), {type: 'open', pane: 'sidebar', tile: 'composer'});
  state = reducer(state, {type: 'move', pane: 'chat', tile: 'decisions', zone: 'bottom'});
  state = reducer(state, {type: 'resize', split: state.root.id, ratio: 0.37});
  state = reducer(state, {type: 'maximize', pane: 'sidebar'});
  const hidden = reducer(state, {type: 'hide', pane: 'sidebar'});
  assert.deepEqual(hidden.root, split(state.root).second);
  assert.equal(hidden.maximized, null);
  assert.equal(hidden.focus, 'chat');
  const fromDisk = parseLayout(JSON.parse(JSON.stringify(hidden)));
  assert.ok(fromDisk);
  const restored = reducer(fromDisk, {type: 'restore', pane: 'sidebar'});
  assert.deepEqual(restored.root, state.root);
  assert.equal(restored.focus, 'sidebar');
  assert.deepEqual(restored.hidden, []);
  const revealed = reducer(fromDisk, {type: 'open', pane: 'chat', tile: 'sidebar'});
  assert.deepEqual(pane(split(revealed.root).first).tabs, ['sidebar', 'composer']);
  assert.equal(pane(split(revealed.root).first).active, 'sidebar');
});

test('restoring beside a missing sibling uses current focus, not a new pane with a recycled ID', () => {
  let state = reducer(defaultLayout(), {type: 'move', pane: 'chat', tile: 'composer', zone: 'top'});
  const formerSibling = pane(split(split(state.root).second).first).id;
  state = reducer(state, {type: 'hide', pane: 'chat'});
  state = reducer(state, {type: 'close', tile: 'composer'});
  assert.strictEqual(reducer(state, {type: 'hide', pane: 'sidebar'}), state);
  state = reducer(state, {type: 'move', pane: 'sidebar', tile: 'decisions', zone: 'right'});
  assert.notEqual(pane(split(state.root).second).id, formerSibling);
  state = reducer(state, {type: 'focus', pane: 'sidebar'});
  const restored = reducer(state, {type: 'restore', pane: 'chat'});
  const root = split(restored.root);
  const restoredBranch = split(root.first);
  assert.equal(restoredBranch.axis, 'column');
  assert.equal(pane(restoredBranch.first).active, 'sidebar');
  assert.equal(pane(restoredBranch.second).active, 'chat');
  assert.equal(pane(root.second).active, 'decisions');
});

test('swap moves stacks without changing their divider; replace affects only the active slot', () => {
  let state = reducer(defaultLayout(), {type: 'open', pane: 'sidebar', tile: 'composer'});
  const root = split(state.root);
  state = reducer(state, {type: 'swap', pane: 'sidebar', target: 'chat'});
  assert.deepEqual(state.root, {...root, first: root.second, second: root.first});
  assert.strictEqual(reducer(state, {type: 'replace', pane: 'sidebar', tile: 'chat'}), state);
  state = reducer(state, {type: 'replace', pane: 'sidebar', tile: 'decisions'});
  assert.deepEqual(split(state.root).second, {type: 'pane', id: 'sidebar', tabs: ['sidebar', 'decisions'], active: 'decisions'});
});

test('placing a hidden tab in another pane keeps the remaining hidden tabs restorable', () => {
  let state = reducer(defaultLayout(), {type: 'open', pane: 'sidebar', tile: 'composer'});
  state = reducer(state, {type: 'hide', pane: 'sidebar'});
  state = reducer(state, {type: 'replace', pane: 'chat', tile: 'composer'});
  assert.deepEqual(pane(state.root).tabs, ['composer']);
  state = reducer(state, {type: 'restore', pane: 'sidebar'});
  assert.deepEqual(split(state.root).first, {type: 'pane', id: 'sidebar', tabs: ['sidebar'], active: 'sidebar'});
  assert.equal(pane(split(state.root).second).active, 'composer');
});

test('a previously saved hidden stack without placement can be restored beside the focused pane', () => {
  const state = defaultLayout();
  const hidden = pane(split(state.root).first);
  const root = pane(split(state.root).second);
  const previous = parseLayout({...state, root, hidden: [hidden]});
  assert.ok(previous);
  const restored = reducer(previous, {type: 'restore', pane: hidden.id});
  assert.deepEqual(split(restored.root).first, root);
  assert.deepEqual(split(restored.root).second, hidden);
});

test('persistence rejects structurally invalid layouts and decode falls back for malformed structures', () => {
  const state = defaultLayout();
  const root = split(state.root);
  const extra = {type: 'pane', id: 'extra', active: 'composer', tabs: ['composer']};
  const malformedCases: [string, unknown][] = [
    ['non-object root', null],
    ['array root', []],
    ['missing required state field', {root: state.root, focus: state.focus, locked: false}],
    ['invalid locked flag', {...state, locked: 'false'}],
    ['invalid maximized type', {...state, maximized: 42}],
    ['missing pane focus', {...state, focus: 'missing'}],
    ['split as focus', {...state, focus: root.id}],
    ['split as maximized pane', {...state, maximized: root.id}],
    ['empty pane', {...state, root: {...root, first: {...root.first, tabs: []}}}],
    ['non-string tab', {...state, root: {...root, second: {...root.second, tabs: [42], active: 'chat'}}}],
    ['empty string tab', {...state, root: {...root, second: {...root.second, tabs: [''], active: 'chat'}}}],
    ['oversized tab id', {...state, root: {...root, second: {...root.second, tabs: ['x'.repeat(257)], active: 'chat'}}}],
    ['non-string active', {...state, root: {...root, first: {...root.first, active: null}}}],
    ['empty string active', {...state, root: {...root, first: {...root.first, active: ''}}}],
    ['invalid split axis', {...state, root: {...root, axis: 'diagonal'}}],
    ['duplicate id across node kinds', {...state, root: {...root, first: {...root.first, id: root.id}}}],
    ['oversized id', {...state, root: {...root, id: 'a'.repeat(65)}}],
    ['invalid split ratio', {...state, root: {...root, ratio: 1}}],
    ['non-finite split ratio', {...state, root: {...root, ratio: Infinity}}],
    ['unknown state field', {...state, settingsPath: '/elsewhere'}],
    ['non-array hidden', {...state, hidden: {}}],
    ['id shared with a hidden pane', {...state, hidden: [{...extra, id: 'chat'}]}],
    ['hidden placement claims a visible split id', {...state, hidden: [{...extra, placement: {split: root.id, beside: 'chat', axis: 'row', ratio: 0.5, after: true}}]}],
    ['hidden placement with invalid ratio', {...state, hidden: [{...extra, placement: {split: 's1', beside: 'chat', axis: 'row', ratio: 0.01, after: true}}]}],
  ];
  for (const [reason, invalid] of malformedCases) {
    assert.equal(parseLayout(invalid), null, reason);
    assert.deepEqual(decodeLayout(invalid), state, reason);
  }

  const strictOnlyCases: [string, unknown][] = [
    ['unknown tile', {...state, root: {...root, second: {...root.second, tabs: ['mail'], active: 'mail'}}}],
    ['active tab absent from pane', {...state, root: {...root, first: {...root.first, active: 'decisions'}}}],
    ['duplicate tab in one pane', {...state, root: {...root, second: {...root.second, tabs: ['chat', 'chat']}}}],
    ['duplicate tile across panes', {...state, root: {...root, second: {...root.second, tabs: ['chat', 'sidebar']}}}],
    ['tab shared with a hidden pane', {...state, hidden: [{...extra, tabs: ['composer', 'chat']}]}],
  ];
  for (const [reason, invalid] of strictOnlyCases) {
    assert.equal(parseLayout(invalid), null, reason);
  }
});

test('catalog entries have unique IDs, titles and icons, and aliases target catalog entries', () => {
  assert.equal(MAX_LAYOUT_TILES, 64);
  assert.equal(new Set(BUILTIN_TILES).size, BUILTIN_TILES.length);
  for (const requiredId of ['agents', 'jobs', 'session', 'session-activity', 'btw', 'harnesses', 'tools', 'sandbox', 'process-manager', 'surfaces', 'screen.sessions', 'screen.projects', 'screen.models', 'screen.agents', 'screen.workflows', 'usage', 'screen.updates', 'appearance', 'profiles', 'buttons', 'peers', 'screen.peers', 'remote-shell']) {
    assert.ok(isBuiltinTile(requiredId), `missing catalog entry ${requiredId}`);
  }
  for (const id of BUILTIN_TILES) {
    assert.ok(TILE_CATALOG[id].title.trim(), `missing title for ${id}`);
    assert.ok(TILE_CATALOG[id].icon.trim(), `missing icon for ${id}`);
  }
  assert.equal(LEGACY_TILE_IDS['screen.decisions'], 'decisions');
  for (const [alias, target] of Object.entries(LEGACY_TILE_IDS)) {
    assert.ok(isBuiltinTile(target), `alias ${alias} points to unknown target ${target}`);
  }
});

test('decodeLayout aliases legacy tile IDs while parseLayout stays strict', () => {
  const base = defaultLayout();
  const root = split(base.root);
  const raw = {
    ...base,
    root: {
      ...root,
      second: {type: 'pane', id: 'chat', tabs: ['chat', 'screen.decisions'], active: 'screen.decisions'},
    },
    hidden: [{type: 'pane', id: 'extra', tabs: ['notes'], active: 'notes'}],
  };
  assert.equal(parseLayout(raw), null);
  const decoded = decodeLayout(raw);
  assert.deepEqual(pane(split(decoded.root).second), {
    type: 'pane',
    id: 'chat',
    tabs: ['chat', 'decisions'],
    active: 'decisions',
  });

  const hiddenAlias = {
    ...base,
    hidden: [{type: 'pane', id: 'extra', tabs: ['screen.decisions'], active: 'screen.decisions'}],
  };
  assert.equal(parseLayout(hiddenAlias), null);
  assert.deepEqual(decodeLayout(hiddenAlias).hidden, [
    {type: 'pane', id: 'extra', tabs: ['decisions'], active: 'decisions'},
  ]);
});

test('decodeLayout drops duplicate tabs from aliases keeping first and repairs active', () => {
  const base = defaultLayout();
  const root = split(base.root);

  const aliasFirst = {
    ...base,
    root: {
      ...root,
      second: {type: 'pane', id: 'chat', tabs: ['screen.decisions', 'decisions'], active: 'screen.decisions'},
    },
  };
  assert.deepEqual(pane(split(decodeLayout(aliasFirst).root).second), {
    type: 'pane',
    id: 'chat',
    tabs: ['decisions'],
    active: 'decisions',
  });

  const canonicalFirst = {
    ...base,
    root: {
      ...root,
      second: {type: 'pane', id: 'chat', tabs: ['decisions', 'screen.decisions'], active: 'screen.decisions'},
    },
  };
  assert.deepEqual(pane(split(decodeLayout(canonicalFirst).root).second), {
    type: 'pane',
    id: 'chat',
    tabs: ['decisions'],
    active: 'decisions',
  });

  const crossPaneRepair = {
    ...base,
    root: {
      ...root,
      first: {type: 'pane', id: 'sidebar', tabs: ['sidebar', 'decisions'], active: 'sidebar'},
      second: {type: 'pane', id: 'chat', tabs: ['screen.decisions', 'chat'], active: 'screen.decisions'},
    },
  };
  const repaired = decodeLayout(crossPaneRepair);
  assert.deepEqual(pane(split(repaired.root).first).tabs, ['sidebar', 'decisions']);
  assert.deepEqual(pane(split(repaired.root).second), {
    type: 'pane',
    id: 'chat',
    tabs: ['chat'],
    active: 'chat',
  });

  const crossPaneCollapse = {
    ...base,
    focus: 'chat',
    root: {
      ...root,
      first: {type: 'pane', id: 'sidebar', tabs: ['decisions'], active: 'decisions'},
      second: {type: 'pane', id: 'chat', tabs: ['screen.decisions'], active: 'screen.decisions'},
    },
  };
  const collapsed = decodeLayout(crossPaneCollapse);
  assert.deepEqual(collapsed.root, {type: 'pane', id: 'sidebar', tabs: ['decisions'], active: 'decisions'});
  assert.equal(collapsed.focus, 'sidebar');

  const hiddenDuplicate = {
    ...base,
    root: {
      ...root,
      second: {type: 'pane', id: 'chat', tabs: ['chat', 'decisions'], active: 'chat'},
    },
    hidden: [
      {type: 'pane', id: 'h1', tabs: ['screen.decisions', 'notes'], active: 'screen.decisions'},
      {type: 'pane', id: 'h2', tabs: ['screen.decisions'], active: 'screen.decisions'},
    ],
  };
  const decodedHidden = decodeLayout(hiddenDuplicate);
  assert.deepEqual(decodedHidden.hidden, [
    {type: 'pane', id: 'h1', tabs: ['notes'], active: 'notes'},
  ]);
});

test('decodeLayout drops unknown tabs, collapses empty panes and splits, and keeps focus valid', () => {
  const base = defaultLayout();
  const root = split(base.root);

  const partial = {
    ...base,
    root: {
      ...root,
      second: {type: 'pane', id: 'chat', tabs: ['unknown.a', 'chat', 'unknown.b'], active: 'unknown.a'},
    },
  };
  assert.deepEqual(pane(split(decodeLayout(partial).root).second), {
    type: 'pane',
    id: 'chat',
    tabs: ['chat'],
    active: 'chat',
  });

  const focusedSecondCollapsed = {
    ...base,
    focus: 'chat',
    maximized: 'chat',
    root: {
      ...root,
      second: {type: 'pane', id: 'chat', tabs: ['mail'], active: 'mail'},
    },
  };
  assert.deepEqual(decodeLayout(focusedSecondCollapsed), {
    root: {type: 'pane', id: 'sidebar', tabs: ['sidebar'], active: 'sidebar'},
    focus: 'sidebar',
    locked: false,
    maximized: null,
  });

  const focusedFirstNested = {
    ...base,
    focus: 'dead',
    maximized: 'notesPane',
    root: {
      type: 'split',
      id: 'outer',
      axis: 'row',
      ratio: 0.3,
      first: {type: 'pane', id: 'dead', tabs: ['unknown.models'], active: 'unknown.models'},
      second: {
        type: 'split',
        id: 'inner',
        axis: 'column',
        ratio: 0.5,
        first: {type: 'pane', id: 'chat', tabs: ['chat'], active: 'chat'},
        second: {type: 'pane', id: 'notesPane', tabs: ['notes'], active: 'notes'},
      },
    },
  };
  const collapsedLeft = decodeLayout(focusedFirstNested);
  assert.equal(collapsedLeft.focus, 'chat');
  assert.equal(collapsedLeft.maximized, 'notesPane');
  assert.equal(split(collapsedLeft.root).id, 'inner');

  const focusPreservedAcrossBranchCollapse = {
    ...base,
    focus: 'chat',
    root: {
      type: 'split',
      id: 'outer',
      axis: 'row',
      ratio: 0.3,
      first: {
        type: 'split',
        id: 'leftSplit',
        axis: 'column',
        ratio: 0.5,
        first: {type: 'pane', id: 'sidebar', tabs: ['sidebar'], active: 'sidebar'},
        second: {type: 'pane', id: 'dead', tabs: ['unknown.only'], active: 'unknown.only'},
      },
      second: {type: 'pane', id: 'chat', tabs: ['chat'], active: 'chat'},
    },
  };
  const preserved = decodeLayout(focusPreservedAcrossBranchCollapse);
  assert.equal(preserved.focus, 'chat');
  assert.deepEqual(pane(split(preserved.root).first), {type: 'pane', id: 'sidebar', tabs: ['sidebar'], active: 'sidebar'});

  const hiddenCollapsed = {
    ...base,
    hidden: [
      {type: 'pane', id: 'deadHidden', tabs: ['unknown.one'], active: 'unknown.one'},
      {type: 'pane', id: 'notesHidden', tabs: ['unknown.two', 'notes'], active: 'unknown.two'},
    ],
  };
  assert.deepEqual(decodeLayout(hiddenCollapsed).hidden, [
    {type: 'pane', id: 'notesHidden', tabs: ['notes'], active: 'notes'},
  ]);

  const allUnknown = {
    ...base,
    root: {
      ...root,
      first: {type: 'pane', id: 'sidebar', tabs: ['unknown.a'], active: 'unknown.a'},
      second: {type: 'pane', id: 'chat', tabs: ['unknown.b'], active: 'unknown.b'},
    },
  };
  assert.deepEqual(decodeLayout(allUnknown), base);
});

test('all-catalog tiles round-trip through persistence and decode', () => {
  let state = defaultLayout();
  for (const tile of BUILTIN_TILES) {
    if (tile === 'sidebar' || tile === 'chat') continue;
    state = reducer(state, {type: 'open', pane: 'chat', tile});
  }
  const serialized = JSON.parse(JSON.stringify(state));
  assert.deepEqual(parseLayout(serialized), state);
  assert.deepEqual(decodeLayout(serialized), state);
  const allPlaced = [...pane(split(state.root).first).tabs, ...pane(split(state.root).second).tabs];
  assert.deepEqual(new Set(allPlaced), new Set(BUILTIN_TILES));
});

const counter = (n: number): Tile => `user:counter:d76a91e2-4dd9-4852-8a1e-${String(n).padStart(12, '0')}`;

test('copies of one definition move, hide and restore by instance key without a catalog', () => {
  const first = counter(1);
  const second = counter(2);
  let state = reducer(defaultLayout(), {type: 'open', pane: 'chat', tile: first});
  state = reducer(state, {type: 'open', pane: 'chat', tile: second});
  state = reducer(state, {type: 'move', pane: 'chat', tile: first, zone: 'right'});
  const stack = pane(split(split(state.root).second).second);
  assert.deepEqual(pane(split(split(state.root).second).first).tabs, ['chat', second]);
  const hidden = reducer(state, {type: 'hide', pane: stack.id});
  const restored = decodeLayout(JSON.parse(JSON.stringify(hidden)));
  assert.deepEqual(restored.hidden?.[0].tabs, [first]);
  assert.equal(pane(split(restored.root).second).active, second);
  const reopened = reducer(restored, {type: 'restore', pane: stack.id});
  assert.deepEqual(reopened.root, state.root);
  assert.equal(parseLayout({...restored, hidden: [{...stack, tabs: [second], active: second}]}), null);
  assert.equal(parseLayout({...restored, hidden: [{...stack, tabs: ['user:../counter:bad'], active: 'user:../counter:bad'}]}), null);
});

test('valid layouts with many nested instances round-trip and cannot grow past the tab budget', () => {
  let state = defaultLayout();
  for (let i = 0; i < MAX_LAYOUT_TILES - 2; i++) {
    state = reducer(state, {type: 'move', pane: 'chat', tile: counter(i), zone: 'right'});
  }
  assert.deepEqual(parseLayout(JSON.parse(JSON.stringify(state))), state);
  const hidden = reducer(state, {type: 'hide', pane: state.focus});
  const tile = counter(MAX_LAYOUT_TILES);
  assert.equal(reducer(hidden, {type: 'open', pane: 'chat', tile}), hidden);
  assert.equal(reducer(hidden, {type: 'move', pane: 'chat', tile, zone: 'bottom'}), hidden);
  assert.deepEqual(reducer(hidden, {type: 'restore', pane: state.focus}).root, state.root);

  const oversized = {
    ...state,
    focus: 'chat',
    root: {type: 'pane', id: 'chat', active: 'chat', tabs: ['chat', ...Array.from({length: MAX_LAYOUT_TILES}, (_, i) => counter(i))]},
  };
  assert.equal(parseLayout(oversized), null);
  assert.deepEqual(decodeLayout(oversized), defaultLayout());
});

test('persistence accepts four nested panes but rejects deep or cyclic untrusted input', () => {
  let valid = reducer(defaultLayout(), {type: 'move', pane: 'chat', tile: 'composer', zone: 'left'});
  valid = reducer(valid, {type: 'move', pane: 'chat', tile: 'decisions', zone: 'bottom'});
  assert.deepEqual(parseLayout(JSON.parse(JSON.stringify(valid))), valid);
  const state: LayoutState = defaultLayout();
  const leaf = split(state.root).first;
  let deep: Tree = leaf;
  for (let i = 0; i < 20_000; i++) {
    deep = {type: 'split', id: `deep-${i}`, axis: 'row', ratio: 0.5, first: deep, second: leaf};
  }
  assert.equal(parseLayout({...state, root: deep}), null);
  assert.deepEqual(decodeLayout({...state, root: deep}), state);
  const cycle = {...split(state.root)};
  cycle.first = cycle;
  assert.equal(parseLayout({...state, root: cycle}), null);
  assert.deepEqual(decodeLayout({...state, root: cycle}), state);
});

test('adjacentPaneInDirection navigates split geometry without wrapping', () => {
  const single: Tree = {type: 'pane', id: 'only', tabs: ['chat'], active: 'chat'};
  for (const direction of ['left', 'right', 'up', 'down'] as const) {
    assert.equal(adjacentPaneInDirection(single, 'only', direction), null, direction);
  }
  assert.equal(adjacentPaneInDirection(defaultLayout().root, 'missing', 'right'), null);

  // Default 2-pane horizontal split: sidebar | chat
  const twoPane = defaultLayout().root;
  assert.equal(adjacentPaneInDirection(twoPane, 'sidebar', 'right'), 'chat');
  assert.equal(adjacentPaneInDirection(twoPane, 'sidebar', 'left'), null);
  assert.equal(adjacentPaneInDirection(twoPane, 'sidebar', 'up'), null);
  assert.equal(adjacentPaneInDirection(twoPane, 'sidebar', 'down'), null);
  assert.equal(adjacentPaneInDirection(twoPane, 'chat', 'left'), 'sidebar');
  assert.equal(adjacentPaneInDirection(twoPane, 'chat', 'right'), null);

  // Asymmetric 4-pane layout:
  //   tl [0..0.5, 0..0.2] | tr [0.5..1, 0..0.6]
  //   bl [0..0.5, 0.2..1] | br [0.5..1, 0.6..1]
  const asymmetric: Tree = {
    type: 'split',
    id: 'root',
    axis: 'row',
    ratio: 0.5,
    first: {
      type: 'split',
      id: 'left-col',
      axis: 'column',
      ratio: 0.2,
      first: {type: 'pane', id: 'tl', tabs: ['sidebar'], active: 'sidebar'},
      second: {type: 'pane', id: 'bl', tabs: ['notes'], active: 'notes'},
    },
    second: {
      type: 'split',
      id: 'right-col',
      axis: 'column',
      ratio: 0.6,
      first: {type: 'pane', id: 'tr', tabs: ['chat'], active: 'chat'},
      second: {type: 'pane', id: 'br', tabs: ['files'], active: 'files'},
    },
  };
  // tl only overlaps tr vertically
  assert.equal(adjacentPaneInDirection(asymmetric, 'tl', 'right'), 'tr');
  assert.equal(adjacentPaneInDirection(asymmetric, 'tl', 'down'), 'bl');
  assert.equal(adjacentPaneInDirection(asymmetric, 'tl', 'up'), null);
  assert.equal(adjacentPaneInDirection(asymmetric, 'tl', 'left'), null);

  // bl [0.2..1.0] overlaps tr [0..0.6] by 0.4 and br [0.6..1.0] by 0.4; br center (0.8) is closer to bl center (0.6) than tr (0.3)
  assert.equal(adjacentPaneInDirection(asymmetric, 'bl', 'right'), 'br');
  assert.equal(adjacentPaneInDirection(asymmetric, 'bl', 'up'), 'tl');
  assert.equal(adjacentPaneInDirection(asymmetric, 'bl', 'down'), null);

  // tr [0..0.6] overlaps tl [0..0.2] by 0.2 and bl [0.2..1.0] by 0.4; bl wins by larger overlap
  assert.equal(adjacentPaneInDirection(asymmetric, 'tr', 'left'), 'bl');
  assert.equal(adjacentPaneInDirection(asymmetric, 'tr', 'down'), 'br');
  assert.equal(adjacentPaneInDirection(asymmetric, 'br', 'left'), 'bl');
  assert.equal(adjacentPaneInDirection(asymmetric, 'br', 'up'), 'tr');
});

function uuid(n: number): string {
  return `00000000-0000-4000-8000-${String(n).padStart(12, '0')}`;
}

test('profile tab ids map legacy, scripted and bar tiles through the single catalog', () => {
  assert.equal(profileTabToTile('screen.decisions'), 'decisions');
  assert.equal(profileTabToTile('bar.review'), 'buttons');
  assert.equal(profileTabToTile('tile.hello#2', () => uuid(9)), `user:hello:${uuid(9)}`);
  assert.equal(profileTabToTile('tile.hello', () => uuid(4)), `user:hello:${uuid(4)}`);
  assert.equal(profileTabToTile('tile.hello#02'), null, 'instance numbers must be canonical');
  assert.equal(profileTabToTile('tile.hello#0'), null);
  assert.equal(profileTabToTile('editor:/tmp/a.txt'), null);
  assert.equal(profileTabToTile('future.view'), null);
});

test('a profile layout becomes an Electron layout with hidden placement and folded windows', () => {
  let n = 0;
  const layout: ProfileLayout = {
    main: {split: 'row', ratio: 0.25, a: {tabs: ['sidebar'], active: 0}, b: {
      split: 'column', ratio: 0.6,
      a: {tabs: ['chat', 'screen.decisions'], active: 1},
      b: {tabs: ['tile.notes', 'tile.notes#2', 'bar.review'], active: 2},
    }},
    hidden: [{tabs: ['btw'], active: 0, beside: 'chat', besideEnd: null, axis: 'row', after: true, ratio: 0.7}],
    windows: [{tab: 'files', width: 900, height: 700}],
  };
  const state = profileLayoutToElectronLayout(layout, () => uuid(++n));
  const root = split(state.root);
  assert.equal(root.ratio, 0.25);
  assert.deepEqual(pane(root.first).tabs, ['sidebar']);
  const right = split(root.second);
  assert.equal(right.ratio, 0.6);
  assert.deepEqual(pane(right.first).tabs, ['chat', 'decisions', 'files']);
  assert.equal(pane(right.first).active, 'decisions');
  assert.deepEqual(pane(right.second).tabs, ['user:notes:' + uuid(1), 'user:notes:' + uuid(2), 'buttons']);
  assert.equal(pane(right.second).active, 'buttons');
  assert.equal(state.focus, 'pane-2');
  assert.deepEqual(state.hidden?.[0], {
    type: 'pane', id: 'pane-4', tabs: ['btw'], active: 'btw',
    placement: {split: 'split-3', beside: 'pane-2', axis: 'row', ratio: 0.7, after: true},
  });
});

test('a profile with only unknown tabs falls back to the default layout', () => {
  const layout: ProfileLayout = {main: {tabs: ['editor:/tmp/a.txt'], active: 0}, hidden: [], windows: []};
  assert.deepEqual(profileLayoutToElectronLayout(layout), defaultLayout());
});

test('the Electron layout converts back to profile tabs, hidden anchors and no detached windows', () => {
  const instance = `user:notes:${uuid(1)}` as Tile;
  const state: LayoutState = {
    root: {type: 'split', id: 'outer', axis: 'row', ratio: 0.3,
      first: {type: 'pane', id: 'side', tabs: ['sidebar'], active: 'sidebar'},
      second: {type: 'split', id: 'inner', axis: 'column', ratio: 0.5,
        first: {type: 'pane', id: 'main', tabs: ['chat', 'decisions', instance], active: 'decisions'},
        second: {type: 'pane', id: 'edge', tabs: ['notes'], active: 'notes'}}},
    focus: 'main',
    locked: true,
    maximized: null,
    hidden: [{type: 'pane', id: 'inspector', tabs: ['files'], active: 'files',
      placement: {split: 'old', beside: 'main', axis: 'row', ratio: 0.6, after: true}}],
  };
  assert.deepEqual(electronLayoutToProfileLayout(state), {
    main: {split: 'row', ratio: 0.3, a: {tabs: ['sidebar'], active: 0}, b: {
      split: 'column', ratio: 0.5,
      a: {tabs: ['chat', 'screen.decisions', 'tile.notes'], active: 1},
      b: {tabs: ['notes'], active: 0},
    }},
    hidden: [{tabs: ['files'], active: 0, beside: 'screen.decisions', besideEnd: null, axis: 'row', after: true, ratio: 0.6}],
    windows: [],
  });
});

test('revealing a docked tile never overwrites unsupported profile tabs or detached windows', () => {
  const layout = profileLayoutToElectronLayout({
    main: {tabs: ['chat', 'future.view', 'notes'], active: 0},
    hidden: [], windows: [{tab: 'files', width: 900, height: 700}],
  });
  assert.equal(profileLayoutForSave(undefined), undefined);
  const revealed = updateLayout({layout, dirty: false}, {type: 'open', pane: layout.focus, tile: 'notes'});
  assert.equal(pane(revealed.layout.root).active, 'notes');
  assert.equal(profileLayoutForSave(revealed), undefined);
  const locked = updateLayout(revealed, {type: 'lock'});
  const focused = updateLayout(locked, {type: 'open', tile: 'files'});
  assert.equal(pane(focused.layout.root).active, 'files');
  assert.equal(profileLayoutForSave(focused), undefined);
  assert.equal(updateLayout(focused, {type: 'open', tile: 'terminal'}), focused);
});

test('only structural changes are saved, and navigation after an edit keeps the edit', () => {
  const layout = reducer(defaultLayout(), {type: 'open', tile: 'notes'});
  const dropped = updateLayout({layout, dirty: false}, {
    type: 'move', pane: 'chat', tile: 'chat', zone: 'center', before: 'notes',
  });
  assert.equal(pane(split(dropped.layout.root).second).active, 'chat');
  assert.equal(profileLayoutForSave(dropped), undefined);
  const maximized = updateLayout(dropped, {type: 'maximize', pane: 'chat'});
  const revealed = updateLayout(maximized, {type: 'open', pane: 'chat', tile: 'sidebar'});
  assert.equal(revealed.layout.focus, 'sidebar');
  assert.equal(revealed.layout.maximized, null);
  assert.equal(profileLayoutForSave(revealed), undefined);
  const added = updateLayout(revealed, {type: 'open', tile: 'files'});
  const selected = updateLayout(added, {type: 'select', pane: 'chat', tile: 'notes'});
  assert.deepEqual(profileLayoutForSave(selected)?.main, {
    split: 'row', ratio: split(layout.root).ratio,
    a: {tabs: ['sidebar', 'files'], active: 1}, b: {tabs: ['chat', 'notes'], active: 1},
  });
});

test('opening a hidden stack is a structural change and obeys the layout lock', () => {
  const layout = reducer(defaultLayout(), {type: 'hide', pane: 'sidebar'});
  const locked = updateLayout({layout, dirty: false}, {type: 'lock'});
  assert.equal(updateLayout(locked, {type: 'open', tile: 'sidebar'}), locked);
  const restored = updateLayout({layout, dirty: false}, {type: 'open', tile: 'sidebar'});
  assert.deepEqual(profileLayoutForSave(restored), electronLayoutToProfileLayout(defaultLayout()));
});
