import {errorMessage} from './sessionActivityModel';

type View<T> = {
  accept: (value: T) => void;
  report?: (error?: string) => void;
  loading?: (active: boolean) => void;
};

export interface RemoteFeed<T> {
  readonly observed: boolean;
  readonly version: number;
  refresh(): Promise<void>;
  commit(started: number, value: T): void | Promise<void>;
  subscribe(accept: View<T>['accept'], report?: View<T>['report'], loading?: View<T>['loading']): () => void;
}

/** Share a read and its next deadline, not a cache of native state or ownership of a command. */
export function remoteFeed<T>(load: () => Promise<T>, cadence?: number | 'focus'): RemoteFeed<T> {
  const views = new Set<View<T>>();
  let version = 0;
  let reading = false;
  let timer: number | undefined;

  function settle() {
    reading = false;
    for (const view of views) view.loading?.(false);
    if (views.size && typeof cadence === 'number') timer = window.setTimeout(refresh, cadence);
  }

  function publish(value: T) {
    version++;
    for (const view of views) {
      view.report?.();
      view.accept(value);
    }
    settle();
  }

  async function refresh() {
    if (!views.size) return;
    window.clearTimeout(timer);
    const request = ++version;
    reading = true;
    for (const view of views) view.loading?.(true);
    try {
      const value = await load();
      if (request !== version) return;
      publish(value);
    } catch (cause) {
      if (request !== version) return;
      for (const view of views) view.report?.(errorMessage(cause));
      settle();
    }
  }

  return {
    refresh,
    get observed() { return views.size > 0; },
    get version() { return version; },
    // A returned projection supersedes a pending poll. If another reply could
    // have overtaken this operation, ask native rather than order by arrival.
    commit(started, value) {
      if (started !== version) return refresh();
      window.clearTimeout(timer);
      publish(value);
    },
    subscribe(accept, report, loading) {
      const view = {accept, report, loading};
      if (!views.size && cadence === 'focus') window.addEventListener('focus', refresh);
      views.add(view);
      if (reading) loading?.(true);
      else void refresh();
      return () => {
        views.delete(view);
        if (!views.size) {
          version++;
          reading = false;
          window.clearTimeout(timer);
          if (cadence === 'focus') window.removeEventListener('focus', refresh);
        }
      };
    },
  };
}
