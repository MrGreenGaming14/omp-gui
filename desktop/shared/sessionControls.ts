import {parseSessionId} from './sessionId';
import {parseNoteProject} from './notes';
import {requestsFor} from './request';

export type SessionChatMode = 'normal' | 'plan';

export interface SessionLaunchChoices {
  model?: string;
  role?: string;
  effort?: string;
  mode?: SessionChatMode;
  permission?: string;
}

export type SessionControlSelection =
  | {kind: 'model' | 'role' | 'effort' | 'permission'; value: string}
  | {kind: 'mode'; value: SessionChatMode}
  | {kind: 'resetModel'};

export interface SessionControlState {
  harness: string;
  model: string | null;
  role: string | null;
  effort: string | null;
  effortSupported: boolean;
  mode: SessionChatMode;
  planRequiresAsk: boolean;
  planUnavailable: string | null;
  permission: string | null;
  delegatedAccess: string | null;
  models: {id: string; name: string; efforts: string[]}[];
  roles: string[];
  roleModels: Record<string, {model: string; effort: string | null}>;
  permissions: string[];
  bound: boolean;
  modelPending: boolean;
  permissionOnResume: boolean;
  modelUnavailable: string | null;
  rolesUnavailable: string | null;
}

export interface SessionControlsApi {
  sessionControls(session: string | null, harness: string | null, catalog: boolean, project?: string | null): Promise<SessionControlState>;
  sessionControlsSet(session: string, selection: SessionControlSelection): Promise<string | null>;
}

function plainRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null &&
    (Object.getPrototypeOf(value) === Object.prototype || Object.getPrototypeOf(value) === null);
}

const limits = {model: 512, role: 128, effort: 64, permission: 64} as const;
function choice(kind: keyof typeof limits, value: unknown): string {
  if (typeof value !== 'string' || !value || value.trim() !== value ||
      /[\u0000-\u001f\u007f-\u009f\ud800-\udfff]/u.test(value) ||
      new TextEncoder().encode(value).length > limits[kind]) {
    throw new TypeError(`Invalid ${kind} selection`);
  }
  return value;
}

function chatMode(value: unknown): SessionChatMode {
  if (value !== 'normal' && value !== 'plan') throw new TypeError('Unknown chat mode');
  return value;
}

export function parseSessionLaunchChoices(value: unknown): SessionLaunchChoices | undefined {
  if (value === undefined) return undefined;
  if (!plainRecord(value) || Reflect.ownKeys(value).some(key =>
    key !== 'model' && key !== 'role' && key !== 'effort' && key !== 'mode' && key !== 'permission')) {
    throw new TypeError('Invalid session launch choices');
  }
  if (Object.hasOwn(value, 'model') && Object.hasOwn(value, 'role')) {
    throw new TypeError('Choose either a model or a role');
  }
  const result: SessionLaunchChoices = {};
  for (const kind of ['model', 'role', 'effort', 'permission'] as const) {
    if (Object.hasOwn(value, kind)) result[kind] = choice(kind, value[kind]);
  }
  if (Object.hasOwn(value, 'mode')) result.mode = chatMode(value.mode);
  return result;
}

const readRequest = {
  channel: 'omgui:sessionControls' as const,
  parse(args: readonly unknown[]): [string | null, string | null, boolean, string | null] {
    const [session, harness, catalog, project = null] = args;
    if (args.length < 3 || args.length > 4 || typeof catalog !== 'boolean' ||
        (harness !== null && (typeof harness !== 'string' || !/^[A-Za-z0-9_-]{1,64}$/.test(harness))) ||
        (session === null ? harness === null : project !== null)) {
      throw new TypeError('Invalid session controls target');
    }
    return [session === null ? null : parseSessionId(session), harness, catalog, project === null ? null : parseNoteProject(project)];
  },
};

const request = requestsFor<SessionControlsApi>();

export const sessionControlsRequests = {
  sessionControls: readRequest,
  sessionControlsSet: request('sessionControlsSet', 2, ([session, selection]) => {
    if (!plainRecord(selection) || !Object.hasOwn(selection, 'kind')) {
      throw new TypeError('Invalid session control selection');
    }
    const {kind, value} = selection;
    const id = parseSessionId(session);
    if (kind === 'resetModel' && Reflect.ownKeys(selection).length === 1) return [id, {kind}];
    if (Reflect.ownKeys(selection).length !== 2 || !Object.hasOwn(selection, 'value')) {
      throw new TypeError('Invalid session control selection');
    }
    if (kind === 'mode') return [id, {kind, value: chatMode(value)}];
    if (kind !== 'model' && kind !== 'role' && kind !== 'effort' && kind !== 'permission') {
      throw new TypeError('Unknown session control');
    }
    return [id, {kind, value: choice(kind, value)}];
  }),
};
