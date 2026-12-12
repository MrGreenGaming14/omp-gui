import {useEffect, useState, useSyncExternalStore} from 'react';
import type {ProfilesSnapshot} from '../shared/profiles';

export type ProfilesState = {snapshot?: ProfilesSnapshot; error?: string; loading: boolean; busy: boolean};

export interface ProfilesStore {
  subscribe(listener: () => void): () => void;
  getState(): ProfilesState;
  /** Rereads the active profile; a reply older than the latest write is dropped. */
  refresh(): Promise<void>;
  /** Admit the whole operation, including any outgoing layout save, before its first IPC. */
  edit<T>(work: () => Promise<T>, expectedSlug?: string): Promise<T>;
  /** Publishes the snapshot a profile edit returned. */
  set(snapshot: ProfilesSnapshot): void;
}

export function createProfilesStore(read: () => Promise<ProfilesSnapshot>): ProfilesStore {
  const listeners = new Set<() => void>();
  let state: ProfilesState = {loading: false, busy: false};
  let generation = 0;

  function publish(changes: Partial<ProfilesState>) {
    state = {...state, ...changes};
    for (const listener of listeners) listener();
  }

  function set(snapshot: ProfilesSnapshot) {
    generation++;
    publish({snapshot, loading: false, error: undefined});
  }

  return {
    subscribe(listener) {
      listeners.add(listener);
      return () => { listeners.delete(listener); };
    },
    getState: () => state,
    async refresh() {
      const request = ++generation;
      if (!state.loading) publish({loading: true});
      try {
        const snapshot = await read();
        if (request === generation) set(snapshot);
      } catch (error) {
        if (request === generation) {
          publish({error: profileError(error), loading: false});
        }
      }
    },
    set,
    async edit(work, expectedSlug) {
      if (state.busy) throw new Error('Another profile action is in progress. Try again when it finishes.');
      if (expectedSlug !== undefined && expectedSlug !== state.snapshot?.activeSlug) {
        throw new Error('The active profile changed. Review the current profile before trying again.');
      }
      publish({busy: true});
      try {
        return await work();
      } finally {
        publish({busy: false});
      }
    },
  };
}

let shared: ProfilesStore | undefined;

/** The renderer's one profile snapshot, shared by the Profiles and Buttons tiles and the button bars. */
export function profilesStore(): ProfilesStore {
  return shared ??= createProfilesStore(() => window.omgui.profilesSnapshot());
}

export function useProfiles(): ProfilesState {
  const store = profilesStore();
  return useSyncExternalStore(store.subscribe, store.getState);
}

export function profileError(cause: unknown) {
  return cause instanceof Error && cause.message ? cause.message : String(cause);
}

/** Edits exclude each other across views, but feedback belongs to the initiating editor. */
export function useProfileEditor() {
  const state = useProfiles();
  const [error, setError] = useState<string>();
  const [notice, setNotice] = useState<string>();

  // The workbench restarts this effect each time it shows the tile.
  useEffect(() => {
    void profilesStore().refresh();
  }, []);

  async function mutate(work: () => Promise<string | undefined>) {
    setError(undefined);
    setNotice(undefined);
    try {
      setNotice(await profilesStore().edit(work, state.snapshot?.activeSlug));
    } catch (cause) {
      setError(profileError(cause));
    }
  }

  return {...state, error: error ?? state.error, notice, setError, mutate};
}
