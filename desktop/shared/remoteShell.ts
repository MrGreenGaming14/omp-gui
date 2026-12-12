import {requestsFor} from './request';
import {assertTerminalCommand} from './projectTerminal';
import {isInt, type Json, record, text} from './validation';

export const REMOTE_SHELL_POLL_MS = 200;
export const REMOTE_SHELL_STATE_MS = 2_000;
const MAX_OUTPUT = 256 * 1024;
const MAX_ROWS = 256;

export type RemoteShellState = 'connecting' | 'running' | 'exited' | 'failed';

export interface RemoteShellRow { id: string; host: string; state: RemoteShellState; message: string | null }

export interface RemoteHostKey {
  id: string; host: string; hostname: string; port: number; keyType: string; fingerprint: string; changed: boolean;
}

export interface RemoteShellOverview {
  hosts: string[];
  problems: string[];
  shells: RemoteShellRow[];
  hostKeys: RemoteHostKey[];
}

export interface RemoteShellRead {
  state: RemoteShellState;
  message: string | null;
  output: string;
  cursor: number;
  truncated: boolean;
}

/** Keys the line-based terminal sends outside a command line. */
export type RemoteShellKey = 'interrupt' | 'eof';
export const REMOTE_SHELL_KEYS: Record<RemoteShellKey, string> = {interrupt: '\x03', eof: '\x04'};

export interface RemoteShellApi {
  remoteShellState(): Promise<RemoteShellOverview>;
  remoteShellOpen(host: string): Promise<string>;
  remoteShellRead(id: string, cursor: number): Promise<RemoteShellRead>;
  remoteShellSubmit(id: string, command: string): Promise<void>;
  remoteShellKey(id: string, key: RemoteShellKey): Promise<void>;
  remoteShellClose(id: string): Promise<void>;
  remoteShellAnswerHostKey(prompt: string, trust: boolean): Promise<void>;
}

function list(value: unknown, label: string): unknown[] {
  if (!Array.isArray(value) || value.length > MAX_ROWS) throw new TypeError(`Invalid ${label}`);
  return value;
}

const states: readonly RemoteShellState[] = ['connecting', 'running', 'exited', 'failed'];

function shellStatus(row: Json): {state: RemoteShellState; message: string | null} {
  if (!states.includes(row.state as RemoteShellState)) throw new TypeError('Invalid remote shell state');
  return {state: row.state as RemoteShellState, message: row.message == null ? null : text(row.message, 'remote shell message')};
}

/** Native shell and prompt ids are positive decimal integers. */
export function parseNativeId(value: unknown, label = 'remote shell id'): string {
  if (typeof value !== 'string' || !/^[1-9][0-9]{0,19}$/.test(value)) throw new TypeError(`Invalid ${label}`);
  return value;
}

/** A configured host name, as listed by the host; never a path or a command. */
export function parseHostName(value: unknown): string {
  if (typeof value !== 'string' || !value || value.length > 255 || /[\s\u0000-\u001f\u007f/\\]/.test(value)) {
    throw new TypeError('Invalid remote host');
  }
  return value;
}

export function parseRemoteShellOverview(json: string): RemoteShellOverview {
  const value = record(JSON.parse(json), 'remote shells');
  return {
    hosts: list(value.hosts, 'remote hosts').map(parseHostName),
    problems: list(value.problems, 'remote host problems').map(problem => text(problem, 'remote host problem')),
    shells: list(value.shells, 'remote shells').map(row => {
      const shell = record(row, 'remote shell');
      return {id: parseNativeId(shell.id), host: parseHostName(shell.host), ...shellStatus(shell)};
    }),
    hostKeys: list(value.hostKeys, 'host keys').map(row => {
      const key = record(row, 'host key');
      if (!isInt(key.port, 0, 65_535) || typeof key.changed !== 'boolean') {
        throw new TypeError('Invalid host key');
      }
      return {
        id: parseNativeId(key.id, 'host key prompt'), host: text(key.host, 'host key'), hostname: text(key.hostname, 'host key'),
        port: key.port, keyType: text(key.keyType, 'host key'), fingerprint: text(key.fingerprint, 'host key'), changed: key.changed,
      };
    }),
  };
}

export function parseRemoteShellRead(json: string): RemoteShellRead {
  const value = record(JSON.parse(json), 'remote shell output');
  if (!isInt(value.cursor, 0, Number.MAX_SAFE_INTEGER) || typeof value.truncated !== 'boolean') {
    throw new TypeError('Invalid remote shell output');
  }
  return {...shellStatus(value), output: text(value.output, 'remote shell output', MAX_OUTPUT), cursor: value.cursor, truncated: value.truncated};
}

const request = requestsFor<RemoteShellApi>();

export const remoteShellRequests = {
  remoteShellState: request('remoteShellState', 0, (): [] => []),
  remoteShellOpen: request('remoteShellOpen', 1, ([host]): [string] => [parseHostName(host)]),
  remoteShellRead: request('remoteShellRead', 2, ([id, cursor]): [string, number] => {
    if (!isInt(cursor, 0, Number.MAX_SAFE_INTEGER)) throw new TypeError('Invalid remote shell cursor');
    return [parseNativeId(id), cursor];
  }),
  remoteShellSubmit: request('remoteShellSubmit', 2, ([id, command]): [string, string] => {
    assertTerminalCommand(command);
    return [parseNativeId(id), command];
  }),
  remoteShellKey: request('remoteShellKey', 2, ([id, key]): [string, RemoteShellKey] => {
    if (key !== 'interrupt' && key !== 'eof') throw new TypeError('Invalid remote shell key');
    return [parseNativeId(id), key];
  }),
  remoteShellClose: request('remoteShellClose', 1, ([id]): [string] => [parseNativeId(id)]),
  remoteShellAnswerHostKey: request('remoteShellAnswerHostKey', 2, ([prompt, trust]): [string, boolean] => {
    if (typeof trust !== 'boolean') throw new TypeError('Invalid host key answer');
    return [parseNativeId(prompt, 'host key prompt'), trust];
  }),
};
