import {createContext, useContext} from 'react';
import type {SessionActivitySnapshot} from '../shared/sessionActivity';
import {sessionStateIds, type SessionChanges} from '../shared/api';

export type SessionInvalidation = Pick<SessionChanges, 'resync' | 'changed' | 'removed' | 'deltas'>;

type StateChange = Omit<SessionInvalidation, 'deltas'>;
interface SessionReads {
  activity(id: string): Promise<SessionActivitySnapshot>;
  invalidateActivity(id: string): void;
  subscribe(listener: (changes: StateChange) => void, id?: string): () => void;
  subscribeTranscript(listener: (changes: SessionInvalidation) => void): () => void;
}

export const SessionFeed = createContext<SessionReads | null>(null);
export const useSessionFeed = () => useContext(SessionFeed)!;

export function sessionStateChanged({resync, changed, removed}: StateChange, id: string) {
  return resync || changed.includes(id) || removed.includes(id);
}

const resync: SessionInvalidation = {resync: true, changed: [], removed: []};
const fallbackIntervalMs = 4_000;

export function createSessionChangeFeed(loadActivity: (id: string) => Promise<SessionActivitySnapshot>) {
  const pending = new Map<string, Promise<SessionActivitySnapshot>>();
  const transcripts = new Set<(changes: SessionInvalidation) => void>();
  const listeners = new Set<(changes: StateChange) => void>();
  function publish(changes: SessionInvalidation) {
    for (const listener of transcripts) listener(changes);
    // Appending assistant text doesn't change controls or the job/agent roster.
    const changed = sessionStateIds(changes);
    if (!changes.resync && !changed.length && !changes.removed.length) return;
    // Even a different session can be a delegated child of the pending read.
    pending.clear();
    const state = changes.deltas ? {resync: changes.resync, changed, removed: changes.removed} : changes;
    for (const listener of listeners) listener(state);
  }
  return {
    // Chat, Agents and Jobs use the same native projection. Never cache a settled read.
    activity(id: string) {
      const existing = pending.get(id);
      if (existing) return existing;
      const read = loadActivity(id).finally(() => {
        if (pending.get(id) === read) pending.delete(id);
      });
      pending.set(id, read);
      return read;
    },
    invalidateActivity(id: string) {
      pending.delete(id);
    },
    subscribeTranscript(listener: (changes: SessionInvalidation) => void) {
      transcripts.add(listener);
      return () => { transcripts.delete(listener); };
    },
    subscribe(listener: (changes: StateChange) => void, id?: string) {
      const notify = id === undefined ? listener : (changes: StateChange) => {
        if (sessionStateChanged(changes, id)) listener(changes);
      };
      listeners.add(notify);
      return () => { listeners.delete(notify); };
    },
    publish,
    resync: () => publish(resync),
    connect(watch: (listener: (changes: SessionChanges | null) => void) => () => void) {
      let fallback: ReturnType<typeof setInterval> | undefined;
      function receive(changes: SessionChanges | null) {
        if (changes) {
          const recovered = fallback !== undefined;
          clearInterval(fallback);
          fallback = undefined;
          if (recovered && !changes.resync) publish({...resync, removed: changes.removed});
          else if (changes.resync || changes.changed.length || changes.removed.length) publish(changes);
        } else if (fallback === undefined) {
          fallback = setInterval(() => publish(resync), fallbackIntervalMs);
          publish(resync);
        }
      }
      let unsubscribe: (() => void) | undefined;
      try {
        unsubscribe = watch(receive);
      } catch {
        receive(null);
      }
      return () => {
        unsubscribe?.();
        clearInterval(fallback);
        pending.clear();
      };
    },
  };
}
