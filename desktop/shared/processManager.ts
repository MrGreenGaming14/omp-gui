import {requestsFor} from './request';
import {type Decoded, flag, hexToken, int, oneOf, plainRecord, project} from './validation';

export const PROCESS_MANAGER_REFRESH_MS = 2_000;
const MAX_GROUP_ID = '18446744073709551615';
const MAX_GROUPS = 256;
const MAX_MEMORY_SAMPLES = 32;
const MAX_TRUSTED_WORKSPACES = 256;
const MAX_TEXT_LENGTH = 4_096;

export type WorkloadOwner =
  | {kind: 'session'; sessionId: string; title: string | null}
  | {kind: 'terminal'; terminalId: string; label: string}
  | {kind: 'job'; label: string};

export type WorkloadUsage = Decoded<typeof usageFields>;
export type WorkloadPressure = Decoded<typeof pressureFields>;
export type WorkloadGroup = Decoded<typeof groupFields>;
export type WorkloadMemorySample = Decoded<typeof memorySampleFields>;
export type WorkloadSnapshot = Decoded<typeof snapshotFields> & {recentMemory?: WorkloadMemorySample[]};
export type WorkloadStopTicket = Decoded<typeof ticketFields>;

export type RustSharingStatus = Decoded<typeof rustSharingFields> & {
  /** Determined by the Electron host, not the renderer or a translated status message. */
  environmentOverride: boolean;
};

export interface ProcessManagerApi {
  processManagerSnapshot(): Promise<WorkloadSnapshot>;
  processManagerRustStatus(): Promise<RustSharingStatus>;
  processManagerRustTrust(): Promise<void>;
  processManagerRustRevoke(workspaceIndex: number): Promise<void>;
  processManagerInterrupt(groupId: string): Promise<void>;
  processManagerPause(groupId: string): Promise<void>;
  processManagerResume(groupId: string): Promise<void>;
  processManagerRequestStop(groupId: string): Promise<WorkloadStopTicket>;
  processManagerConfirmStop(groupId: string, ticket: string): Promise<void>;
}

const request = requestsFor<ProcessManagerApi>();

function counter(value: unknown, label: string) {
  return int(value, 0, Infinity, label);
}

function optionalPercent(value: unknown) {
  if (value === null || (typeof value === 'number' && value >= 0 && value <= 100)) return value;
  throw new TypeError('Invalid workload pressure');
}

function parseBoundedText(value: unknown, label: string): string {
  if (typeof value !== 'string' || value.length > MAX_TEXT_LENGTH || /[\uD800-\uDFFF]/u.test(value)) {
    throw new TypeError(`Invalid ${label}`);
  }
  return value;
}

export function parseWorkloadGroupId(value: unknown): string {
  if (
    typeof value === 'string' &&
    value.length > 0 &&
    value.length <= MAX_GROUP_ID.length &&
    !/[^0-9]/.test(value) &&
    value[0] !== '0' &&
    (value.length < MAX_GROUP_ID.length || value <= MAX_GROUP_ID)
  ) {
    return value;
  }
  throw new TypeError('Invalid workload group ID');
}

export function parseStopTicket(value: unknown): string {
  return hexToken(value, 'workload stop confirmation');
}

export const processManagerRequests = {
  processManagerSnapshot: request('processManagerSnapshot', 0, (): [] => []),
  processManagerRustStatus: request('processManagerRustStatus', 0, (): [] => []),
  processManagerRustTrust: request('processManagerRustTrust', 0, (): [] => []),
  processManagerRustRevoke: request('processManagerRustRevoke', 1, ([index]): [number] => [
    int(index, 0, MAX_TRUSTED_WORKSPACES - 1, 'trusted workspace index'),
  ]),
  processManagerInterrupt: request('processManagerInterrupt', 1, ([groupId]): [string] => [
    parseWorkloadGroupId(groupId),
  ]),
  processManagerPause: request('processManagerPause', 1, ([groupId]): [string] => [
    parseWorkloadGroupId(groupId),
  ]),
  processManagerResume: request('processManagerResume', 1, ([groupId]): [string] => [
    parseWorkloadGroupId(groupId),
  ]),
  processManagerRequestStop: request('processManagerRequestStop', 1, ([groupId]): [string] => [
    parseWorkloadGroupId(groupId),
  ]),
  processManagerConfirmStop: request('processManagerConfirmStop', 2, ([groupId, ticket]): [string, string] => [
    parseWorkloadGroupId(groupId),
    parseStopTicket(ticket),
  ]),
};

const rustSharingFields = {
  state: oneOf('off', 'ready', 'active', 'unavailable'),
  reason: (value: unknown) => parseBoundedText(value, 'Rust sharing reason'),
  executable: (value: unknown) => value === null ? null : parseBoundedText(value, 'Rust analyzer path'),
  workspaces(value: unknown) {
    if (!Array.isArray(value) || value.length > MAX_TRUSTED_WORKSPACES) throw new TypeError('Invalid Rust sharing status');
    return value.map(path => parseBoundedText(path, 'trusted workspace'));
  },
  servers: counter,
  consumers: counter,
};

export function parseRustSharingStatus(json: string, environmentOverride: boolean): RustSharingStatus {
  return Object.assign(project(rustSharingFields, JSON.parse(json), 'Rust sharing status'), {environmentOverride});
}

const usageFields = {
  tasks: counter,
  memory: counter,
  resident: counter,
  cpuUsec: counter,
  taskLimitHits: counter,
  memoryThrottles: counter,
  oomKills: counter,
};

const limitFields = {
  tasks: counter,
  memoryHigh: counter,
  memoryMax: counter,
  cpuPercent: counter,
};

type WorkloadProtection =
  | {kind: 'active'; limits: Decoded<typeof limitFields>}
  | {kind: 'unavailable'; reason: string};

function parseProtection(value: unknown): WorkloadProtection {
  const protection = plainRecord(value, 'workload protection');
  if (protection.kind === 'active') {
    return {kind: 'active', limits: project(limitFields, protection.limits, 'workload limits')};
  }
  if (protection.kind === 'unavailable') {
    return {
      kind: 'unavailable',
      reason: parseBoundedText(protection.reason, 'protection unavailable reason'),
    };
  }
  throw new TypeError('Invalid workload protection kind');
}

function optionalCounter(value: unknown, label: string) {
  return value === null ? null : counter(value, label);
}

const psiScope = oneOf('omgui', 'current_cgroup', 'host');
const pressureFields = {
  available: flag,
  state: oneOf('normal', 'watch', 'hold'),
  enforce: flag,
  sampleSeq: counter,
  sampledAtUnixMs: optionalCounter,
  hostHeadroomPct: optionalPercent,
  cgroupHeadroomPct: optionalPercent,
  psiScope: (value: unknown, label: string) => value === null ? null : psiScope(value, label),
  memorySomeAvg10Pct: optionalPercent,
  memoryFullAvg10Pct: optionalPercent,
  // Byte readings and events come from the managed workload cgroup, not the PSI fallback scope.
  memoryCurrentBytes: optionalCounter,
  memoryHighBytes: optionalCounter,
  swapCurrentBytes: optionalCounter,
  swapMaxBytes: optionalCounter,
  memoryHighEvents: optionalCounter,
  memoryHighDelta: optionalCounter,
  oomKillCount: optionalCounter,
  lastReason: (value: unknown, label: string) => value === null ? null : pressureReason(value, label),
};

const pressureReason = oneOf(
  'sustained_memory_stalls',
  'low_memory_headroom',
  'sustained_memory_pressure',
  'sustained_workload_reclaim',
  'oom_kill',
  'recovered',
  'scope_changed',
);

function parseOwner(value: unknown): WorkloadOwner {
  const owner = plainRecord(value, 'workload owner');
  switch (owner.kind) {
    case 'session': {
      const sessionId = parseBoundedText(owner.sessionId, 'workload session ID');
      if (!sessionId) throw new TypeError('Invalid workload session ID');
      const title = owner.title === null ? null : parseBoundedText(owner.title, 'workload session title');
      return {kind: 'session', sessionId, title};
    }
    case 'terminal':
      return {
        kind: 'terminal',
        terminalId: parseWorkloadGroupId(owner.terminalId),
        label: parseBoundedText(owner.label, 'workload terminal label'),
      };
    case 'job':
      return {kind: 'job', label: parseBoundedText(owner.label, 'workload job label')};
    default:
      throw new TypeError('Invalid workload owner kind');
  }
}

const groupFields = {
  id: parseWorkloadGroupId,
  owner: parseOwner,
  label: (value: unknown) => parseBoundedText(value, 'workload group label'),
  state: oneOf('running', 'working', 'waiting', 'idle', 'paused', 'exited'),
  stateDetail: (value: unknown) => parseBoundedText(value, 'workload group state detail'),
  paused: flag,
  canInterrupt: flag,
  canPause: flag,
  canResume: flag,
  canStop: flag,
  usage: (value: unknown, label: string) => project(usageFields, value, label),
};

const admissionFields = {
  delegates: counter,
  launchReviews: counter,
  jamAgents: counter,
  jamPrograms: counter,
  recovering: flag,
  shadowWouldDefer: counter,
};

const snapshotFields = {
  sampledMs: counter,
  sampledAtUnixMs: counter,
  protection: parseProtection,
  pressure: (value: unknown) => project(pressureFields, value, 'workload pressure'),
  admission: (value: unknown) => value === null ? null : project(admissionFields, value, 'launch admission'),
  largestGroupId: (value: unknown) => value === null ? null : parseWorkloadGroupId(value),
  total: (value: unknown) => project(usageFields, value, 'workload total usage'),
  groups(value: unknown) {
    if (!Array.isArray(value) || value.length > MAX_GROUPS) throw new TypeError('Invalid workload snapshot');
    return value.map((group, index) => project(groupFields, group, `workload group at index ${index}`));
  },
};

const ticketFields = {
  ticket: parseStopTicket,
  groupId: parseWorkloadGroupId,
  label: (value: unknown) => parseBoundedText(value, 'workload stop label'),
};

const memorySampleFields = {
  groupId: parseWorkloadGroupId,
  sampledAtUnixMs: (value: unknown, label: string) => int(value, 0, 8_640_000_000_000_000, label),
  /** Concurrent process RSS by class at the group's highest observed sample. */
  peakBytes: (value: unknown, label: string) => int(value, 0, Number.MAX_SAFE_INTEGER, label),
  analyzerBytes: counter,
  compilerBytes: counter,
  agentBytes: counter,
  otherBytes: counter,
  exited: flag,
};

function parseMemorySample(value: unknown): WorkloadMemorySample {
  const sample = project(memorySampleFields, value, 'workload memory sample');
  const {peakBytes, analyzerBytes, compilerBytes, agentBytes, otherBytes} = sample;
  if (peakBytes !== analyzerBytes + compilerBytes + agentBytes + otherBytes) {
    throw new TypeError('Invalid workload memory sample');
  }
  return sample;
}

export function parseWorkloadSnapshot(json: string): WorkloadSnapshot {
  const parsed = JSON.parse(json);
  const snapshot: WorkloadSnapshot = project(snapshotFields, parsed, 'workload snapshot');
  const recentMemory: unknown = parsed.recentMemory;
  if (recentMemory !== undefined) {
    if (!Array.isArray(recentMemory) || recentMemory.length > MAX_MEMORY_SAMPLES) {
      throw new TypeError('Invalid workload snapshot');
    }
    snapshot.recentMemory = recentMemory.map(parseMemorySample);
  }
  const {largestGroupId, groups} = snapshot;
  if (largestGroupId !== null && !groups.some(group => group.id === largestGroupId && group.usage.tasks > 0)) {
    throw new TypeError('Invalid largest active workload');
  }
  return snapshot;
}

export function parseWorkloadStopTicket(json: string): WorkloadStopTicket {
  return project(ticketFields, JSON.parse(json), 'workload stop ticket');
}
