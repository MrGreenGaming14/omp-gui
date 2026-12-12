import {jamLibraryRequest, type JamLibraryRequest, type JamLibraryResult} from './jamLibrary';
import {parseSessionId} from './sessionId';
import {requestsFor} from './request';

export type JamNodeDefinition =
  | {kind: 'agent'; agent: string | null; harness: string | null; prompt: string; description: string | null}
  | {kind: 'program'; argv: string[] | null; shell: string | null; description: string | null}
  | {kind: 'graph'; graph: string; description: string | null};

export type JamNodeRuntime =
  | {kind: 'agent'; agent: string | null; harness: string; prompt: string}
  | {kind: 'program'; argv: string[] | null; shell: string | null; command: string | null; commandState: 'pending' | 'dispatched' | null};

export interface JamNode {
  id: string;
  label: string;
  state: string;
  detail: string;
  definition: JamNodeDefinition | null;
  runtime: JamNodeRuntime | null;
}

export interface JamIncident {
  id: number;
  path: string;
  kind: string;
  detail: string;
  at: number;
  resolved: string | null;
  options: string[];
}

interface JamRunHeader {
  id: string;
  title: string;
  state: string;
  outcome: string | null;
  openIncidents: number;
}

export interface DetailedJamRun extends JamRunHeader {
  detailed: true;
  nodes: JamNode[];
  edges: {from: string; to: string; label: string; maxVisits?: number}[];
  positions: Record<string, [number, number]>;
  activity: {at: number; text: string}[];
  incidents: JamIncident[];
}

export type JamRun = DetailedJamRun | (JamRunHeader & {
  detailed: false;
  nodes?: never;
  edges?: never;
  positions?: never;
  activity?: never;
  incidents?: never;
});

export interface JamSnapshot {
  revision: string;
  root: string | null;
  channels: {name: string; private: boolean; memberIds?: string[]}[];
  members: {id: string; label: string; state: string; status: string; updated: number}[];
  posts: {
    id: string; channel: string; title: string; body: string; author: string; created: number;
    unread: boolean; mentioned: boolean; unreadCount: number; mentionCount: number;
    replies: {id: string; author: string; body: string; created: number}[];
  }[];
  runs: JamRun[];
}

export interface JamProgram {
  path: string;
  visit: number;
  command: string | null;
  cwd: string | null;
  token: string | null;
  state: string;
  outcome: string | null;
  exit: number | null;
  output: string | null;
}

export interface JamReviews {
  revision: string;
  run?: string;
  title?: string;
  paused?: boolean;
  programs: JamProgram[];
}

export type JamAction =
  | {kind: 'post'; channel: string; title: string; body: string}
  | {kind: 'reply'; post: string; body: string}
  | {kind: 'read'; ids: string[]}
  | {kind: 'channel'; name: string; members: string[]}
  | {kind: 'place'; run: string; node: string; position: [number, number]}
  | {kind: 'resetLayout'; run: string}
  | {kind: 'pause' | 'resume' | 'cancel' | 'rerun'; run: string}
  | {kind: 'review'; run: string; path: string; token: string; allow: boolean}
  | {kind: 'resolve'; run: string; incident: number; action: 'retry' | 'skip' | 'fail'; outcome?: string};

function text(value: unknown, max: number) {
  if (typeof value !== 'string' || value.length > max || /[\0\uD800-\uDFFF]/u.test(value)) {
    throw new TypeError('Invalid Jam text');
  }
  return value;
}

function ids(value: unknown) {
  if (!Array.isArray(value) || value.length > 65_536) throw new TypeError('Invalid Jam IDs');
  return Array.from(value, id => text(id, 256));
}

function parseAction(value: unknown): JamAction {
  if (!value || typeof value !== 'object') throw new TypeError('Invalid Jam action');
  const action = value as Record<string, unknown>;
  const {kind} = action;
  switch (kind) {
    case 'post': return {kind, channel: text(action.channel, 1024), title: text(action.title, 200), body: text(action.body, 8192)};
    case 'reply': return {kind, post: text(action.post, 256), body: text(action.body, 8192)};
    case 'read': return {kind, ids: ids(action.ids)};
    case 'channel': return {kind, name: text(action.name, 1024), members: ids(action.members)};
    case 'place': {
      const {position} = action;
      if (!Array.isArray(position) || position.length !== 2 || !position.every(Number.isFinite)) {
        throw new TypeError('Invalid Jam node position');
      }
      return {kind, run: parseSessionId(action.run), node: text(action.node, 4096), position: [position[0], position[1]]};
    }
    case 'resetLayout': return {kind, run: parseSessionId(action.run)};
    case 'pause': case 'resume': case 'cancel': case 'rerun': return {kind, run: parseSessionId(action.run)};
    case 'review': {
      const {token, allow} = action;
      if (typeof token !== 'string' || !/^[a-f0-9]{16}$/.test(token) || typeof allow !== 'boolean') {
        throw new TypeError('Invalid Jam program review');
      }
      return {kind, run: parseSessionId(action.run), path: text(action.path, 16384), token, allow};
    }
    case 'resolve': {
      const run = parseSessionId(action.run);
      const {incident, action: resolution, outcome} = action;
      if (typeof incident !== 'number' || !Number.isInteger(incident) || incident < 1 || incident > 1_000_000) {
        throw new TypeError('Invalid Jam incident ID');
      }
      if (resolution !== 'retry' && resolution !== 'skip' && resolution !== 'fail') {
        throw new TypeError('Invalid Jam incident resolution');
      }
      return {kind, run, incident, action: resolution, ...(outcome === undefined ? {} : {outcome: text(outcome, 256)})};
    }
    default: throw new TypeError('Unknown Jam action');
  }
}

export interface JamApi {
  jamLibrary(sessionId: string, action: JamLibraryRequest): Promise<JamLibraryResult>;
  jamReviews(sessionId: string, revision: string | null, waitMs: number): Promise<JamReviews | null>;
  jamSnapshot(sessionId: string, revision: string | null, detail: string | null, waitMs: number): Promise<JamSnapshot | null>;
  jamAction(sessionId: string, action: JamAction): Promise<void>;
}

function waitTime(value: unknown) {
  if (typeof value !== 'number' || !Number.isInteger(value) || value < 0 || value > 30_000) {
    throw new TypeError('Invalid Jam wait');
  }
  return value;
}

const request = requestsFor<JamApi>();

export const jamRequests = {
  jamLibrary: jamLibraryRequest,
  jamReviews: request('jamReviews', 3, ([sessionId, revision, waitMs]) => {
    if (revision !== null && (typeof revision !== 'string' || !/^$|^[A-Za-z0-9_.-]{1,128}:[0-9]{1,20}$/.test(revision))) {
      throw new TypeError('Invalid Jam program revision');
    }
    return [parseSessionId(sessionId), revision, waitTime(waitMs)];
  }),
  jamSnapshot: request('jamSnapshot', 4, ([sessionId, revision, detail, waitMs]) => {
    if (revision !== null && (typeof revision !== 'string' || !/^$|^[A-Za-z0-9_.-]{1,128}:[0-9]{1,20}:[0-9]{1,20}$/.test(revision))) {
      throw new TypeError('Invalid Jam revision');
    }
    return [parseSessionId(sessionId), revision, detail === null ? null : parseSessionId(detail), waitTime(waitMs)];
  }),
  jamAction: request('jamAction', 2, ([sessionId, action]) => [parseSessionId(sessionId), parseAction(action)]),
};
