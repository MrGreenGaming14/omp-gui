import {parseTranscript} from './ipc';
import {parseSessionId} from './sessionId';
import {requestsFor} from './request';
import type {Transcript} from './api';
import {flag, int, isInt, type Json, record, text} from './validation';

/** How often a visible Peers tile refetches the node state. */
export const PEERS_REFRESH_MS = 2_000;
/** How often an open remote session refetches its replicated transcript. */
export const REMOTE_SESSION_REFRESH_MS = 1_000;

const MAX_TEXT = 4_096;
const MAX_ROWS = 4_096;
const MAX_KEY = 128;
const MAX_FILE_TEXT = 16 * 1024 * 1024;
export const MAX_GRANT_HOURS = 24 * 365 * 10;

export type Tone = 'ok' | 'warn' | 'danger' | 'faint';
export interface StatusLine { text: string; tone: Tone }
export type TailscaleMode = 'off' | 'system' | 'builtin';
export type BuiltinState = 'stopped' | 'starting' | 'needs_login' | 'running' | 'error';
export type Permission = 'view' | 'suggest' | 'drive' | 'fork';
export const PERMISSIONS: readonly Permission[] = ['view', 'suggest', 'drive', 'fork'];
export type Relation = 'current' | 'behind' | 'ahead' | 'version unknown';

export type PeersNode =
  | {running: false; startError: string | null; notice: string | null}
  | {
      running: true; startError: string | null; notice: string | null;
      key: string; name: string; appVersion: string; keySource: string;
      endpoint: StatusLine; lan: StatusLine; listening: boolean;
    };

export interface PeersTailscale {
  mode: TailscaleMode;
  hostname: string;
  sshRouting: boolean;
  applying: boolean;
  notice: string | null;
  systemDetected: boolean;
  ready: boolean;
  builtin: StatusLine & {state: BuiltinState; hasAuthUrl: boolean};
  system: StatusLine;
  systemOff: boolean;
}

export interface PeerRow {
  key: string; name: string; source: string; online: boolean; lastSeenMs: number | null; lastSeen: string;
  appVersion: string; relation: Relation; transport: string; protocol: string; hasAddress: boolean;
}
export interface NearbyRow {
  key: string; name: string; source: string; seenMs: number; lastSeen: string; appVersion: string; relation: Relation;
}
export interface RemoteSessionRow {
  peer: string; peerName: string; id: string; title: string; harness: string; access: string;
  canDrive: boolean; canFork: boolean; online: boolean;
}
export interface SharedFolderRow { peer: string; peerName: string; path: string; canWrite: boolean; online: boolean }
export interface GrantRow {
  id: string; peer: string; peerName: string; direction: 'given' | 'received'; summary: string; reshare: boolean; ended: boolean;
}
export interface ResourceRow {
  key: string; label: string; permissions: Permission[]; initial: Permission; prompt: boolean; ssh: boolean;
}
export interface FolderEntry { name: string; dir: boolean; size: number }

export type PeersScreen =
  | {kind: 'panel'}
  | {
      kind: 'folder'; id: string; peer: string; peerName: string; folder: string; canWrite: boolean; path: string;
      entries: FolderEntry[]; file: {path: string; size: number; binary: boolean} | null;
    }
  | {
      kind: 'remote'; id: string; peer: string; peerName: string; session: string; title: string;
      canDrive: boolean; canFork: boolean; notice: string | null;
    };

export interface PeersSnapshot {
  now: number;
  node: PeersNode;
  tailscale: PeersTailscale;
  peers: PeerRow[];
  nearby: NearbyRow[];
  remoteSessions: RemoteSessionRow[];
  sharedFolders: SharedFolderRow[];
  grants: GrantRow[];
  resources: ResourceRow[];
  screen: PeersScreen;
}

/** The grant form's resource key for the folder chosen in the host's folder dialog. */
export const CHOSEN_FOLDER = 'folder';

/** An opaque, single-use picker result; the renderer never invents a folder path. */
export interface PickedFolder {token: string; folder: string}

export interface GrantRequest {
  peer: string;
  resource: string;
  permission: Permission;
  ttlHours: number;
  reshare: boolean;
  futureSessions: boolean;
  sshConfirmed: boolean;
}

export interface PeersApi {
  peersSnapshot(): Promise<PeersSnapshot>;
  peersCheckPresence(): Promise<PeersSnapshot>;
  peersRestartNode(): Promise<PeersSnapshot>;
  peersAddPeer(key: string, address: string): Promise<PeersSnapshot>;
  peersAddNearby(key: string): Promise<PeersSnapshot>;
  peersRenamePeer(key: string, name: string): Promise<PeersSnapshot>;
  peersRemovePeer(key: string): Promise<PeersSnapshot>;
  /** Copies a node key through the host's clipboard, which the renderer cannot reach. */
  peersCopyKey(key: string): Promise<void>;
  /** Opens a host folder dialog; returns an opaque picker token for the grant, or null if cancelled. */
  peersChooseFolder(): Promise<PickedFolder | null>;
  peersIssueGrant(grant: GrantRequest): Promise<PeersSnapshot>;
  peersRenewGrant(id: string): Promise<PeersSnapshot>;
  peersRevokeGrant(id: string): Promise<PeersSnapshot>;
  peersScanTailnet(): Promise<{found: number; snapshot: PeersSnapshot}>;
  peersSetTailscaleMode(mode: TailscaleMode): Promise<PeersSnapshot>;
  peersSaveTailscaleSettings(hostname: string, sshRouting: boolean): Promise<PeersSnapshot>;
  peersSubmitTailscaleAuthKey(authKey: string): Promise<PeersSnapshot>;
  peersTailscaleLogout(): Promise<PeersSnapshot>;
  peersOpenTailscaleLogin(): Promise<void>;
  peersCopyTailscaleLogin(): Promise<void>;
  peersOpenFolder(peer: string, folder: string): Promise<PeersSnapshot>;
  peersListFolder(screen: string, path: string): Promise<PeersSnapshot>;
  peersOpenFolderFile(screen: string, path: string): Promise<PeersSnapshot>;
  peersFolderFileText(screen: string, path: string): Promise<string | null>;
  peersSaveFolderFile(screen: string, path: string, content: string): Promise<PeersSnapshot>;
  peersCloseFolderFile(screen: string): Promise<PeersSnapshot>;
  peersCloseScreen(screen: string): Promise<PeersSnapshot>;
  peersOpenRemoteSession(peer: string, session: string): Promise<PeersSnapshot>;
  peersRemoteTranscript(screen: string): Promise<Transcript>;
  peersSendRemotePrompt(screen: string, text: string): Promise<void>;
  peersAnswerRemoteDecision(screen: string, decision: string, values: string[], reason: string): Promise<void>;
  peersForkRemoteSession(peer: string, session: string): Promise<{sessionId: string; snapshot: PeersSnapshot}>;
}

function optionalText(value: unknown, label: string): string | null {
  return value === null || value === undefined ? null : text(value, label);
}

function count(value: unknown, label: string): number {
  return int(value, 0, Number.MAX_SAFE_INTEGER, label);
}

function oneOf<T extends string>(value: unknown, options: readonly T[], label: string): T {
  if (!options.includes(value as T)) throw new TypeError(`Invalid ${label}`);
  return value as T;
}

function rows<T>(value: unknown, label: string, parse: (row: Json) => T): T[] {
  if (!Array.isArray(value) || value.length > MAX_ROWS) throw new TypeError(`Invalid ${label}`);
  return value.map(row => parse(record(row, label)));
}

const tones = ['ok', 'warn', 'danger', 'faint'] as const;
const relations = ['current', 'behind', 'ahead', 'version unknown'] as const;

function statusLine(value: unknown, label: string): StatusLine {
  const row = record(value, label);
  return {text: text(row.text, label), tone: oneOf(row.tone, tones, label)};
}

function parseNode(value: unknown): PeersNode {
  const node = record(value, 'peer node');
  const startError = optionalText(node.startError, 'start error');
  const notice = optionalText(node.notice, 'peer notice');
  if (!flag(node.running, 'peer node state')) return {running: false, startError, notice};
  return {
    running: true, startError, notice,
    key: text(node.key, 'node key', MAX_KEY),
    name: text(node.name, 'node name'),
    appVersion: text(node.appVersion, 'app version'),
    keySource: text(node.keySource, 'key source'),
    endpoint: statusLine(node.endpoint, 'endpoint'),
    lan: statusLine(node.lan, 'LAN discovery'),
    listening: flag(node.listening, 'endpoint state'),
  };
}

function parseTailscale(value: unknown): PeersTailscale {
  const ts = record(value, 'Tailscale');
  const builtin = record(ts.builtin, 'built-in Tailscale');
  return {
    mode: oneOf(ts.mode, ['off', 'system', 'builtin'] as const, 'Tailscale mode'),
    hostname: text(ts.hostname, 'Tailscale hostname'),
    sshRouting: flag(ts.sshRouting, 'Tailscale SSH routing'),
    applying: flag(ts.applying, 'Tailscale state'),
    notice: optionalText(ts.notice, 'Tailscale notice'),
    systemDetected: flag(ts.systemDetected, 'Tailscale detection'),
    ready: flag(ts.ready, 'Tailscale readiness'),
    builtin: {
      ...statusLine(builtin, 'built-in Tailscale'),
      state: oneOf(builtin.state, ['stopped', 'starting', 'needs_login', 'running', 'error'] as const, 'built-in Tailscale state'),
      hasAuthUrl: flag(builtin.hasAuthUrl, 'Tailscale login'),
    },
    system: statusLine(ts.system, 'system Tailscale'),
    systemOff: ts.systemOff === undefined ? true : flag(ts.systemOff, 'system Tailscale'),
  };
}

function parseEntry(row: Json): FolderEntry {
  return {name: text(row.name, 'folder entry'), dir: flag(row.dir, 'folder entry'), size: count(row.size, 'folder entry size')};
}

function parseScreen(value: unknown): PeersScreen {
  const screen = record(value, 'Peers screen');
  switch (screen.kind) {
    case 'panel': return {kind: 'panel'};
    case 'folder': {
      const file = screen.file === null || screen.file === undefined ? null : record(screen.file, 'open file');
      return {
        kind: 'folder',
        id: screenId(screen.id, 'folder screen'),
        peer: text(screen.peer, 'folder peer', MAX_KEY),
        peerName: text(screen.peerName, 'folder peer name'),
        folder: text(screen.folder, 'shared folder'),
        canWrite: flag(screen.canWrite, 'folder access'),
        path: text(screen.path, 'folder path'),
        entries: rows(screen.entries, 'folder entries', parseEntry),
        file: file && {path: text(file.path, 'file path'), size: count(file.size, 'file size'), binary: flag(file.binary, 'file kind')},
      };
    }
    case 'remote': return {
      kind: 'remote',
      id: screenId(screen.id, 'remote screen'),
      peer: text(screen.peer, 'remote peer', MAX_KEY),
      peerName: text(screen.peerName, 'remote peer name'),
      session: text(screen.session, 'remote session'),
      title: text(screen.title, 'remote session title'),
      canDrive: flag(screen.canDrive, 'remote access'),
      canFork: flag(screen.canFork, 'remote access'),
      notice: optionalText(screen.notice, 'remote notice'),
    };
    default: throw new TypeError('Invalid Peers screen');
  }
}

/** A native screen instance: positive decimal, bound to the screen that rendered a control. */
function screenId(value: unknown, label = 'Peers screen'): string {
  if (typeof value !== 'string' || !/^[1-9][0-9]{0,19}$/.test(value)) throw new TypeError(`Invalid ${label}`);
  return value;
}

function parsePermissions(value: unknown): Permission[] {
  if (!Array.isArray(value) || value.length > PERMISSIONS.length) throw new TypeError('Invalid resource permissions');
  return value.map(permission => oneOf(permission, PERMISSIONS, 'permission'));
}

function parseSnapshotValue(value: unknown): PeersSnapshot {
  const snapshot = record(value, 'peers snapshot');
  return {
    now: count(snapshot.now, 'peers clock'),
    node: parseNode(snapshot.node),
    tailscale: parseTailscale(snapshot.tailscale),
    peers: rows(snapshot.peers, 'peers', row => ({
      key: text(row.key, 'peer key', MAX_KEY), name: text(row.name, 'peer name'), source: text(row.source, 'peer source'),
      online: flag(row.online, 'peer presence'),
      lastSeenMs: row.lastSeenMs === null || row.lastSeenMs === undefined ? null : count(row.lastSeenMs, 'peer last seen'),
      lastSeen: text(row.lastSeen, 'peer last seen'), appVersion: text(row.appVersion, 'peer version'),
      relation: oneOf(row.relation, relations, 'peer version'), transport: text(row.transport, 'peer transport'),
      protocol: text(row.protocol, 'peer protocol'), hasAddress: flag(row.hasAddress, 'peer address'),
    })),
    nearby: rows(snapshot.nearby, 'nearby peers', row => ({
      key: text(row.key, 'peer key', MAX_KEY), name: text(row.name, 'peer name'), source: text(row.source, 'peer source'),
      seenMs: count(row.seenMs, 'peer last seen'), lastSeen: text(row.lastSeen, 'peer last seen'),
      appVersion: text(row.appVersion, 'peer version'), relation: oneOf(row.relation, relations, 'peer version'),
    })),
    remoteSessions: rows(snapshot.remoteSessions, 'shared sessions', row => ({
      peer: text(row.peer, 'session peer', MAX_KEY), peerName: text(row.peerName, 'session peer name'),
      id: text(row.id, 'session id'), title: text(row.title, 'session title'), harness: text(row.harness, 'session harness'),
      access: text(row.access, 'session access'), canDrive: flag(row.canDrive, 'session access'),
      canFork: flag(row.canFork, 'session access'), online: flag(row.online, 'peer presence'),
    })),
    sharedFolders: rows(snapshot.sharedFolders, 'shared folders', row => ({
      peer: text(row.peer, 'folder peer', MAX_KEY), peerName: text(row.peerName, 'folder peer name'),
      path: text(row.path, 'shared folder'), canWrite: flag(row.canWrite, 'folder access'), online: flag(row.online, 'peer presence'),
    })),
    grants: rows(snapshot.grants, 'grants', row => ({
      id: text(row.id, 'grant id', MAX_KEY), peer: text(row.peer, 'grant peer', MAX_KEY), peerName: text(row.peerName, 'grant peer name'),
      direction: oneOf(row.direction, ['given', 'received'] as const, 'grant direction'),
      summary: text(row.summary, 'grant summary'), reshare: flag(row.reshare, 'grant re-share'), ended: flag(row.ended, 'grant state'),
    })),
    resources: rows(snapshot.resources, 'resources', row => ({
      key: text(row.key, 'resource'), label: text(row.label, 'resource label'),
      permissions: parsePermissions(row.permissions),
      initial: oneOf(row.initial, PERMISSIONS, 'permission'),
      prompt: flag(row.prompt, 'resource kind'), ssh: flag(row.ssh, 'resource kind'),
    })),
    screen: parseScreen(snapshot.screen),
  };
}

export function parsePeersSnapshot(json: string): PeersSnapshot {
  return parseSnapshotValue(JSON.parse(json));
}

export function parsePeersScan(json: string): {found: number; snapshot: PeersSnapshot} {
  const value = record(JSON.parse(json), 'Tailscale scan');
  return {found: count(value.found, 'Tailscale scan'), snapshot: parseSnapshotValue(value.snapshot)};
}

export function parsePeersFork(json: string): {sessionId: string; snapshot: PeersSnapshot} {
  const value = record(JSON.parse(json), 'fork result');
  return {sessionId: parseSessionId(value.sessionId), snapshot: parseSnapshotValue(value.snapshot)};
}

export function parseFolderFileText(value: unknown): string | null {
  return value === null || value === undefined ? null : text(value, 'file text', MAX_FILE_TEXT);
}

export {parseTranscript as parseRemoteTranscript};

// ---- Argument parsers, shared by the preload bridge and the host. ----

function arg(value: unknown, label: string, max: number, {empty = false, trim = false} = {}): string {
  if (typeof value !== 'string' || value.length > max || /[\u0000-\u001f\u007f]/.test(value) ||
      (!empty && !(trim ? value.trim() : value))) {
    throw new TypeError(`Invalid ${label}`);
  }
  return value;
}

/** Hex or base32 node keys, optionally prefixed `ed25519/`; the native layer checks the curve point. */
export function isPeerKeyShape(key: string): boolean {
  return /^(ed25519\/)?([0-9a-fA-F]{64}|[A-Za-z2-7]{52})$/.test(key.trim());
}

export function parsePeerKey(value: unknown): string {
  const key = arg(value, 'peer key', MAX_KEY, {trim: true}).trim();
  if (!isPeerKeyShape(key)) throw new TypeError('Invalid public key');
  return key;
}

/** A `/`-separated path inside a shared folder, never absolute or climbing out. */
export function parseFolderPath(value: unknown, {file = false} = {}): string {
  const path = arg(value, 'folder path', 1024, {empty: !file});
  if (path && (path.startsWith('/') || path.includes('\\') || path.split('/').some(part => !part || part === '.' || part === '..'))) {
    throw new TypeError('Invalid folder path');
  }
  return path;
}

export function parseGrantRequest(value: unknown): GrantRequest {
  const grant = record(value, 'grant');
  const keys = Object.keys(grant).sort().join();
  if (keys !== 'futureSessions,peer,permission,reshare,resource,sshConfirmed,ttlHours') throw new TypeError('Invalid grant');
  const ttlHours = grant.ttlHours;
  if (!isInt(ttlHours, 1, MAX_GRANT_HOURS)) {
    throw new TypeError('A grant lasts between 1 and 87600 hours');
  }
  return {
    peer: parsePeerKey(grant.peer),
    resource: arg(grant.resource, 'grant resource', MAX_TEXT),
    permission: oneOf(grant.permission, PERMISSIONS, 'permission'),
    ttlHours,
    reshare: flag(grant.reshare, 'grant re-share'),
    futureSessions: flag(grant.futureSessions, 'grant scope'),
    sshConfirmed: flag(grant.sshConfirmed, 'SSH confirmation'),
  };
}

function grantId(value: unknown): string {
  const id = arg(value, 'grant id', MAX_KEY);
  if (/\s/.test(id)) throw new TypeError('Invalid grant id');
  return id;
}

const none = (): [] => [];

const request = requestsFor<PeersApi>();

export const peersRequests = {
  peersSnapshot: request('peersSnapshot', 0, none),
  peersCheckPresence: request('peersCheckPresence', 0, none),
  peersRestartNode: request('peersRestartNode', 0, none),
  peersAddPeer: request('peersAddPeer', 2, ([key, address]): [string, string] =>
    [parsePeerKey(key), arg(address, 'address', 512, {empty: true})]),
  peersAddNearby: request('peersAddNearby', 1, ([key]): [string] => [parsePeerKey(key)]),
  peersRenamePeer: request('peersRenamePeer', 2, ([key, name]): [string, string] =>
    [parsePeerKey(key), arg(name, 'peer name', 128, {trim: true})]),
  peersRemovePeer: request('peersRemovePeer', 1, ([key]): [string] => [parsePeerKey(key)]),
  peersCopyKey: request('peersCopyKey', 1, ([key]): [string] => [parsePeerKey(key)]),
  peersChooseFolder: request('peersChooseFolder', 0, none),
  peersIssueGrant: request('peersIssueGrant', 1, ([grant]): [GrantRequest] => [parseGrantRequest(grant)]),
  peersRenewGrant: request('peersRenewGrant', 1, ([id]): [string] => [grantId(id)]),
  peersRevokeGrant: request('peersRevokeGrant', 1, ([id]): [string] => [grantId(id)]),
  peersScanTailnet: request('peersScanTailnet', 0, none),
  peersSetTailscaleMode: request('peersSetTailscaleMode', 1, ([mode]): [TailscaleMode] =>
    [oneOf(mode, ['off', 'system', 'builtin'] as const, 'Tailscale mode')]),
  peersSaveTailscaleSettings: request('peersSaveTailscaleSettings', 2, ([hostname, sshRouting]): [string, boolean] =>
    [arg(hostname, 'Tailscale hostname', 63, {empty: true}), flag(sshRouting, 'Tailscale SSH routing')]),
  peersSubmitTailscaleAuthKey: request('peersSubmitTailscaleAuthKey', 1, ([key]): [string] =>
    [arg(key, 'Tailscale auth key', 512, {trim: true})]),
  peersTailscaleLogout: request('peersTailscaleLogout', 0, none),
  peersOpenTailscaleLogin: request('peersOpenTailscaleLogin', 0, none),
  peersCopyTailscaleLogin: request('peersCopyTailscaleLogin', 0, none),
  peersOpenFolder: request('peersOpenFolder', 2, ([peer, folder]): [string, string] =>
    [parsePeerKey(peer), arg(folder, 'shared folder', MAX_TEXT)]),
  peersListFolder: request('peersListFolder', 2, ([screen, path]): [string, string] =>
    [screenId(screen, 'folder screen'), parseFolderPath(path)]),
  peersOpenFolderFile: request('peersOpenFolderFile', 2, ([screen, path]): [string, string] =>
    [screenId(screen, 'folder screen'), parseFolderPath(path, {file: true})]),
  peersFolderFileText: request('peersFolderFileText', 2, ([screen, path]): [string, string] =>
    [screenId(screen, 'folder screen'), parseFolderPath(path, {file: true})]),
  peersSaveFolderFile: request('peersSaveFolderFile', 3, ([screen, path, content]): [string, string, string] => {
    if (typeof content !== 'string' || content.length > MAX_FILE_TEXT) throw new TypeError('Invalid file content');
    return [screenId(screen, 'folder screen'), parseFolderPath(path, {file: true}), content];
  }),
  peersCloseFolderFile: request('peersCloseFolderFile', 1, ([screen]): [string] => [screenId(screen, 'folder screen')]),
  peersCloseScreen: request('peersCloseScreen', 1, ([screen]): [string] => [screenId(screen)]),
  peersOpenRemoteSession: request('peersOpenRemoteSession', 2, ([peer, session]): [string, string] =>
    [parsePeerKey(peer), arg(session, 'remote session', 256)]),
  peersRemoteTranscript: request('peersRemoteTranscript', 1, ([screen]): [string] => [screenId(screen, 'remote screen')]),
  peersSendRemotePrompt: request('peersSendRemotePrompt', 2, ([screen, text]): [string, string] => {
    if (typeof text !== 'string' || !text.trim() || text.length > 256 * 1024) throw new TypeError('Enter a message to send');
    return [screenId(screen, 'remote screen'), text];
  }),
  peersAnswerRemoteDecision: request('peersAnswerRemoteDecision', 4, ([screen, decision, values, reason]): [string, string, string[], string] => {
    if (!Array.isArray(values) || values.length > 64) throw new TypeError('Invalid answer');
    if (typeof reason !== 'string' || reason.length > 64 * 1024) throw new TypeError('Invalid answer');
    return [screenId(screen, 'remote screen'), arg(decision, 'decision', MAX_KEY), values.map(value => text(value, 'answer', 64 * 1024)), reason];
  }),
  peersForkRemoteSession: request('peersForkRemoteSession', 2, ([peer, session]): [string, string] =>
    [parsePeerKey(peer), arg(session, 'remote session', 256)]),
};
