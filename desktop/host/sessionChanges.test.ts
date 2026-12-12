import assert from 'node:assert/strict';
import {setImmediate} from 'node:timers/promises';
import {test} from 'node:test';
import type {SessionChangesMessage} from '../shared/ipc';
import {startSessionChanges} from './sessionChanges';

test('an empty watch wakes subscribers on startup and recovery but not on ordinary timeouts', async t => {
  t.mock.timers.enable({apis: ['setTimeout']});
  t.mock.method(console, 'warn', () => {});
  const messages: SessionChangesMessage[] = [];
  const cursors: (string | null)[] = [];
  const watch = startSessionChanges({
    async watchSessionChanges(_dir, cursor) {
      cursors.push(cursor);
      if (cursors.length === 3) throw new Error('unavailable');
      if (cursors.length > 4) throw new Error('watch continued after stop');
      if (cursors.length === 4) return JSON.stringify({cursor: '4', resync: false, changed: [], removed: ['gone']});
      return JSON.stringify({cursor: String(cursors.length), resync: false, changed: [], removed: []});
    },
  }, 'store', message => {
    messages.push(message);
    if (message.revision === 3) watch.stop();
  });
  try {
    await setImmediate();
    t.mock.timers.tick(1000);
    await setImmediate();
    assert.deepEqual(cursors, [null, '1', '2', null]);
    assert.deepEqual(messages, [
      {revision: 1, changes: {cursor: '1', resync: true, changed: [], removed: []}},
      {revision: 2, changes: null},
      {revision: 3, changes: {cursor: '4', resync: true, changed: [], removed: ['gone']}},
    ]);
  } finally {
    watch.stop();
  }
});
