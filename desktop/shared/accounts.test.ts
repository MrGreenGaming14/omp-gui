import assert from 'node:assert/strict';
import {test} from 'node:test';
import {
  ACCOUNTS_MAX_WAIT_MS, accountsRequests, isSafeHttpUrl, parseAccountCredentials,
  parseAccountProviders, parseAccountSignOutResult, parseNativeLoginState,
} from './accounts';

const sessionId = '0123456789abcdef0123456789abcdef';
const ticket = 'fedcba9876543210fedcba9876543210';

test('rejects invalid provider keys, session IDs, inputs, and extra IPC arguments', () => {
  assert.deepEqual(
    accountsRequests.accountsLogin.parse([{harness: 'omp', provider: 'llama.cpp'}]),
    [{harness: 'omp', provider: 'llama.cpp'}],
  );
  for (const key of [
    null,
    {harness: '../omp', provider: 'anthropic'},
    {harness: 'omp', provider: '.hidden'},
    {harness: 'omp', provider: 'anthropic', dataDir: '/tmp/other'},
    {harness: 'omp', provider: 'a/b'},
  ]) {
    assert.throws(() => accountsRequests.accountsLogin.parse([key]), /provider key/);
    assert.throws(() => accountsRequests.accountsCredentials.parse([key]), /provider key/);
  }

  assert.deepEqual(accountsRequests.accountsList.parse([]), []);
  assert.throws(() => accountsRequests.accountsList.parse(['/tmp/other']), /expects 0 arguments/);

  for (const id of ['', 'short', 'g'.repeat(32), '../session', 'https://auth.example']) {
    assert.throws(() => accountsRequests.accountsLoginOpenUrl.parse([id]), /login session ID/);
    assert.throws(() => accountsRequests.accountsLoginCopyUrl.parse([id]), /login session ID/);
    assert.throws(() => accountsRequests.accountsLoginCancel.parse([id]), /login session ID/);
  }
  assert.throws(() => accountsRequests.accountsLoginOpenUrl.parse([sessionId, 'https://evil.example']), /expects 1 arguments/);

  assert.throws(() => accountsRequests.accountsLoginUpdates.parse([sessionId, -1, 0]), /sequence/);
  assert.throws(() => accountsRequests.accountsLoginUpdates.parse([sessionId, null, ACCOUNTS_MAX_WAIT_MS + 1]), /wait timeout/);
  assert.throws(() => accountsRequests.accountsLoginInput.parse([sessionId, '   ']), /login input/);
  assert.throws(() => accountsRequests.accountsLoginInput.parse([sessionId, 'a\0b']), /login input/);
  assert.throws(() => accountsRequests.accountsSignOut.parse([{harness: 'omp', provider: 'anthropic'}, '42']), /sign-out ticket/);
  assert.deepEqual(
    accountsRequests.accountsSignOut.parse([{harness: 'omp', provider: 'anthropic'}, ticket]),
    [{harness: 'omp', provider: 'anthropic'}, ticket],
  );
});

test('validates safe http/https URLs and strips unsafe URLs from native login state', () => {
  assert.equal(isSafeHttpUrl('https://auth.example/login?x=1'), true);
  assert.equal(isSafeHttpUrl('http://localhost:8080/cb'), true);
  for (const url of ['javascript:alert(1)', 'file:///etc/passwd', 'data:text/html,hi', 'https://bad url', '']) {
    assert.equal(isSafeHttpUrl(url), false);
  }

  const parsed = parseNativeLoginState(JSON.stringify({
    sessionId,
    seq: 2,
    phase: 'browser',
    url: 'javascript:alert(1)',
    copyUrl: 'http://localhost:9000/launch',
    urlSeq: 2,
    autoOpen: true,
    instructions: 'Open browser',
    progress: null,
    prompt: null,
    account: null,
    error: null,
  }));
  assert.equal(parsed.url, null);
  assert.equal(parsed.copyUrl, 'http://localhost:9000/launch');
});

test('parses provider entries, credentials, and sign-out results', () => {
  const providers = parseAccountProviders(JSON.stringify([
    {
      key: {harness: 'omp', provider: 'anthropic'},
      name: 'Anthropic',
      harnessName: 'omp',
      removal: 'listed',
      auth: {kind: 'login', signedIn: true, account: null},
    },
    {
      key: {harness: 'omp', provider: 'openai'},
      name: 'openai',
      harnessName: 'omp API keys',
      removal: 'unsupported',
      auth: {kind: 'apiKey', configuredVia: 'OPENAI_API_KEY', instructions: 'Configured via env'},
    },
  ]));
  assert.equal(providers.length, 2);
  assert.equal(providers[0].auth.kind, 'login');
  assert.equal(providers[1].auth.kind, 'apiKey');

  const creds = parseAccountCredentials(JSON.stringify([
    {ticket, label: 'Personal', detail: 'OAuth', active: true},
  ]));
  assert.equal(creds[0].ticket, ticket);
  assert.deepEqual(parseAccountSignOutResult(JSON.stringify({remainingSource: null})), {remainingSource: null});
});

test('native sign-in projection keeps secrets out of prompts and rejects malformed capabilities', () => {
  const state = {
    sessionId, seq: 0, phase: 'starting', url: null, copyUrl: null, urlSeq: null, autoOpen: false,
    instructions: null, progress: null, prompt: {message: 'Code', placeholder: null}, account: null, error: null,
  };
  assert.deepEqual(parseNativeLoginState(JSON.stringify({
    ...state, secret: 'private', prompt: {...state.prompt, token: 'private'},
  })), state);
  for (const change of [
    {url: 42}, {copyUrl: {}}, {urlSeq: -1}, {phase: 'other'}, {autoOpen: 'yes'}, {prompt: {message: 'Code'}},
  ]) {
    assert.throws(() => parseNativeLoginState(JSON.stringify({...state, ...change})), TypeError);
  }
});
