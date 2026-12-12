import type { SessionRow } from '../shared/api';

export function sessionTitle(row: SessionRow) {
  return row.title.trim() || 'Untitled session';
}

interface SessionGroups {
  pinned: SessionRow[];
  projects: Map<string, SessionRow[]>;
  recent: SessionRow[];
}

export function showSession(row: SessionRow, pins: ReadonlySet<string> | null, showDelegated: boolean) {
  return showDelegated || !row.delegated || pins?.has(row.id) === true;
}

export function groupSessions(rows: SessionRow[], terms: string[], pins: ReadonlySet<string> | null, showDelegated = false): SessionGroups {
  const projects = new Map<string, SessionRow[]>();
  const pinned: SessionRow[] = [];
  const recent: SessionRow[] = [];
  for (const row of rows) {
    const project = row.project?.trim();
    if (terms.length) {
      const haystack = `${sessionTitle(row)} ${project ?? ''} ${row.harness ?? ''}`.toLocaleLowerCase();
      if (!terms.every(term => haystack.includes(term))) continue;
    }
    if (pins?.has(row.id)) pinned.push(row);
    else if (project) {
      let group = projects.get(project);
      if (!group) projects.set(project, group = []);
      if (showSession(row, pins, showDelegated)) group.push(row);
    } else if (showSession(row, pins, showDelegated)) recent.push(row);
  }
  return {pinned, projects, recent};
}

export interface SessionSections extends Omit<SessionGroups, 'projects'> {
  projects: {project: string; rows: SessionRow[]; active: boolean; open: boolean}[];
}

export function sessionSections(
  {pinned, projects, recent}: SessionGroups,
  searching: boolean,
  expanded: ReadonlyMap<string, boolean>,
  selection: string | null,
): SessionSections {
  return {
    pinned,
    projects: Array.from(projects, ([project, rows]) => {
      const active = rows.some(row => row.id === selection);
      return {project, rows, active, open: searching || (expanded.get(project) ?? active)};
    }),
    recent,
  };
}

export type HistoryState =
  | { status: 'loading' }
  | { status: 'ready'; rows: SessionRow[] }
  | { status: 'error'; detail: string; rows?: SessionRow[] };

const historyCoalesceMs = 250;

function sameRow(before: SessionRow, after: SessionRow, done: boolean | undefined) {
  return before.id === after.id && before.title === after.title && before.project === after.project
    && before.harness === after.harness && before.node === after.node && before.waiting === after.waiting
    && before.working === after.working && before.done === done && before.bound === after.bound
    && before.delegated === after.delegated && before.updated === after.updated;
}

export function createSessionHistoryLoader(
  listSessions: () => Promise<SessionRow[]>,
  publish: (state: HistoryState) => void,
) {
  let generation = 0;
  let rows: SessionRow[] | undefined;
  let selection: string | null = null;
  let failure: string | undefined;
  let task: Promise<void> | undefined;
  let pending = false;
  let timer: ReturnType<typeof setTimeout> | undefined;

  function publishRows(current: SessionRow[]) {
    publish(failure === undefined ? {status: 'ready', rows: current} : {status: 'error', detail: failure, rows: current});
  }

  function markSeen(id: string | null) {
    selection = id;
    if (id === null || !rows?.some(row => row.id === id && row.done)) return;
    rows = rows.map(row => row.id === id ? {...row, done: false} : row);
    publishRows(rows);
  }

  function remove(id: string) {
    generation++;
    if (!rows?.some(row => row.id === id)) return;
    rows = rows.filter(row => row.id !== id);
    publishRows(rows);
  }

  function refresh({background = false} = {}) {
    clearTimeout(timer);
    timer = undefined;
    if (!background && !rows) {
      failure = undefined;
      publish({status: 'loading'});
    }
    pending = true;
    return task ??= Promise.resolve().then(drain);
  }

  function invalidate() {
    // The subscription handshakes with a resync or an unavailable status.
    // Read immediately after that baseline instead of reading twice on boot.
    if (!task && !rows && failure === undefined) return void refresh({background: true});
    if (timer !== undefined) return;
    timer = setTimeout(() => { void refresh({background: true}); }, historyCoalesceMs);
  }

  async function drain() {
    while (pending) {
      pending = false;
      const request = generation;
      try {
        let next = await listSessions();
        if (request !== generation) continue;
        if (rows) {
          const previous = new Map<string, SessionRow>();
          for (const row of rows) previous.set(row.id, row);
          let merged: SessionRow[] | undefined;
          for (let index = 0; index < next.length; index++) {
            const row = next[index];
            const before = previous.get(row.id);
            // A short turn may end before a history read sees it running.
            const completed = row.id !== selection && row.bound && !row.working && before
              && (before.done || before.working || row.updated > before.updated);
            const done = completed ? true : row.done;
            const retained = before && sameRow(before, row, done) ? before
              : done === row.done ? row : {...row, done};
            if (!merged && rows[index] !== retained) merged = rows.slice(0, index);
            merged?.push(retained);
          }
          if (!merged && rows.length === next.length && failure === undefined) continue;
          next = merged ?? (rows.length === next.length ? rows : rows.slice(0, next.length));
        }
        rows = next;
        failure = undefined;
        publishRows(rows);
      } catch (error) {
        if (request !== generation) continue;
        const detail = error instanceof Error ? error.message : '';
        if (detail === failure) continue;
        failure = detail;
        if (rows) publishRows(rows);
        else publish({status: 'error', detail});
      }
    }
    task = undefined;
  }

  function cancel() {
    clearTimeout(timer);
    timer = undefined;
    pending = false;
    // The IPC call can't be aborted, but must not publish after cleanup.
    generation++;
  }

  return {refresh, invalidate, cancel, markSeen, remove};
}
