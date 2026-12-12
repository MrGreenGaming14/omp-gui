import {requestsFor} from './request';
import {
  type Decoded, exactRecord, flag, hexToken, int, nonBlankInput, oneOf, plainRecord, project, stringOrNull, text,
} from './validation';

export const ACCOUNTS_MAX_WAIT_MS = 30_000;
export const ACCOUNTS_POLL_WAIT_MS = 15_000;
export const ACCOUNTS_MAX_INPUT_LENGTH = 16_384;
export const ACCOUNTS_MAX_URL_LENGTH = 8_192;

export interface AccountProviderKey {
  harness: string;
  provider: string;
}

export type AccountProviderEntry = Decoded<typeof providerFields>;
export type AccountRemovalKind = AccountProviderEntry['removal'];
export type AccountAuth =
  | {kind: 'login'; signedIn: boolean; account: string | null}
  | {kind: 'apiKey'; configuredVia: string | null; instructions: string}
  | {kind: 'unavailable'; reason: string};

export type NativeAccountLoginState = Decoded<typeof loginFields>;
export type AccountLoginPhase = NativeAccountLoginState['phase'];
export type AccountLoginPrompt = Decoded<typeof promptFields>;
export type AccountCredential = Decoded<typeof credentialFields>;

export interface AccountSignOutResult {
  remainingSource: string | null;
}

export interface AccountLoginState {
  sessionId: string;
  seq: number;
  phase: AccountLoginPhase;
  displayUrl: string | null;
  hasCopyUrl: boolean;
  instructions: string | null;
  progress: string | null;
  prompt: AccountLoginPrompt | null;
  account: string | null;
  error: string | null;
}

export interface AccountsApi {
  accountsList(): Promise<AccountProviderEntry[]>;
  accountsLogin(key: AccountProviderKey): Promise<AccountLoginState>;
  accountsLoginUpdates(sessionId: string, knownSeq: number | null, waitMs: number): Promise<AccountLoginState | null>;
  accountsLoginInput(sessionId: string, text: string): Promise<void>;
  accountsLoginCancel(sessionId: string): Promise<void>;
  accountsLoginOpenUrl(sessionId: string): Promise<void>;
  accountsLoginCopyUrl(sessionId: string): Promise<void>;
  accountsCredentials(key: AccountProviderKey): Promise<AccountCredential[]>;
  accountsSignOut(key: AccountProviderKey, ticket: string): Promise<AccountSignOutResult>;
}

const request = requestsFor<AccountsApi>();

function isAccountKeyPart(value: unknown): value is string {
  return typeof value === 'string' && value.length > 0 && value.length <= 128 &&
    !value.startsWith('.') && !/[^A-Za-z0-9._-]/.test(value);
}

export function parseAccountProviderKey(value: unknown): AccountProviderKey {
  const key = exactRecord(value, ['harness', 'provider'], 'Invalid account provider key');
  if (!isAccountKeyPart(key.harness) || !isAccountKeyPart(key.provider)) {
    throw new TypeError('Invalid account provider key');
  }
  return {harness: key.harness, provider: key.provider};
}

export function parseAccountToken(value: unknown, label = 'account session ID'): string {
  return hexToken(value, label);
}

function loginSession([id]: readonly unknown[]): [string] {
  return [parseAccountToken(id, 'login session ID')];
}

export const accountsRequests = {
  accountsList: request('accountsList', 0, (): [] => []),
  accountsLogin: request('accountsLogin', 1, ([key]): [AccountProviderKey] => [parseAccountProviderKey(key)]),
  accountsLoginUpdates: request('accountsLoginUpdates', 3, ([sessionId, knownSeq, waitMs]): [string, number | null, number] => [
    parseAccountToken(sessionId, 'login session ID'),
    knownSeq === null ? null : int(knownSeq, 0, 0xffff_ffff, 'account login sequence'),
    int(waitMs, 0, ACCOUNTS_MAX_WAIT_MS, 'account login wait timeout'),
  ]),
  accountsLoginInput: request('accountsLoginInput', 2, ([sessionId, text]): [string, string] => [
    parseAccountToken(sessionId, 'login session ID'),
    nonBlankInput(text, ACCOUNTS_MAX_INPUT_LENGTH, 'account login input'),
  ]),
  accountsLoginCancel: request('accountsLoginCancel', 1, loginSession),
  accountsLoginOpenUrl: request('accountsLoginOpenUrl', 1, loginSession),
  accountsLoginCopyUrl: request('accountsLoginCopyUrl', 1, loginSession),
  accountsCredentials: request('accountsCredentials', 1, ([key]): [AccountProviderKey] => [parseAccountProviderKey(key)]),
  accountsSignOut: request('accountsSignOut', 2, ([key, ticket]): [AccountProviderKey, string] => [
    parseAccountProviderKey(key),
    parseAccountToken(ticket, 'sign-out ticket'),
  ]),
};

export function isSafeHttpUrl(value: unknown): value is string {
  if (typeof value !== 'string' || value.length === 0 || value.length > ACCOUNTS_MAX_URL_LENGTH ||
      /[\s\p{Cc}\uD800-\uDFFF]/u.test(value)) {
    return false;
  }
  try {
    const parsed = new URL(value);
    return parsed.protocol === 'https:' || parsed.protocol === 'http:';
  } catch {
    return false;
  }
}

function parseAuth(value: unknown): AccountAuth {
  const auth = plainRecord(value, 'account auth payload');
  switch (auth.kind) {
    case 'login':
      return {
        kind: 'login',
        signedIn: flag(auth.signedIn, 'login auth payload'),
        account: stringOrNull(auth.account, 'login auth payload'),
      };
    case 'apiKey':
      return {
        kind: 'apiKey',
        configuredVia: stringOrNull(auth.configuredVia, 'API key auth payload'),
        instructions: text(auth.instructions, 'API key auth payload', Infinity),
      };
    case 'unavailable':
      return {kind: 'unavailable', reason: text(auth.reason, 'unavailable auth payload', Infinity)};
    default:
      throw new TypeError('Invalid account auth kind');
  }
}

const providerFields = {
  key: parseAccountProviderKey,
  name: textField,
  harnessName: textField,
  removal: oneOf('listed', 'command', 'unsupported'),
  auth: parseAuth,
};

function textField(value: unknown, label: string) {
  return text(value, label, Infinity);
}

export function parseAccountProviders(json: string): AccountProviderEntry[] {
  const parsed: unknown = JSON.parse(json);
  if (!Array.isArray(parsed)) throw new TypeError('Invalid account providers payload');
  return parsed.map((entry, index) => project(providerFields, entry, `account provider at index ${index}`));
}

const promptFields = {
  message: textField,
  placeholder: stringOrNull,
};

function loginUrl(value: unknown) {
  const url = stringOrNull(value, 'native account login state');
  return isSafeHttpUrl(url) ? url : null;
}

const loginFields = {
  sessionId: (value: unknown) => parseAccountToken(value, 'login session ID'),
  seq: (value: unknown, label: string) => int(value, 0, Infinity, label),
  phase: oneOf('starting', 'browser', 'succeeded', 'failed', 'cancelled'),
  url: loginUrl,
  copyUrl: loginUrl,
  urlSeq: (value: unknown, label: string) => value === null ? null : int(value, 0, Infinity, label),
  autoOpen: flag,
  instructions: stringOrNull,
  progress: stringOrNull,
  prompt: (value: unknown) => value === null ? null : project(promptFields, value, 'login prompt payload'),
  account: stringOrNull,
  error: stringOrNull,
};

export function parseNativeLoginState(json: string): NativeAccountLoginState {
  return project(loginFields, JSON.parse(json), 'native account login state');
}

const credentialFields = {
  ticket: (value: unknown) => parseAccountToken(value, 'sign-out ticket'),
  label: textField,
  detail: textField,
  active: flag,
};

export function parseAccountCredentials(json: string): AccountCredential[] {
  const parsed: unknown = JSON.parse(json);
  if (!Array.isArray(parsed)) throw new TypeError('Invalid account credentials payload');
  return parsed.map((item, index) => project(credentialFields, item, `account credential at index ${index}`));
}

export function parseAccountSignOutResult(json: string): AccountSignOutResult {
  const label = 'account sign-out result';
  const result = plainRecord(JSON.parse(json), label);
  return {remainingSource: stringOrNull(result.remainingSource, label)};
}
