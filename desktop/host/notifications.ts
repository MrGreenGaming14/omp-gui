import {sessionStateIds, type SessionChanges} from '../shared/api';

type Notice = {title: string; body: string};
type DecisionNotice = Notice & {session: string; id: string};
export type Notifier = (notice: Notice) => void;

export interface DecisionNoticesNative {
  pendingDecisionNotices(dataDir: string, ids: readonly string[] | null): Promise<string>;
}

export function systemNotifier(show: Notifier, setting = process.env.OMGUI_NO_SYSTEM_NOTIFICATIONS): Notifier | undefined {
  return setting === '1' ? undefined : show;
}

// Called in order by the host's session watcher, not by the renderer. Keep
// tracking while focused so that blurring won't announce an already seen card.
export function decisionNotices(native: DecisionNoticesNative, dataDir: string,
    isBackground: () => boolean, notify: Notifier, reportError: (error: unknown) => void) {
  let waiting = new Map<string, Set<string>>();
  let needsResync = false;
  return async (changes: SessionChanges | null): Promise<void> => {
    if (!changes) { needsResync = true; return; }
    const resync = changes.resync || needsResync;
    let ids: readonly string[] | null = null;
    if (!resync) {
      for (const session of changes.removed) waiting.delete(session);
      ids = sessionStateIds(changes);
      if (!ids.length) return;
    }
    const wasBackground = isBackground();
    let notices: DecisionNotice[];
    try {
      notices = JSON.parse(await native.pendingDecisionNotices(dataDir, ids)) as DecisionNotice[];
    } catch (error) {
      if (!needsResync) reportError(error);
      needsResync = true;
      return;
    }
    needsResync = false;
    const next = new Map<string, Set<string>>();
    const shouldNotify = wasBackground && isBackground();
    for (const {session, id, title, body} of notices) {
      let current = next.get(session);
      if (!current) next.set(session, current = new Set());
      if (shouldNotify && !current.has(id) && !waiting.get(session)?.has(id)) notify({title, body});
      current.add(id);
    }
    if (ids) {
      for (const session of ids) waiting.delete(session);
      for (const [session, current] of next) waiting.set(session, current);
    } else {
      waiting = next;
    }
  };
}
