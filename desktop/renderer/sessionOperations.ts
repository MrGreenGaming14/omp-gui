import type {DeliveryOutcome, OmguiApi} from '../shared/api';
import type {BusySendMode} from '../shared/preferences';
import type {DraftStore} from './draftStore';
import {outgoingMessage, type Outgoing} from './outgoing';
import {hasDraftContent, sendDraft, type Draft} from './promptDraft';
import type {TranscriptStore} from './transcriptModel';

type SessionKey = string | null;
export type QueuedAction = 'edit' | 'cancel';
// An observer can ignore the result. A dependent action needs affirmative success.
export type SessionActionResult = true | string;
type Feedback = {message: string; failed?: boolean};
type Submission = {receipt: string; draft: Draft; withdrawal?: {action: QueuedAction; navigation: number}};
interface Operation {
  send?: boolean;
  outgoing?: Outgoing[];
  queued?: ReadonlyMap<string, Submission>;
  interrupt?: boolean;
  reconnect?: boolean;
  sendFeedback?: Feedback;
  deliveryFailure?: Feedback;
  revision?: number;
}

export function explain(message: string, error: unknown) {
  return error instanceof Error && error.message ? `${message} ${error.message}` : message;
}

// Async receipts and React read the same session state, including between renders.
export function createSessionOperations({api, drafts, transcripts, navigation, focusEditor, invalidateHistory}: {
  api: Pick<OmguiApi, 'send' | 'awaitDelivery' | 'withdrawQueuedMessage' | 'interrupt' | 'reconnectSession'>;
  drafts: DraftStore;
  transcripts: Pick<TranscriptStore, 'getSnapshot'>;
  navigation: {current: number};
  focusEditor(): void;
  invalidateHistory(): void;
}) {
  const operations = new Map<SessionKey, Operation>();
  const listeners = new Set<() => void>();
  const get = (id: SessionKey) => operations.get(id);
  function update(id: SessionKey, patch: Operation, revise = false) {
    const next = {...get(id), ...patch};
    if (revise) next.revision = (next.revision ?? 0) + 1;
    operations.set(id, next);
    for (const listener of listeners) listener();
  }

  async function withdrawQueued(id: string, row: string, action: QueuedAction) {
    const item = get(id)?.queued?.get(row);
    if (!item || item.withdrawal) return;
    const withdrawing = {...item, withdrawal: {action, navigation: navigation.current}};
    update(id, {queued: new Map(get(id)?.queued).set(row, withdrawing)});
    drafts.setError(id, undefined);
    try {
      await api.withdrawQueuedMessage(id, item.receipt);
    } catch (error) {
      const queue = get(id)?.queued;
      if (queue?.get(row) !== withdrawing) return;
      update(id, {queued: new Map(queue).set(row, item)}, true);
      drafts.setError(id, explain(`Could not ${action} the queued message.`, error));
    }
  }

  async function control(id: string, action: 'interrupt' | 'reconnect'): Promise<SessionActionResult> {
    if (get(id)?.[action]) return `Another ${action} is already in progress.`;
    drafts.setError(id, undefined);
    update(id, action === 'interrupt' ? {interrupt: true} : {reconnect: true, sendFeedback: undefined});
    try {
      if (action === 'interrupt') await api.interrupt(id);
      else await api.reconnectSession(id);
      return get(id)?.[action] ? true : 'The session was removed.';
    } catch (error) {
      const message = explain(`Could not ${action} the session.`, error);
      if (get(id)?.[action]) drafts.setError(id, message);
      return message;
    } finally {
      if (get(id)?.[action]) update(id, {[action]: false}, true);
      invalidateHistory();
    }
  }

  async function send(id: string, draft: Draft, mode?: BusySendMode, turn?: string): Promise<SessionActionResult> {
    if (get(id)?.send) return 'Another send is in progress.';
    if (!hasDraftContent(draft)) return 'The message is empty.';
    const snapshot = transcripts.getSnapshot();
    const outgoing = outgoingMessage(draft, snapshot.id === id ? snapshot.data?.messages : undefined);
    update(id, {send: true, sendFeedback: undefined, deliveryFailure: undefined,
      outgoing: [...get(id)?.outgoing ?? [], outgoing]});
    drafts.take(id, draft);
    const result = await sendDraft(id, draft, mode, turn, api.send);
    let outcome: DeliveryOutcome;
    let pending = outgoing;
    let queue: Map<string, Submission> | undefined;
    if (result.state === 'queued') {
      const {rowId, receipt} = result;
      // Drain the host receipt even when deletion raced the initial send.
      const delivery = api.awaitDelivery(id, receipt).catch((error): DeliveryOutcome => ({
        state: 'unconfirmed', message: explain('The delivery receipt was lost.', error),
      }));
      const state = get(id);
      if (!state?.outgoing?.includes(outgoing)) return 'The session was removed.';
      pending = {...outgoing, queueId: rowId};
      update(id, {send: false, queued: new Map(state.queued).set(rowId, {draft, receipt}),
        outgoing: state.outgoing.map(item => item === outgoing ? pending : item)}, true);
      invalidateHistory();
      outcome = await delivery;
      const current = get(id)?.queued;
      const item = current?.get(rowId);
      if (!item || item.receipt !== receipt) return 'The queued message is no longer available.';
      queue = new Map(current);
      queue.delete(rowId);
      if (outcome.state === 'withdrawn' && item.withdrawal?.action === 'edit') {
        drafts.restore(id, draft);
        if (navigation.current === item.withdrawal.navigation) focusEditor();
      }
    } else {
      outcome = result;
    }
    const state = get(id);
    if (!state?.outgoing?.includes(pending)) return 'The session was removed.';
    let feedback: Feedback | undefined;
    if (outcome.state === 'rejected') {
      drafts.restore(id, draft);
      feedback = {failed: true, message: `Message not sent. ${outcome.message} Your draft was restored.`};
    } else if (outcome.state === 'unconfirmed') {
      feedback = {failed: true, message: `Could not confirm delivery. ${outcome.message} Check the conversation before sending again.`};
    }
    update(id, {
      outgoing: outcome.state === 'accepted'
        ? state.outgoing.map(item => item === pending ? {...item, accepted: true} : item)
        : state.outgoing.filter(item => item !== pending),
      ...queue ? {queued: queue.size ? queue : undefined, deliveryFailure: feedback ?? state.deliveryFailure}
        : {send: false, sendFeedback: feedback},
    }, true);
    invalidateHistory();
    return outcome.state === 'accepted' ? true : feedback?.message ?? 'The queued message was withdrawn.';
  }

  return {
    get, send, withdrawQueued, control,
    subscribe(listener: () => void) {
      listeners.add(listener);
      return () => { listeners.delete(listener); };
    },
    clear(id: string) {
      if (operations.delete(id)) for (const listener of listeners) listener();
    },
    invalidate: (id: string) => update(id, {}, true),
    launch: (patch: Pick<Operation, 'outgoing' | 'sendFeedback'>) => update(null, patch),
    blocked(id: SessionKey, reason?: string) {
      update(id, {deliveryFailure: undefined, sendFeedback: reason
        ? {failed: true, message: `Message not sent. ${reason} Your draft is unchanged.`} : undefined});
    },
    clearOutgoing(id: string, delivered: Outgoing[]) {
      if (get(id)?.outgoing === delivered) update(id, {outgoing: undefined});
    },
  };
}
