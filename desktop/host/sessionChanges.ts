import timers from 'node:timers/promises';
import type {SessionChanges} from '../shared/api';
import {parseSessionChanges, type SessionChangesMessage} from '../shared/ipc';

export interface SessionChangesNative {
  watchSessionChanges(dataDir: string, cursor: string | null, waitMs: number): Promise<string>;
}

export function startSessionChanges(
  native: SessionChangesNative,
  dataDir: string,
  publish: (message: SessionChangesMessage) => void | Promise<void>,
) {
  const stop = new AbortController();
  let cursor: string | null = null;
  let unavailable = false;
  let revision = 0;

  function emit(changes: SessionChanges | null) {
    return publish({revision: ++revision, changes});
  }

  async function watch() {
    while (!stop.signal.aborted) {
      let changes: SessionChanges;
      try {
        changes = parseSessionChanges(JSON.parse(await native.watchSessionChanges(dataDir, cursor, 25_000)));
      } catch (error) {
        if (stop.signal.aborted) return;
        cursor = null;
        if (!unavailable) {
          unavailable = true;
          console.warn('Unable to watch desktop session changes:', error);
          await emit(null);
        }
        try {
          await timers.setTimeout(1_000, undefined, {ref: false, signal: stop.signal});
        } catch (error) {
          if (!stop.signal.aborted) throw error;
        }
        continue;
      }
      if (stop.signal.aborted) return;
      // A fresh watch has no earlier cursor, even if the service reports no edits.
      // Always wake subscribers waiting for startup or recovery.
      if (cursor === null && !changes.resync) {
        changes = {cursor: changes.cursor, resync: true, changed: [], removed: changes.removed};
      }
      cursor = changes.cursor;
      unavailable = false;
      if (changes.resync || changes.changed.length || changes.removed.length) await emit(changes);
    }
  }

  void watch();
  return {
    // Late subscribers must be able to reconcile without replaying main's history.
    snapshot: (): SessionChangesMessage => ({
      revision,
      changes: cursor === null ? null : {cursor, resync: true, changed: [], removed: []},
    }),
    stop: () => stop.abort(),
  };
}
