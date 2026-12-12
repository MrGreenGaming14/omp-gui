import assert from 'node:assert/strict';
import {test} from 'node:test';
import type {LayoutState, Pane, Tile} from '../shared/layout';
import {buildButtonContext, shownTileIds} from './buttonContext';

function pane(id: string, tabs: Tile[], active: Tile): Pane {
  return {type: 'pane', id, tabs, active};
}

const layout: LayoutState = {
  root: {
    type: 'split', id: 'split', axis: 'row', ratio: 0.5,
    first: pane('a', ['chat', 'files'], 'files'),
    second: pane('b', ['chat', 'notes'], 'notes'),
  },
  focus: 'a',
  locked: false,
  maximized: null,
};

test('button context reports the active tile of every visible pane once', () => {
  assert.deepEqual(shownTileIds(undefined), []);
  assert.deepEqual(shownTileIds(layout), ['files', 'notes']);
  const duplicated: LayoutState = {
    ...layout,
    root: {
      type: 'split', id: 'split', axis: 'row', ratio: 0.5,
      first: pane('a', ['chat'], 'chat'),
      second: pane('b', ['chat', 'files'], 'chat'),
    },
  };
  assert.deepEqual(shownTileIds(duplicated), ['chat']);

  assert.deepEqual(shownTileIds({...layout, maximized: 'b'}), ['notes']);
  assert.deepEqual(shownTileIds({...layout, maximized: 'missing'}), []);
});

test('button context carries untrusted workspace values but never a renderer shell folder', () => {
  assert.deepEqual(buildButtonContext({
    session: 'local-session',
    busy: true,
    project: 'Work',
    profile: 'work',
    theme: 'dark',
    layout,
    draft: 'hello',
  }), {
    session: 'local-session',
    busy: true,
    project: 'Work',
    cwd: '',
    profile: 'work',
    theme: 'dark',
    tiles: ['files', 'notes'],
    draft: 'hello',
  });
});
