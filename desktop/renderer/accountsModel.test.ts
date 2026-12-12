import assert from 'node:assert/strict';
import {test} from 'node:test';
import {setImmediate as settle} from 'node:timers/promises';
import type {AccountCredential, AccountLoginState, AccountProviderEntry, AccountsApi} from '../shared/accounts';
import {
  AccountsStore, groupProviders, providerKeyId, providerPresentation, removalActionLabel, signInActionLabel,
} from './accountsModel';

const ompAnthropic: AccountProviderEntry = {
  key: {harness: 'omp', provider: 'anthropic'},
  name: 'Anthropic',
  harnessName: 'omp',
  removal: 'listed',
  auth: {kind: 'login', signedIn: true, account: null},
};

const claudeEntry: AccountProviderEntry = {
  key: {harness: 'claude-code', provider: 'claude-code'},
  name: 'Claude Code',
  harnessName: 'Claude Code',
  removal: 'command',
  auth: {kind: 'login', signedIn: true, account: 'Alice'},
};

const apiKeyEntry: AccountProviderEntry = {
  key: {harness: 'omp', provider: 'openai'},
  name: 'openai',
  harnessName: 'omp API keys',
  removal: 'unsupported',
  auth: {kind: 'apiKey', configuredVia: null, instructions: 'Set OPENAI_API_KEY'},
};

const loginBase: AccountLoginState = {
  sessionId: '0123456789abcdef0123456789abcdef',
  seq: 1,
  phase: 'starting',
  displayUrl: null,
  hasCopyUrl: false,
  instructions: null,
  progress: null,
  prompt: null,
  account: null,
  error: null,
};

test('groups providers in harness order and computes status and action labels', () => {
  const groups = groupProviders([ompAnthropic, apiKeyEntry, claudeEntry]);
  assert.deepEqual(groups.map(g => g.harnessName), ['omp', 'omp API keys', 'Claude Code']);
  assert.deepEqual(providerPresentation(ompAnthropic), {
    active: true, statusLabel: 'Signed in', detail: null,
  });
  assert.deepEqual(providerPresentation(claudeEntry), {
    active: true, statusLabel: 'Signed in as Alice', detail: null,
  });
  assert.deepEqual(providerPresentation(apiKeyEntry), {
    active: false, statusLabel: 'Not configured', detail: 'Set OPENAI_API_KEY',
  });
  assert.equal(removalActionLabel(ompAnthropic), 'Check for stored sign-ins');
  assert.equal(removalActionLabel(claudeEntry), 'Review sign out');
  assert.equal(removalActionLabel(apiKeyEntry), null);
});

function deferred<T>() {
  let resolve!: (value: T) => void;
  const promise = new Promise<T>(done => { resolve = done; });
  return {promise, resolve};
}

function accounts(overrides: Partial<AccountsApi>) {
  const unexpected = async (): Promise<never> => assert.fail('Unexpected account operation');
  return new AccountsStore({
    accountsList: async () => [claudeEntry],
    accountsLogin: unexpected,
    accountsLoginUpdates: unexpected,
    accountsLoginCancel: unexpected,
    accountsLoginInput: unexpected,
    accountsLoginCopyUrl: unexpected,
    accountsLoginOpenUrl: unexpected,
    accountsCredentials: unexpected,
    accountsSignOut: unexpected,
    ...overrides,
  });
}

test('login updates track phase, cancellation, and optimistic signed-in status', async () => {
  const key = ompAnthropic.key;
  const id = providerKeyId(key);
  const signedOut: AccountProviderEntry = {...ompAnthropic, auth: {kind: 'login', signedIn: false, account: null}};
  const nextLogin = {...loginBase, sessionId: 'fedcba9876543210fedcba9876543210'};
  const browser = deferred<AccountLoginState>();
  const late = deferred<AccountLoginState>();
  const success = deferred<AccountLoginState>();
  const reload = deferred<AccountProviderEntry[]>();
  const cancelled: string[] = [];
  const sessions = [loginBase, nextLogin];
  let reads = 0;
  const store = accounts({
    accountsList: async () => reads++ === 0 ? [signedOut] : reload.promise,
    accountsLogin: async () => sessions.shift()!,
    accountsLoginUpdates: (session, seq) => session === nextLogin.sessionId
      ? success.promise : seq === 1 ? browser.promise : late.promise,
    accountsLoginCancel: async session => { cancelled.push(session); },
  });
  const flow = () => store.getState().flows[id];
  const leave = store.subscribe(() => {});
  await settle();
  assert.equal(signInActionLabel(signedOut, flow()), 'Sign in');
  await store.start(signedOut, 'login');
  assert.equal(signInActionLabel(signedOut, flow()), null);
  browser.resolve({...loginBase, seq: 2, phase: 'browser', displayUrl: 'https://auth.example'});
  await settle();
  assert.equal(flow()?.phase, 'browser');

  // Local cancellation ignores late non-cancelled updates for the same session.
  store.close(id, flow()!);
  assert.deepEqual(cancelled, [loginBase.sessionId]);
  assert.equal(signInActionLabel(signedOut, flow()), 'Sign in');
  late.resolve({...loginBase, seq: 3, phase: 'succeeded', account: 'Alice'});
  await settle();
  assert.equal(flow()?.phase, 'cancelled');
  assert.deepEqual(store.getState().providers, [signedOut]);

  // A new login session succeeding updates the provider row optimistically.
  await store.start(signedOut, 'login');
  success.resolve({...nextLogin, seq: 2, phase: 'succeeded', account: 'Alice'});
  await settle();
  const {providers} = store.getState();
  assert.equal(signInActionLabel(providers[0], flow()), 'Sign in again');
  assert.deepEqual(providers[0].auth, {kind: 'login', signedIn: true, account: 'Alice'});
  assert.equal(reads, 2);
  reload.resolve(providers);
  leave();
});

test('replacing provider identity invalidates pending sign-out confirmation and ignores stale replies', async () => {
  const key = claudeEntry.key;
  const id = providerKeyId(key);
  let entry = claudeEntry;
  const removal = deferred<{remainingSource: string | null}>();
  const removed: string[] = [];
  const tickets = ['a'.repeat(32), 'b'.repeat(32)];
  let index = 0;
  const store = accounts({
    accountsList: async () => [entry],
    accountsCredentials: async () => [{ticket: tickets[index++], label: entry.name, detail: 'CLI', active: true}],
    accountsSignOut: (_, ticket) => {
      removed.push(ticket);
      return removal.promise;
    },
  });
  const leave = store.subscribe(() => {});
  const flow = () => store.getState().flows[id];
  await settle();
  await store.start(entry, 'signOut');
  const first = flow()!;
  assert.equal(first.phase, 'confirm');

  // Identity unchanged -> confirmation stays open.
  await store.refresh();
  assert.equal(flow()?.phase, 'confirm');

  // Identity changed -> confirmation is invalidated.
  entry = {...claudeEntry, auth: {kind: 'login', signedIn: true, account: 'Bob'}};
  await store.refresh();
  assert.equal(flow(), undefined);
  await store.remove(key, first, tickets[0]);
  assert.deepEqual(removed, []);

  // Residual auth warning survives provider reload while removing.
  await store.start(entry, 'signOut');
  const second = flow()!;
  await store.remove(key, second, tickets[0]);
  assert.deepEqual(removed, []);
  const done = store.remove(key, second, tickets[1]);
  entry = {...claudeEntry, auth: {kind: 'login', signedIn: false, account: null}};
  await store.refresh();
  assert.equal(flow()?.phase, 'removing');

  // Stale request result is ignored; matching request completes with warning.
  await store.remove(key, first, tickets[0]);
  await store.remove(key, second, tickets[1]);
  assert.deepEqual(removed, [tickets[1]]);
  assert.equal(flow()?.phase, 'removing');
  removal.resolve({remainingSource: 'ANTHROPIC_API_KEY'});
  await done;
  assert.deepEqual(flow(), {
    phase: 'done',
    message: 'Sign in removed; still signed in through ANTHROPIC_API_KEY',
    tone: 'warn',
  });
  leave();
});

test('two views share a login, pause on last close and resume from the latest sequence', async () => {
  const replies = [deferred<AccountLoginState>(), deferred<AccountLoginState>(), deferred<AccountLoginState>()];
  const sequences: (number | null)[] = [];
  let logins = 0;
  const store = accounts({
    accountsLogin: async () => { logins++; return loginBase; },
    accountsLoginUpdates: (_, seq) => {
      const reply = replies[sequences.length];
      sequences.push(seq);
      return reply.promise;
    },
  });
  const settings = store.subscribe(() => {});
  const models = store.subscribe(() => {});
  await settle();
  await Promise.all([store.start(claudeEntry, 'login'), store.start(claudeEntry, 'login'), store.start(claudeEntry, 'signOut')]);
  assert.equal(logins, 1);
  assert.deepEqual(sequences, [1]);
  settings();
  replies[0].resolve({...loginBase, phase: 'browser', seq: 3});
  await settle();
  assert.deepEqual(sequences, [1, 3]);
  models();
  replies[1].resolve({...loginBase, seq: 2});
  await settle();
  assert.deepEqual(sequences, [1, 3]);
  const close = store.subscribe(() => {});
  await settle();
  assert.deepEqual(sequences, [1, 3, 3]);
  const id = providerKeyId(claudeEntry.key);
  assert.equal(store.getState().flows[id]?.phase, 'browser');
  replies[2].resolve({...loginBase, seq: 4, phase: 'failed', error: 'Offline'});
  await settle();
  assert.equal(signInActionLabel(claudeEntry, store.getState().flows[id]), 'Retry');
  close();
});

test('discarding a credential review ignores late reads and invalidates remaining tickets on last close', async () => {
  const first = deferred<AccountCredential[]>();
  const credential = {ticket: 'a'.repeat(32), label: 'Alice', detail: 'CLI', active: true};
  let reads = 0;
  const store = accounts({accountsCredentials: async () => reads++ === 0 ? first.promise : [credential]});
  const id = providerKeyId(claudeEntry.key);
  const leave = store.subscribe(() => {});
  await settle();
  const reading = store.start(claudeEntry, 'signOut');
  store.close(id, store.getState().flows[id]!);
  const retry = store.start(claudeEntry, 'signOut');
  assert.equal(reads, 1);
  first.resolve([]);
  await reading;
  await retry;
  assert.equal(reads, 2);
  assert.deepEqual(store.getState().flows[id], {phase: 'confirm', credentials: [credential]});
  leave();
  assert.equal(store.getState().flows[id], undefined);
});
