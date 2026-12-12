import type {FullOutputRef, Transcript} from './api';
import {parseFullOutputRef, parseTranscript, parseTranscriptMessages} from './ipc';
import {parseSessionId} from './sessionId';
import {requestsFor} from './request';
import {int, isInt, isPlainRecord, nonBlankInput, nullableString} from './validation';
import {isTimelineRevision, type TimelineUpdate} from './sessionTimeline';

export const SESSION_ACTIVITY_MAX_QUESTION_LENGTH = 65_536;

export type AgentPresence = 'live' | 'idle' | 'asleep';
export type ActivityTone = 'accent' | 'ok' | 'warn' | 'danger' | 'muted';

export interface AgentSummary {
  model?: string;
  modelShort?: string;
  totalTokens?: number;
  contextTokens?: number;
  contextWindow?: number;
  contextPercent?: number;
  cost?: number;
  costLabel?: string;
  activity?: string;
}

export interface AgentDetailField {
  label: string;
  value: string;
  timestampMs?: number;
}

export interface AgentDetailSection {
  title: string;
  fields: AgentDetailField[];
}

export interface AgentDetailsView {
  sections: AgentDetailSection[];
}

export interface AgentItem {
  nodeId: number;
  id?: string;
  childSessionId?: string;
  harness?: string;
  presence: AgentPresence;
  title: string;
  fullTitle?: string;
  statusLabel: string;
  tone: ActivityTone;
  running: boolean;
  pending: boolean;
  waitingForInput: boolean;
  waitingOn: boolean;
  delegatedAccess?: string;
  detached: boolean;
  exitCode?: number;
  elapsedMs?: number;
  output: string;
  outputPreview?: string;
  canOpen: boolean;
  canOpenSession: boolean;
  hasTranscript: boolean;
  canDetach: boolean;
  canStop: boolean;
  summary?: AgentSummary;
  details?: AgentDetailsView;
}

export interface BackgroundJobItem {
  nodeId: number;
  title: string;
  fullTitle?: string;
  statusLabel: string;
  tone: ActivityTone;
  running: boolean;
  exitCode?: number;
  elapsedMs?: number;
  detached: boolean;
  waitingOn: boolean;
  canStop: boolean;
  output: string;
  outputPreview?: string;
  fullOutput?: FullOutputRef;
}

export interface SessionActivitySnapshot {
  sessionId: string;
  waitBlocked: boolean;
  nowMs: number;
  agents: AgentItem[];
  jobs: BackgroundJobItem[];
}

export interface AgentTranscriptPayload {
  title: string;
  transcript: Transcript;
}

export type SessionTreeRowKind = 'session' | 'forkPoint' | 'turn';

export interface SessionTreeRow {
  rowId: string;
  kind: SessionTreeRowKind;
  depth: number;
  sessionId: string;
  label: string;
  harness?: string;
  delegated: boolean;
  isCurrent: boolean;
  onPath: boolean;
  hasChildren: boolean;
  turnNodeId?: number;
  seq?: number;
}

export interface SessionTreeSnapshot {
  currentId: string;
  rows: SessionTreeRow[];
}

export interface RewindResult {
  status: 'ok' | 'recovery';
  draft: string | null;
  message: string | null;
}

export interface BtwTurn {
  question: string;
  answer: string;
  status: string;
  error: string | null;
}

export interface BtwRecord {
  id: string;
  question: string;
  answer: string;
  status: string;
  error: string | null;
  followUps: BtwTurn[];
  updatedAt: number;
}

export interface BtwSnapshot {
  available: boolean;
  bound: boolean;
  running: boolean;
  reason: string | null;
  records: BtwRecord[];
}

export type HarnessAvailabilityStatus =
  | 'ready'
  | 'notInstalled'
  | 'unreachable'
  | 'incompatible'
  | 'failed'
  | 'unknown';

export interface HarnessDiagnostic {
  id: string;
  label: string;
  program: string;
  serverUrl: boolean;
  isDefault: boolean;
  available: boolean;
  status: HarnessAvailabilityStatus;
  version: string | null;
  detail: string | null;
  executable: string | null;
  configured: string | null;
  recoveryHint: string | null;
}

export interface HarnessesOverview {
  defaultId: string;
  harnesses: HarnessDiagnostic[];
}

export interface SessionActivityApi {
  sessionActivity(sessionId: string): Promise<SessionActivitySnapshot>;
  sessionTimeline(sessionId: string, revision: string | null): Promise<TimelineUpdate>;
  sessionAgentTranscript(sessionId: string, nodeId: number): Promise<AgentTranscriptPayload>;
  sessionAgentTranscriptPreview(sessionId: string, nodeId: number): Promise<Transcript['messages']>;
  sessionAgentDetach(sessionId: string, nodeId: number): Promise<string>;
  sessionJobStop(sessionId: string, nodeId: number): Promise<void>;
  sessionTree(sessionId: string): Promise<SessionTreeSnapshot>;
  sessionTreeFork(sessionId: string, nodeId: number): Promise<string>;
  sessionTreeRewind(sessionId: string, nodeId: number): Promise<RewindResult>;
  sessionBtw(sessionId: string): Promise<BtwSnapshot>;
  sessionBtwAsk(sessionId: string, question: string, recordId: string | null): Promise<BtwRecord>;
  sessionBtwCancel(sessionId: string, recordId: string | null): Promise<boolean>;
  harnessesOverview(): Promise<HarnessesOverview>;
  harnessesSetDefault(id: string): Promise<HarnessesOverview>;
  /** The host asks for the program with a native file dialog; the renderer never supplies a path. */
  harnessesChooseExecutable(id: string): Promise<HarnessesOverview>;
  harnessesResetExecutable(id: string): Promise<HarnessesOverview>;
}

const request = requestsFor<SessionActivityApi>();

export function parseNodeId(value: unknown): number {
  return int(value, 1, Number.MAX_SAFE_INTEGER, 'node ID');
}

function parseHarnessId(value: unknown): string {
  if (typeof value !== 'string' || value.length === 0 || value.length > 64 || /[^A-Za-z0-9_-]/.test(value)) {
    throw new TypeError('Invalid harness ID');
  }
  return value;
}

function sessionNode([id, nodeId]: readonly unknown[]): [string, number] {
  return [parseSessionId(id), parseNodeId(nodeId)];
}

function harnessArg([id]: readonly unknown[]): [string] {
  return [parseHarnessId(id)];
}

function parseBtwRecordId(value: unknown): string | null {
  if (value === null) return null;
  if (typeof value !== 'string' || value.length === 0 || value.length > 128 ||
      /[\p{Cc}\uD800-\uDFFF]/u.test(value)) {
    throw new TypeError('Invalid side question record ID');
  }
  return value;
}

export const sessionActivityRequests = {
  sessionActivity: request('sessionActivity', 1, ([id]): [string] => [parseSessionId(id)]),
  sessionAgentTranscript: request('sessionAgentTranscript', 2, sessionNode),
  sessionAgentTranscriptPreview: request('sessionAgentTranscriptPreview', 2, sessionNode),
  sessionAgentDetach: request('sessionAgentDetach', 2, sessionNode),
  sessionJobStop: request('sessionJobStop', 2, sessionNode),
  sessionTimeline: request('sessionTimeline', 2, ([id, revision]): [string, string | null] => {
    if (revision !== null && !isTimelineRevision(revision)) throw new TypeError('Invalid Session Activity revision');
    return [parseSessionId(id), revision];
  }),
  sessionTree: request('sessionTree', 1, ([id]): [string] => [parseSessionId(id)]),
  sessionTreeFork: request('sessionTreeFork', 2, sessionNode),
  sessionTreeRewind: request('sessionTreeRewind', 2, sessionNode),
  sessionBtw: request('sessionBtw', 1, ([id]): [string] => [parseSessionId(id)]),
  sessionBtwAsk: request('sessionBtwAsk', 3, ([id, question, recordId]): [string, string, string | null] => [
    parseSessionId(id),
    nonBlankInput(question, SESSION_ACTIVITY_MAX_QUESTION_LENGTH, 'side question'),
    parseBtwRecordId(recordId),
  ]),
  sessionBtwCancel: request('sessionBtwCancel', 2, ([id, recordId]): [string, string | null] => [
    parseSessionId(id),
    parseBtwRecordId(recordId),
  ]),
  harnessesOverview: request('harnessesOverview', 0, (): [] => []),
  harnessesSetDefault: request('harnessesSetDefault', 1, harnessArg),
  harnessesChooseExecutable: request('harnessesChooseExecutable', 1, harnessArg),
  harnessesResetExecutable: request('harnessesResetExecutable', 1, harnessArg),
};

function optionalString(value: unknown): value is string | undefined {
  return value === undefined || typeof value === 'string';
}

function optionalInt(value: unknown): value is number | undefined {
  return value === undefined || (typeof value === 'number' && Number.isSafeInteger(value));
}

function optionalNumber(value: unknown): value is number | undefined {
  return value === undefined || (typeof value === 'number' && Number.isFinite(value));
}

function isAgentPresence(value: unknown): value is AgentPresence {
  return value === 'live' || value === 'idle' || value === 'asleep';
}

function isActivityTone(value: unknown): value is ActivityTone {
  return value === 'accent' || value === 'ok' || value === 'warn' || value === 'danger' || value === 'muted';
}

function parseAgentSummary(value: unknown): AgentSummary | undefined {
  if (value === undefined) return undefined;
  if (!isPlainRecord(value) ||
      !optionalString(value.model) || !optionalString(value.modelShort) ||
      !optionalInt(value.totalTokens) || !optionalInt(value.contextTokens) ||
      !optionalInt(value.contextWindow) || !optionalInt(value.contextPercent) ||
      !optionalNumber(value.cost) || !optionalString(value.costLabel) ||
      !optionalString(value.activity)) {
    throw new TypeError('Invalid agent summary');
  }
  return value as AgentSummary;
}

function parseAgentDetails(value: unknown): AgentDetailsView | undefined {
  if (value === undefined) return undefined;
  if (!isPlainRecord(value) || !Array.isArray(value.sections)) {
    throw new TypeError('Invalid agent details');
  }
  const sections = value.sections.map((section, sectionIndex) => {
    if (!isPlainRecord(section) || typeof section.title !== 'string' || !Array.isArray(section.fields)) {
      throw new TypeError(`Invalid agent detail section at index ${sectionIndex}`);
    }
    const fields = section.fields.map((field, fieldIndex) => {
      if (!isPlainRecord(field) || typeof field.label !== 'string' || typeof field.value !== 'string' ||
          !optionalInt(field.timestampMs)) {
        throw new TypeError(`Invalid agent detail field at index ${fieldIndex}`);
      }
      return {
        label: field.label,
        value: field.value,
        ...(field.timestampMs === undefined ? {} : {timestampMs: field.timestampMs}),
      };
    });
    return {title: section.title, fields};
  });
  return {sections};
}

function parseAgentItem(value: unknown, index: number): AgentItem {
  if (!isPlainRecord(value) || !isAgentPresence(value.presence) || !isActivityTone(value.tone) ||
      typeof value.title !== 'string' || !optionalString(value.fullTitle) ||
      !optionalString(value.id) || !optionalString(value.childSessionId) || !optionalString(value.harness) ||
      typeof value.statusLabel !== 'string' || typeof value.running !== 'boolean' ||
      typeof value.pending !== 'boolean' || typeof value.waitingForInput !== 'boolean' ||
      typeof value.waitingOn !== 'boolean' || !optionalString(value.delegatedAccess) ||
      typeof value.detached !== 'boolean' || !optionalInt(value.exitCode) ||
      !optionalInt(value.elapsedMs) || typeof value.output !== 'string' ||
      !optionalString(value.outputPreview) || typeof value.canOpen !== 'boolean' ||
      typeof value.canOpenSession !== 'boolean' || typeof value.hasTranscript !== 'boolean' ||
      typeof value.canDetach !== 'boolean' || typeof value.canStop !== 'boolean') {
    throw new TypeError(`Invalid agent item at index ${index}`);
  }
  return {
    nodeId: parseNodeId(value.nodeId),
    ...(value.id === undefined ? {} : {id: value.id}),
    ...(value.childSessionId === undefined ? {} : {childSessionId: parseSessionId(value.childSessionId)}),
    ...(value.harness === undefined ? {} : {harness: value.harness}),
    presence: value.presence,
    title: value.title,
    ...(value.fullTitle === undefined ? {} : {fullTitle: value.fullTitle}),
    statusLabel: value.statusLabel,
    tone: value.tone,
    running: value.running,
    pending: value.pending,
    waitingForInput: value.waitingForInput,
    waitingOn: value.waitingOn,
    ...(value.delegatedAccess === undefined ? {} : {delegatedAccess: value.delegatedAccess}),
    detached: value.detached,
    ...(value.exitCode === undefined ? {} : {exitCode: value.exitCode}),
    ...(value.elapsedMs === undefined ? {} : {elapsedMs: value.elapsedMs}),
    output: value.output,
    ...(value.outputPreview === undefined ? {} : {outputPreview: value.outputPreview}),
    canOpen: value.canOpen,
    canOpenSession: value.canOpenSession,
    hasTranscript: value.hasTranscript,
    canDetach: value.canDetach,
    canStop: value.canStop,
    ...(value.summary === undefined ? {} : {summary: parseAgentSummary(value.summary)}),
    ...(value.details === undefined ? {} : {details: parseAgentDetails(value.details)}),
  };
}

function parseBackgroundJobItem(value: unknown, index: number): BackgroundJobItem {
  if (!isPlainRecord(value) || !isActivityTone(value.tone) ||
      typeof value.title !== 'string' || !optionalString(value.fullTitle) ||
      typeof value.statusLabel !== 'string' || typeof value.running !== 'boolean' ||
      !optionalInt(value.exitCode) || !optionalInt(value.elapsedMs) ||
      typeof value.detached !== 'boolean' || typeof value.waitingOn !== 'boolean' ||
      typeof value.canStop !== 'boolean' || typeof value.output !== 'string' ||
      !optionalString(value.outputPreview)) {
    throw new TypeError(`Invalid background job item at index ${index}`);
  }
  return {
    nodeId: parseNodeId(value.nodeId),
    title: value.title,
    ...(value.fullTitle === undefined ? {} : {fullTitle: value.fullTitle}),
    statusLabel: value.statusLabel,
    tone: value.tone,
    running: value.running,
    ...(value.exitCode === undefined ? {} : {exitCode: value.exitCode}),
    ...(value.elapsedMs === undefined ? {} : {elapsedMs: value.elapsedMs}),
    detached: value.detached,
    waitingOn: value.waitingOn,
    canStop: value.canStop,
    output: value.output,
    ...(value.outputPreview === undefined ? {} : {outputPreview: value.outputPreview}),
    ...(value.fullOutput === undefined ? {} : {fullOutput: parseFullOutputRef(value.fullOutput)}),
  };
}

export function parseSessionActivitySnapshot(json: string): SessionActivitySnapshot {
  const parsed: unknown = JSON.parse(json);
  if (!isPlainRecord(parsed) || typeof parsed.waitBlocked !== 'boolean' ||
      typeof parsed.nowMs !== 'number' || !Number.isSafeInteger(parsed.nowMs) ||
      !Array.isArray(parsed.agents) || !Array.isArray(parsed.jobs)) {
    throw new TypeError('Invalid session activity snapshot');
  }
  return {
    sessionId: parseSessionId(parsed.sessionId),
    waitBlocked: parsed.waitBlocked,
    nowMs: parsed.nowMs,
    agents: parsed.agents.map(parseAgentItem),
    jobs: parsed.jobs.map(parseBackgroundJobItem),
  };
}

export function parseAgentTranscriptPayload(json: string): AgentTranscriptPayload {
  const parsed: unknown = JSON.parse(json);
  if (!isPlainRecord(parsed) || typeof parsed.title !== 'string' || !isPlainRecord(parsed.transcript)) {
    throw new TypeError('Invalid subagent transcript payload');
  }
  return {
    title: parsed.title,
    transcript: parseTranscript(JSON.stringify(parsed.transcript)),
  };
}

export function parseAgentTranscriptPreview(json: string): Transcript['messages'] {
  return parseTranscriptMessages(JSON.parse(json));
}

function isTreeRowKind(value: unknown): value is SessionTreeRowKind {
  return value === 'session' || value === 'forkPoint' || value === 'turn';
}

export function parseSessionTreeSnapshot(json: string): SessionTreeSnapshot {
  const parsed: unknown = JSON.parse(json);
  if (!isPlainRecord(parsed) || !Array.isArray(parsed.rows)) {
    throw new TypeError('Invalid session tree snapshot');
  }
  return {
    currentId: parseSessionId(parsed.currentId),
    rows: parsed.rows.map((row, index) => {
      if (!isPlainRecord(row) || typeof row.rowId !== 'string' || !isTreeRowKind(row.kind) ||
          !isInt(row.depth) ||
          typeof row.label !== 'string' || !optionalString(row.harness) ||
          typeof row.delegated !== 'boolean' || typeof row.isCurrent !== 'boolean' ||
          typeof row.onPath !== 'boolean' || typeof row.hasChildren !== 'boolean' ||
          (row.turnNodeId !== undefined && !isInt(row.turnNodeId, 1, Number.MAX_SAFE_INTEGER)) ||
          (row.seq !== undefined && !isInt(row.seq, 0, Number.MAX_SAFE_INTEGER))) {
        throw new TypeError(`Invalid session tree row at index ${index}`);
      }
      return {
        rowId: row.rowId,
        kind: row.kind,
        depth: row.depth,
        sessionId: parseSessionId(row.sessionId),
        label: row.label,
        ...(row.harness === undefined ? {} : {harness: row.harness}),
        delegated: row.delegated,
        isCurrent: row.isCurrent,
        onPath: row.onPath,
        hasChildren: row.hasChildren,
        ...(row.turnNodeId === undefined ? {} : {turnNodeId: row.turnNodeId}),
        ...(row.seq === undefined ? {} : {seq: row.seq}),
      };
    }),
  };
}

export function parseRewindResult(json: string): RewindResult {
  const parsed: unknown = JSON.parse(json);
  if (!isPlainRecord(parsed) || (parsed.status !== 'ok' && parsed.status !== 'recovery') ||
      !nullableString(parsed.draft) || !nullableString(parsed.message)) {
    throw new TypeError('Invalid rewind result');
  }
  return {status: parsed.status, draft: parsed.draft, message: parsed.message};
}

function parseBtwTurn(value: unknown, index: number): BtwTurn {
  if (!isPlainRecord(value) || typeof value.question !== 'string' || typeof value.answer !== 'string' ||
      typeof value.status !== 'string' || !nullableString(value.error)) {
    throw new TypeError(`Invalid side question follow-up at index ${index}`);
  }
  return {question: value.question, answer: value.answer, status: value.status, error: value.error};
}

export function parseBtwRecordValue(value: unknown): BtwRecord {
  if (!isPlainRecord(value) || typeof value.id !== 'string' || !value.id ||
      typeof value.question !== 'string' || typeof value.answer !== 'string' ||
      typeof value.status !== 'string' || !nullableString(value.error) ||
      !Array.isArray(value.followUps) || typeof value.updatedAt !== 'number' || !Number.isFinite(value.updatedAt)) {
    throw new TypeError('Invalid side question record');
  }
  return {
    id: value.id,
    question: value.question,
    answer: value.answer,
    status: value.status,
    error: value.error,
    followUps: value.followUps.map(parseBtwTurn),
    updatedAt: value.updatedAt,
  };
}

export function parseBtwRecord(json: string): BtwRecord {
  return parseBtwRecordValue(JSON.parse(json));
}

export function parseBtwSnapshot(json: string): BtwSnapshot {
  const parsed: unknown = JSON.parse(json);
  if (!isPlainRecord(parsed) || typeof parsed.available !== 'boolean' || typeof parsed.bound !== 'boolean' ||
      typeof parsed.running !== 'boolean' || !nullableString(parsed.reason) || !Array.isArray(parsed.records)) {
    throw new TypeError('Invalid side questions snapshot');
  }
  return {
    available: parsed.available,
    bound: parsed.bound,
    running: parsed.running,
    reason: parsed.reason,
    records: parsed.records.map(parseBtwRecordValue),
  };
}

function isHarnessAvailabilityStatus(value: unknown): value is HarnessAvailabilityStatus {
  return value === 'ready' || value === 'notInstalled' || value === 'unreachable' ||
    value === 'incompatible' || value === 'failed' || value === 'unknown';
}

export function parseHarnessesOverview(json: string): HarnessesOverview {
  const parsed: unknown = JSON.parse(json);
  if (!isPlainRecord(parsed) || typeof parsed.defaultId !== 'string' || !Array.isArray(parsed.harnesses)) {
    throw new TypeError('Invalid harnesses overview');
  }
  return {
    defaultId: parsed.defaultId,
    harnesses: parsed.harnesses.map((entry, index) => {
      if (!isPlainRecord(entry) || typeof entry.label !== 'string' || typeof entry.program !== 'string' ||
          typeof entry.serverUrl !== 'boolean' || typeof entry.isDefault !== 'boolean' ||
          typeof entry.available !== 'boolean' || !isHarnessAvailabilityStatus(entry.status) ||
          !nullableString(entry.version) || !nullableString(entry.detail) ||
          !nullableString(entry.executable) || !nullableString(entry.configured) ||
          !nullableString(entry.recoveryHint)) {
        throw new TypeError(`Invalid harness diagnostic at index ${index}`);
      }
      return {
        id: parseHarnessId(entry.id),
        label: entry.label,
        program: entry.program,
        serverUrl: entry.serverUrl,
        isDefault: entry.isDefault,
        available: entry.available,
        status: entry.status,
        version: entry.version,
        detail: entry.detail,
        executable: entry.executable,
        configured: entry.configured,
        recoveryHint: entry.recoveryHint,
      };
    }),
  };
}
