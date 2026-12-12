import {
  ACCOUNTS_POLL_WAIT_MS, type AccountCredential, type AccountLoginState, type AccountProviderEntry, type AccountsApi,
  type AccountProviderKey,
} from '../shared/accounts';
import {errorMessage} from './sessionActivityModel';

export type AccountFlow =
  | {phase: 'opening'}
  | AccountLoginState
  | {phase: 'failed'; error: string}
  | {phase: 'reading'}
  | {phase: 'confirm'; credentials: AccountCredential[]}
  | {phase: 'removing'}
  | {phase: 'done'; message: string; tone: 'ok' | 'warn' | 'danger' | 'muted'};

interface AccountsState {
  providers: AccountProviderEntry[];
  flows: Record<string, AccountFlow | undefined>;
  loading: 'initial' | 'refresh' | null;
  error?: string;
}

export interface AccountProviderGroup {
  harnessName: string;
  entries: AccountProviderEntry[];
}

export function providerKeyId(key: AccountProviderKey): string {
  return `${key.harness}\0${key.provider}`;
}

export function removalActionLabel(entry: AccountProviderEntry): string | null {
  if (entry.auth.kind !== 'login' || !entry.auth.signedIn) return null;
  switch (entry.removal) {
    case 'listed': return 'Check for stored sign-ins';
    case 'command': return 'Review sign out';
    case 'unsupported': return null;
  }
}

export function reviewingSignOut(flow?: AccountFlow): boolean {
  return flow?.phase === 'reading' || flow?.phase === 'confirm' || flow?.phase === 'removing';
}

export function signInActionLabel(
  entry: AccountProviderEntry,
  flow?: AccountFlow,
): string | null {
  if (entry.auth.kind !== 'login') return null;
  switch (flow?.phase) {
    case 'opening':
    case 'starting':
    case 'browser': return null;
    case 'failed': return 'Retry';
    case 'succeeded': return 'Sign in again';
    default: return entry.auth.signedIn ? 'Sign in again' : 'Sign in';
  }
}

export function providerPresentation(entry: AccountProviderEntry): {
  active: boolean;
  statusLabel: string;
  detail: string | null;
} {
  const {auth} = entry;
  switch (auth.kind) {
    case 'login':
      return {
        active: auth.signedIn,
        statusLabel: auth.account
          ? `Signed in as ${auth.account}`
          : auth.signedIn ? 'Signed in' : 'Not signed in',
        detail: null,
      };
    case 'apiKey':
      return {
        active: auth.configuredVia !== null,
        statusLabel: auth.configuredVia ? `Configured via ${auth.configuredVia}` : 'Not configured',
        detail: auth.instructions,
      };
    case 'unavailable':
      return {
        active: false,
        statusLabel: 'Unavailable',
        detail: auth.reason,
      };
  }
}

export function groupProviders(entries: readonly AccountProviderEntry[]): AccountProviderGroup[] {
  const groups: AccountProviderGroup[] = [];
  const indexByHarness = new Map<string, number>();
  for (const entry of entries) {
    const existing = indexByHarness.get(entry.harnessName);
    if (existing !== undefined) {
      groups[existing].entries.push(entry);
    } else {
      indexByHarness.set(entry.harnessName, groups.length);
      groups.push({harnessName: entry.harnessName, entries: [entry]});
    }
  }
  return groups;
}

/** Settings and detached Models use the same native login and single-use tickets.
 * A reply belongs only to the exact flow that requested it, even after cancel and retry. */
export class AccountsStore {
  private state: AccountsState = {providers: [], flows: {}, loading: 'initial'};
  private listeners = new Set<() => void>();
  private polling = new Set<string>();
  private credentialReads = new Map<string, Promise<AccountCredential[]>>();
  private request = 0;

  constructor(readonly api: AccountsApi) {}

  getState = () => this.state;

  subscribe = (notify: () => void) => {
    this.listeners.add(notify);
    if (this.listeners.size === 1) {
      void this.refresh(true);
      for (const [id, flow] of Object.entries(this.state.flows)) {
        if (flow?.phase === 'starting' || flow?.phase === 'browser') void this.watch(id, flow);
      }
    } else if (!this.state.loading) {
      void this.refresh();
    }
    return () => {
      this.listeners.delete(notify);
      if (this.listeners.size) return;
      this.request++;
      // Pending native operations outlive their views. Unconfirmed tickets do not.
      const flows = Object.fromEntries(Object.entries(this.state.flows).filter(([, flow]) =>
        flow?.phase === 'opening' || flow?.phase === 'starting' || flow?.phase === 'browser' || flow?.phase === 'removing'));
      this.state = {providers: [], flows, loading: 'initial'};
    };
  };

  private publish(next: AccountsState) {
    this.state = next;
    for (const notify of this.listeners) notify();
  }

  private setFlow(id: string, flow?: AccountFlow) {
    const flows = {...this.state.flows};
    if (flow) flows[id] = flow;
    else delete flows[id];
    this.publish({...this.state, flows});
  }

  async refresh(initial = false) {
    const request = ++this.request;
    this.publish({...this.state, loading: initial ? 'initial' : 'refresh'});
    try {
      const providers = await this.api.accountsList();
      if (request !== this.request) return;
      const flows = {...this.state.flows};
      for (const [id, flow] of Object.entries(flows)) {
        if (flow?.phase === 'removing') continue;
        const next = providers.find(entry => providerKeyId(entry.key) === id);
        if (!next) delete flows[id];
        else if (flow?.phase === 'reading' || flow?.phase === 'confirm') {
          const old = this.state.providers.find(entry => providerKeyId(entry.key) === id);
          if (old?.auth.kind !== 'login' || next.auth.kind !== 'login' || !removalActionLabel(next) ||
              old.auth.account !== next.auth.account || old.removal !== next.removal) delete flows[id];
        }
      }
      this.publish({providers, flows, loading: null});
    } catch (error) {
      if (request === this.request) this.publish({...this.state, loading: null, error: errorMessage(error)});
    }
  }

  async start(entry: AccountProviderEntry, action: 'login' | 'signOut') {
    const id = providerKeyId(entry.key);
    const flow = this.state.flows[id];
    if (!this.state.providers.includes(entry) || !signInActionLabel(entry, flow) || reviewingSignOut(flow)) return;
    if (action === 'signOut' && !removalActionLabel(entry)) return;

    const pending = {phase: action === 'login' ? 'opening' : 'reading'} as const;
    this.setFlow(id, pending);
    try {
      if (action === 'login') {
        const login = await this.api.accountsLogin(entry.key);
        if (this.state.flows[id] !== pending) return;
        this.acceptLogin(id, login);
        if (login.phase === 'starting' || login.phase === 'browser') void this.watch(id, login);
      } else {
        // A native read revokes earlier tickets when it finishes. Don't let a
        // cancelled review finish after the replacement and revoke its choices.
        const previous = this.credentialReads.get(id);
        if (previous) {
          await previous.catch(() => {});
          if (this.state.flows[id] !== pending) return;
        }
        const read = this.api.accountsCredentials(entry.key);
        this.credentialReads.set(id, read);
        const credentials = await read.finally(() => this.credentialReads.delete(id));
        if (this.state.flows[id] !== pending) return;
        this.setFlow(id, credentials.length ? {phase: 'confirm', credentials}
          : {phase: 'done', message: 'No stored sign in to remove', tone: 'muted'});
      }
    } catch (error) {
      if (this.state.flows[id] !== pending) return;
      this.setFlow(id, action === 'login' ? {phase: 'failed', error: errorMessage(error)}
        : {phase: 'done', message: `Can't read the stored sign ins: ${errorMessage(error)}`, tone: 'danger'});
    }
  }

  private acceptLogin(id: string, login: AccountLoginState) {
    if (login.phase !== 'succeeded' || !this.listeners.size) {
      this.setFlow(id, login);
      return;
    }
    const providers = this.state.providers.map(entry =>
      providerKeyId(entry.key) === id && entry.auth.kind === 'login'
        ? {...entry, auth: {kind: 'login' as const, signedIn: true, account: login.account}}
        : entry);
    this.publish({...this.state, providers, flows: {...this.state.flows, [id]: login}});
    void this.refresh();
  }

  private async watch(id: string, login: AccountLoginState) {
    const {sessionId} = login;
    if (this.polling.has(sessionId)) return;
    this.polling.add(sessionId);
    try {
      while (this.listeners.size && this.state.flows[id] === login) {
        const next = await this.api.accountsLoginUpdates(sessionId, login.seq, ACCOUNTS_POLL_WAIT_MS);
        if (this.state.flows[id] !== login) return;
        if (!next || next.sessionId !== sessionId) throw new Error('This sign-in session is no longer available.');
        if (next.seq < login.seq) continue;
        if (next.seq === login.seq && (next.phase === 'starting' || next.phase === 'browser')) continue;
        this.acceptLogin(id, next);
        if (next.phase !== 'starting' && next.phase !== 'browser') return;
        login = next;
      }
    } catch (error) {
      if (this.state.flows[id] === login) this.setFlow(id, {phase: 'failed', error: errorMessage(error)});
    } finally {
      this.polling.delete(sessionId);
    }
  }

  close(id: string, flow: AccountFlow) {
    if (this.state.flows[id] !== flow || flow.phase === 'removing' || flow.phase === 'opening') return;
    if (flow.phase === 'starting' || flow.phase === 'browser') {
      this.setFlow(id, {...flow, phase: 'cancelled', prompt: null});
      void this.api.accountsLoginCancel(flow.sessionId).catch(() => {});
    } else {
      this.setFlow(id);
    }
  }

  async remove(key: AccountProviderKey, review: AccountFlow, ticket: string) {
    const id = providerKeyId(key);
    if (this.state.flows[id] !== review || review.phase !== 'confirm' ||
        !review.credentials.some(credential => credential.ticket === ticket)) return;
    const pending = {phase: 'removing'} as const;
    this.setFlow(id, pending);
    try {
      const {remainingSource} = await this.api.accountsSignOut(key, ticket);
      this.setFlow(id, remainingSource === null
        ? {phase: 'done', message: 'Sign in removed', tone: 'ok'}
        : {phase: 'done', message: `Sign in removed; still signed in through ${remainingSource}`, tone: 'warn'});
    } catch (error) {
      this.setFlow(id, {phase: 'done', message: `Sign out failed: ${errorMessage(error)}`, tone: 'danger'});
    }
    if (this.listeners.size) void this.refresh();
  }
}
