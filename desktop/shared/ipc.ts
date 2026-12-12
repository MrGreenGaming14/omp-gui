import type {BusySendMode} from './preferences';
import {requestsFor, type Request} from './request';
import type {FeatureApi} from './features';
import {
  MAX_USER_TILE_SOURCE_BYTES, MAX_USER_TILE_TITLE_BYTES,
  type ComposerCommand, type FullOutputRef, type HarnessChoice, type OmguiApi, type PendingDecision, type PromptFile, type SentFile, type SentImage, type SessionChanges, type SessionRow, type TileEvent, type TileNode, type Transcript,
  type TranscriptActivity, type TranscriptActivityPreview, type TranscriptDelta, type UnavailableUserTile, type UserTileCatalog,
  type UserTileDef, type UserTileInput,
} from './api';
import {isTile, isUserTileDefinitionId, parseLayout, parseUserTileInstance, type LayoutState, type Tile} from './layout';
import { MAX_PROMPT_IMAGES, MAX_PROMPT_IMAGE_BYTES } from './promptImages';
import {
  hasPngSignature, MAX_PROMPT_FILES, MAX_PROMPT_FILE_BYTES, validatePromptFileName,
} from './promptFiles';
import {parseSessionLaunchChoices, type SessionLaunchChoices} from './sessionControls';
import {parseSessionId} from './sessionId';
import {DETACHED_GESTURE_ACTIONS} from './detachedGesture';
import {isNoteRevision, parseNoteProject} from './notes';
import {localImagePath} from './localImage';
import {isMermaidPreviewSource} from './mermaid';

const MAX_MESSAGE_LENGTH = 65_536;
const MAX_ANSWER_VALUES = 256;
const MAX_ANSWER_LENGTH = 1_048_576;
const MAX_NODE_ID = '18446744073709551615';
const MAX_USER_TILE_DEFINITIONS = 64;
const MAX_USER_TILE_DEFINITION_JSON = 6 * (MAX_USER_TILE_SOURCE_BYTES + MAX_USER_TILE_TITLE_BYTES) + 4_096;
const MAX_TILE_EVENT_BYTES = 16_384;
const MAX_TILE_NODE_BYTES = 1_048_576;
const MAX_TILE_NODES = 2_000;
const MAX_TILE_NODE_DEPTH = 128;

export const MAX_LAYOUT_BYTES = 65_536;
export const RENDERER_URL_ARG = '--omgui-renderer-url=';
export const SOURCE_RENDERER_ARG = '--omgui-source-renderer';
export const SOURCE_RENDERER_CHANNEL = 'omgui:sourceRenderer';
export const SESSION_CHANGES_CHANNEL = 'omgui:sessionChanges';
export const NOTES_CLOSE_CHANNEL = 'omgui:notesCloseRequested';

export function isNotesCloseId(id: unknown): id is number {
  return typeof id === 'number' && Number.isSafeInteger(id) && id > 0;
}

/** Orders both pushes and initial snapshots, including unavailable states. */
export interface SessionChangesMessage {
  revision: number;
  changes: SessionChanges | null;
}

function parseSentImageKey(value: unknown): string {
  if (typeof value !== 'string' || value.length !== 25 || !/^[A-Za-z0-9]{24}[1-8]$/.test(value)) {
    throw new TypeError('Invalid sent image key');
  }
  return value;
}

function isHarnessId(value: unknown): value is string {
  return typeof value === 'string' && value.length > 0 && value.length <= 64 &&
    !/[^A-Za-z0-9_-]/.test(value);
}

function parseHarnessId(value: unknown): string {
  if (!isHarnessId(value)) throw new TypeError('Invalid harness ID');
  return value;
}

function parsePromptImages(value: unknown): Uint8Array[] {
  if (!Array.isArray(value) || value.length > MAX_PROMPT_IMAGES) {
    throw new TypeError(`Invalid prompt images: expected an array of at most ${MAX_PROMPT_IMAGES} PNG images`);
  }
  let totalBytes = 0;
  for (const image of value) {
    if (!(image instanceof Uint8Array) || !ArrayBuffer.isView(image) || !hasPngSignature(image)) {
      throw new TypeError('Invalid prompt image: expected PNG bytes');
    }
    totalBytes += image.byteLength;
    if (totalBytes > MAX_PROMPT_IMAGE_BYTES) {
      throw new TypeError(`Invalid prompt images: total size exceeds ${MAX_PROMPT_IMAGE_BYTES} bytes`);
    }
  }
  return value;
}

function parsePromptFiles(value: unknown): PromptFile[] {
  if (!Array.isArray(value) || value.length > MAX_PROMPT_FILES) {
    throw new TypeError(`Invalid prompt files: expected an array of at most ${MAX_PROMPT_FILES} files`);
  }
  let totalBytes = 0;
  const parsed: PromptFile[] = [];
  for (const entry of value) {
    if (!hasExactKeys(entry, ['name', 'bytes'])) {
      throw new TypeError('Invalid prompt file: expected { name, bytes }');
    }
    const { name, bytes } = entry;
    const nameError = typeof name === 'string' ? validatePromptFileName(name) : 'Attached file name must be a string.';
    if (nameError) throw new TypeError(`Invalid prompt file name: ${nameError}`);
    if (!(bytes instanceof Uint8Array) || !ArrayBuffer.isView(bytes)) {
      throw new TypeError('Invalid prompt file: expected Uint8Array bytes');
    }
    if (hasPngSignature(bytes)) throw new TypeError('Send PNG attachments as images');
    totalBytes += bytes.byteLength;
    if (totalBytes > MAX_PROMPT_FILE_BYTES) {
      throw new TypeError(`Invalid prompt files: total size exceeds ${MAX_PROMPT_FILE_BYTES} bytes`);
    }
    parsed.push({ name: name as string, bytes });
  }
  return parsed;
}

export function parseSend(args: readonly unknown[]): [string, string, Uint8Array[]?, BusySendMode?, PromptFile[]?, string?] {
  if (args.length < 2 || args.length > 6) throw new TypeError('send expects 2 to 6 arguments');
  const [id, text, images, mode, files, turn] = args;
  if (mode !== undefined && mode !== 'queue' && mode !== 'steer') throw new TypeError('Invalid busy send mode');
  if (turn !== undefined && (mode !== 'steer' || !isNodeId(turn))) throw new TypeError('Invalid steer turn ID');
  const session = parseSessionId(id);
  const attachments = images === undefined ? undefined : parsePromptImages(images);
  const attachedFiles = files === undefined ? undefined : parsePromptFiles(files);
  if (typeof text !== 'string' || text.length > MAX_MESSAGE_LENGTH || text.includes('\0') ||
      (!attachments?.length && !attachedFiles?.length && !/\S/.test(text))) {
    throw new TypeError(`Invalid message: expected text of at most ${MAX_MESSAGE_LENGTH} characters without NUL, with nonblank text or at least one attachment`);
  }
  if (turn !== undefined) return [session, text, attachments, mode, attachedFiles, turn];
  if (attachedFiles !== undefined) return [session, text, attachments, mode, attachedFiles];
  if (mode !== undefined) return [session, text, attachments, mode];
  return attachments === undefined ? [session, text] : [session, text, attachments];
}

function isNodeId(value: unknown): value is string {
  return typeof value === 'string' && value.length > 0 && value.length <= MAX_NODE_ID.length &&
    !/[^0-9]/.test(value) && value[0] !== '0' &&
    (value.length < MAX_NODE_ID.length || value <= MAX_NODE_ID);
}

function parseFullOutputId(value: unknown): [sessionId: string, callId: string] {
  if (typeof value !== 'string' || value.length > 149) throw new TypeError('Invalid full output reference');
  const colon = value.indexOf(':');
  if (colon < 1 || !isNodeId(value.slice(colon + 1))) throw new TypeError('Invalid full output reference');
  return [parseSessionId(value.slice(0, colon)), value];
}

export function parseFullOutputRef(value: unknown): FullOutputRef {
  if (typeof value !== 'object' || value === null || Array.isArray(value)) throw new TypeError('Invalid full output reference');
  const {callId, status} = value as Record<string, unknown>;
  if (status === 'unavailable' && callId === undefined) return {status};
  if (status === undefined) return {callId: parseFullOutputId(callId)[1]};
  throw new TypeError('Invalid full output reference');
}

function parseAnswer([id, decision, values, reason]: readonly unknown[]): [string, string, string[], string] {
  if (!isNodeId(decision)) throw new TypeError('Invalid decision ID');
  if (!Array.isArray(values) || values.length > MAX_ANSWER_VALUES ||
      typeof reason !== 'string' || reason.length > MAX_ANSWER_LENGTH || reason.includes('\0')) {
    throw new TypeError('Invalid decision answer');
  }
  let totalLength = reason.length;
  for (const value of values) {
    if (typeof value !== 'string' || value.length > MAX_ANSWER_LENGTH - totalLength || value.includes('\0')) {
      throw new TypeError('Invalid decision answer');
    }
    totalLength += value.length;
  }
  return [parseSessionId(id), decision, values, reason];
}

function requireLayout(value: unknown): LayoutState {
  const layout = parseLayout(value);
  if (!layout) throw new TypeError('Invalid desktop layout');
  return layout;
}

export function parseStoredLayout(bytes: Uint8Array): LayoutState | null {
  if (bytes.length > MAX_LAYOUT_BYTES) return null;
  try {
    return parseLayout(JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(bytes)));
  } catch {
    return null;
  }
}

function parseTile(value: unknown): Tile {
  if (isTile(value)) return value;
  throw new TypeError('Invalid desktop tile');
}

function hasExactKeys(value: unknown, keys: readonly string[]): value is Record<string, unknown> {
  if (value === null || typeof value !== 'object') return false;
  const proto: unknown = Object.getPrototypeOf(value);
  return (proto === Object.prototype || proto === null) &&
    Reflect.ownKeys(value).length === keys.length && keys.every(key => Object.hasOwn(value, key));
}

function fitsUtf8(value: string, maxBytes: number): boolean {
  return value.length <= maxBytes && (value.length <= maxBytes / 3 ||
    !/[^\x00-\x7f]/.test(value) || new TextEncoder().encode(value).length <= maxBytes);
}

function parseUserTileId(value: unknown): string {
  if (!isUserTileDefinitionId(value)) throw new TypeError('Invalid user tile definition ID');
  return value;
}

function isUserTileSource(value: unknown): value is string {
  return typeof value === 'string' && fitsUtf8(value, MAX_USER_TILE_SOURCE_BYTES) &&
    /\S/.test(value) && !/[\uD800-\uDFFF]/u.test(value);
}

function parseUserTilePreview([source, sessionRead]: readonly unknown[]): [string, boolean] {
  if (!isUserTileSource(source) || typeof sessionRead !== 'boolean') throw new TypeError('Invalid user tile preview');
  return [source, sessionRead];
}

function isCatalogRevision(value: unknown): value is string {
  return typeof value === 'string' && value.length > 0 && value.length <= 20 && !/[^0-9]/.test(value);
}

function isDefinitionRevision(value: unknown): value is string {
  return typeof value === 'string' && value.length === 64 && !/[^0-9a-f]/.test(value);
}

function parseUserTileTitle(title: unknown): string {
  if (typeof title !== 'string' || title.length > MAX_USER_TILE_TITLE_BYTES || /[\uD800-\uDFFF]/u.test(title)) {
    throw new TypeError('Invalid user tile definition');
  }
  const trimmed = title.trim();
  if (!trimmed || !fitsUtf8(trimmed, MAX_USER_TILE_TITLE_BYTES)) throw new TypeError('Invalid user tile definition');
  return trimmed;
}

function parseUserTileInput(value: Record<string, unknown>): UserTileInput {
  const { id, title, source, sessionRead } = value;
  if (!isUserTileSource(source) || typeof sessionRead !== 'boolean') {
    throw new TypeError('Invalid user tile definition');
  }
  return { id: parseUserTileId(id), title: parseUserTileTitle(title), source, sessionRead };
}

function parseSaveUserTile(value: unknown): UserTileInput {
  if (!hasExactKeys(value, ['id', 'title', 'source', 'sessionRead'])) {
    throw new TypeError('Invalid user tile definition');
  }
  return parseUserTileInput(value);
}

function parseGrantUserTile([id, allow]: readonly unknown[]): [string, boolean] {
  if (typeof allow !== 'boolean') throw new TypeError('Invalid user tile permission');
  return [parseUserTileId(id), allow];
}

function isEventText(value: unknown): value is string {
  return typeof value === 'string' && value.length <= MAX_TILE_EVENT_BYTES && !/[\uD800-\uDFFF]/u.test(value);
}

function isTileEventValue(kind: unknown, value: unknown): kind is TileEvent['kind'] {
  switch (kind) {
    case 'press': return value === null;
    case 'toggle': return typeof value === 'boolean';
    case 'change': return isEventText(value) || (typeof value === 'number' && Number.isFinite(value));
    case 'submit':
    case 'select': return isEventText(value);
    case 'sort': return hasExactKeys(value, ['column', 'desc']) && isEventText(value.column) && typeof value.desc === 'boolean';
    case 'expand': return hasExactKeys(value, ['id', 'open']) && isEventText(value.id) && typeof value.open === 'boolean';
    default: return false;
  }
}

export function fitsTileEventBudget(event: TileEvent): boolean {
  return (typeof event.value !== 'string' || event.value.length <= MAX_TILE_EVENT_BYTES) &&
    fitsUtf8(JSON.stringify(event), MAX_TILE_EVENT_BYTES);
}

function parseTileEvent(event: unknown): TileEvent | null {
  if (event === null) return null;
  if (hasExactKeys(event, ['kind', 'id', 'value'])) {
    const { kind, id, value } = event;
    if (isEventText(id) && isTileEventValue(kind, value)) {
      const parsed = { kind, id, value };
      if (fitsTileEventBudget(parsed)) return parsed;
    }
  }
  throw new TypeError('Invalid user tile event');
}

function parseRunUserTile([instance, session, event, revision]: readonly unknown[]): [string, string | null, TileEvent | null, string] {
  if (typeof instance !== 'string' || !parseUserTileInstance(instance)) throw new TypeError('Invalid user tile instance');
  if (!isDefinitionRevision(revision)) throw new TypeError('Invalid user tile revision');
  return [instance, session === null ? null : parseSessionId(session), parseTileEvent(event), revision];
}

function parseSaveProjectNote([project, revision, text, shared]: readonly unknown[]): [string, string, string, boolean] {
  if (!isNoteRevision(revision) || typeof text !== 'string' || /[\uD800-\uDFFF]/u.test(text) || typeof shared !== 'boolean') {
    throw new TypeError('Invalid project note edit');
  }
  return [parseNoteProject(project), revision, text, shared];
}

function parseSessionImage([id, destination]: readonly unknown[]): [string, string] {
  if (typeof destination !== 'string') throw new TypeError('Invalid local image reference');
  const path = localImagePath(destination, process.platform === 'win32');
  if (path === 'unsupported' || path === 'disallowed') throw new TypeError('Invalid local image reference');
  return [parseSessionId(id), destination];
}

function parseDeliveryReceipt([id, receipt]: readonly unknown[]): [string, string] {
  if (typeof receipt !== 'string' || !/^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$/.test(receipt)) {
    throw new TypeError('Invalid delivery receipt');
  }
  return [parseSessionId(id), receipt];
}

// Sync calls and event handshakes are never exposed by the async method binder.
type BridgeChannels = 'toggleFastRefresh' | 'sessionChangesSnapshot' | 'detachedGesture' | 'notesCloseReady' | 'authorizeTileWindow';
export type AsyncApi = Omit<OmguiApi, 'fastRefresh' | 'watchSessionChanges' | 'onNotesCloseRequested' | 'authorizeTileWindow'>;
type CoreApi = Omit<AsyncApi, keyof FeatureApi>;
const request = requestsFor<CoreApi & Record<BridgeChannels, unknown>>();

export const requests = {
  listSessions: request('listSessions', 0, () => []),
  listSessionPins: request('listSessionPins', 0, () => []),
  setSessionPinned: request('setSessionPinned', 2, ([id, pinned]) => {
    if (typeof pinned !== 'boolean') throw new TypeError('Invalid session pin state');
    return [parseSessionId(id), pinned];
  }),
  listProjectPins: request('listProjectPins', 0, () => []),
  setProjectPinned: request('setProjectPinned', 2, ([project, pinned]) => {
    if (typeof pinned !== 'boolean') throw new TypeError('Invalid project pin state');
    return [parseNoteProject(project), pinned];
  }),
  renameProject: request('renameProject', 2, ([from, to]) => [parseNoteProject(from), parseNoteProject(to)]),
  deleteProject: request('deleteProject', 1, ([project]) => [parseNoteProject(project)]),
  renameSession: request('renameSession', 2, ([id, value]) => {
    const title = typeof value === 'string' ? value.trim() : '';
    if (!title || /[\p{Cc}\uD800-\uDFFF]/u.test(title) || !fitsUtf8(title, 4096)) {
      throw new TypeError('Invalid session title');
    }
    return [parseSessionId(id), title];
  }),
  moveSession: request('moveSession', 2, ([id, project]) =>
    [parseSessionId(id), project === null ? null : parseNoteProject(project)]),
  deleteSession: request('deleteSession', 1, ([id]) => [parseSessionId(id)]),
  transcript: request('transcript', 1, ([id]) => [parseSessionId(id)]),
  renderMermaidPreview: request('renderMermaidPreview', 1, ([source]) => {
    if (typeof source !== 'string' || !isMermaidPreviewSource(source)) throw new TypeError('Invalid Mermaid preview source');
    return [source];
  }),
  copyFullOutput: request('copyFullOutput', 2, ([id, value]) => {
    const [scope, callId] = parseFullOutputId(value);
    if (scope !== parseSessionId(id)) throw new TypeError('Full output reference belongs to a different session');
    return [scope, callId];
  }),
  sentImage: request('sentImage', 2, ([id, key]) => [parseSessionId(id), parseSentImageKey(key)]),
  harnesses: request('harnesses', 0, () => []),
  startSession: {channel: 'omgui:startSession', parse(args: readonly unknown[]): [string, SessionLaunchChoices?, string?] {
    if (args.length < 1 || args.length > 3) throw new TypeError('startSession expects a harness, optional launch choices and optional project');
    const harness = parseHarnessId(args[0]);
    const choices = args[1] === undefined ? undefined : parseSessionLaunchChoices(args[1]);
    if (args[2] !== undefined) return [harness, choices, parseNoteProject(args[2])];
    return choices === undefined ? [harness] : [harness, choices];
  }},
  reconnectSession: request('reconnectSession', 1, ([id]) => [parseSessionId(id)]),
  send: { channel: 'omgui:send', parse: parseSend },
  awaitDelivery: request('awaitDelivery', 2, parseDeliveryReceipt),
  withdrawQueuedMessage: request('withdrawQueuedMessage', 2, parseDeliveryReceipt),
  interrupt: request('interrupt', 1, ([id]) => [parseSessionId(id)]),
  answer: request('answer', 4, parseAnswer),
  backgroundMode: request('backgroundMode', 0, () => []),
  setBackgroundMode: request('setBackgroundMode', 1, ([enabled]) => {
    if (typeof enabled !== 'boolean') throw new TypeError('Invalid background mode');
    return [enabled];
  }),
  quitApp: request('quitApp', 0, () => []),
  loadLayout: request('loadLayout', 0, () => []),
  saveLayout: request('saveLayout', 1, ([layout]) => [requireLayout(layout)]),
  userTiles: request('userTiles', 1, ([revision]) => {
    if (revision !== null && !isCatalogRevision(revision)) throw new TypeError('Invalid user tile catalog revision');
    return [revision];
  }),
  userTilePreview: request('userTilePreview', 2, parseUserTilePreview),
  saveUserTile: request('saveUserTile', 1, ([definition]) => [parseSaveUserTile(definition)]),
  grantUserTile: request('grantUserTile', 2, parseGrantUserTile),
  runUserTile: request('runUserTile', 4, parseRunUserTile),
  probeSessionImage: request('probeSessionImage', 2, parseSessionImage),
  readSessionImage: request('readSessionImage', 2, parseSessionImage),
  listNoteProjects: request('listNoteProjects', 0, () => []),
  chooseNoteProject: request('chooseNoteProject', 0, () => []),
  loadProjectNote: request('loadProjectNote', 1, ([project]) => [parseNoteProject(project)]),
  saveProjectNote: request('saveProjectNote', 4, parseSaveProjectNote),
  answerNotesClose: request('answerNotesClose', 2, ([id, answer]) => {
    if (!isNotesCloseId(id) || (answer !== 'prompt' && answer !== 'allow' && answer !== 'cancel')) {
      throw new TypeError('Invalid notes close answer');
    }
    return [id, answer];
  }),
} satisfies {[K in keyof CoreApi]: Request<Parameters<CoreApi[K]>, K>};

export const bridgeRequests = {
  toggleFastRefresh: request('toggleFastRefresh', 0, () => []),
  sessionChangesSnapshot: request('sessionChangesSnapshot', 0, () => []),
  authorizeTileWindow: request('authorizeTileWindow', 1, ([tile]) => [parseTile(tile)]),
  detachedGesture: request('detachedGesture', 1, ([action]) => {
    if (typeof action !== 'string' || !DETACHED_GESTURE_ACTIONS.has(action)) {
      throw new TypeError('Invalid detached gesture action');
    }
    return [action];
  }),
  notesCloseReady: request('notesCloseReady', 1, ([ready]) => {
    if (typeof ready !== 'boolean') throw new TypeError('Invalid notes close readiness');
    return [ready];
  }),
} satisfies {[K in BridgeChannels]: Request<unknown[], K>};

export function assertRendererSender(
  senderIsMainFrame: boolean,
  senderURL: string | undefined,
  expectedURL: string,
): void {
  if (!senderIsMainFrame || senderURL !== expectedURL) {
    throw new Error('Unauthorized desktop IPC sender');
  }
}

interface TileWindowRequest {
  url: string;
  frameName: string;
  features: string;
  disposition: string;
  postBody?: unknown;
}

// Electron's public handler has neither the opener frame nor a gesture flag.
// Require a short-lived, single-use name issued after authenticating both in IPC.
export function tileWindowPolicy() {
  let grant: { tile: Tile; frameName: string; until: number } | undefined;
  return {
    authorize(tile: Tile, nonce: string, now: number): string {
      const frameName = `omgui-tile-${tile}-${nonce}`;
      grant = { tile, frameName, until: now + 1_000 };
      return frameName;
    },
    take({ url, frameName, features, disposition, postBody }: TileWindowRequest, now: number): Tile | null {
      const pending = grant;
      grant = undefined;
      return pending && now < pending.until && frameName === pending.frameName &&
        url === 'about:blank' && features === '' && postBody == null &&
        (disposition === 'foreground-tab' || disposition === 'new-window')
        ? pending.tile
        : null;
    },
  };
}

function parseUserTileDefinition(value: unknown): UserTileDef {
  if (value === null || typeof value !== 'object' || Array.isArray(value)) {
    throw new TypeError('Invalid native user tile definition');
  }
  const definition = value as Record<string, unknown>;
  const { multiple, granted, revision } = definition;
  if (typeof multiple !== 'boolean' || typeof granted !== 'boolean' || !isDefinitionRevision(revision)) {
    throw new TypeError('Invalid native user tile definition');
  }
  return { ...parseUserTileInput(definition), multiple, granted, revision };
}

function parseUnavailableUserTile(value: unknown): UnavailableUserTile {
  const invalid = 'Invalid unavailable user tile';
  if (!hasExactKeys(value, ['id', 'title', 'scriptPath'])) throw new TypeError(invalid);
  const {id, title, scriptPath} = value;
  const prefix = 'scripts/';
  if (typeof scriptPath !== 'string' || !fitsUtf8(scriptPath, prefix.length + 1_024) ||
      !scriptPath.startsWith(prefix) || !/\.rhai$/i.test(scriptPath) || /[<>:\\|?*"\p{Cc}\p{Cs}]/u.test(scriptPath) ||
      scriptPath.slice(prefix.length).split('/').some(part => !part || /[. ]$/.test(part))) throw new TypeError(invalid);
  return {id: parseUserTileId(id), title: parseUserTileTitle(title), scriptPath};
}

export function parseUserTiles(json: string): UserTileCatalog {
  const invalid = () => new TypeError('Invalid native user tile catalog');
  if (json.length > MAX_USER_TILE_DEFINITIONS * (MAX_USER_TILE_DEFINITION_JSON + 6_200)) throw invalid();
  const catalog: unknown = JSON.parse(json);
  if (!hasExactKeys(catalog, ['revision', 'definitions', 'unavailable', 'notices'])) throw invalid();
  const { revision, definitions, unavailable, notices } = catalog;
  if (!isCatalogRevision(revision) || !Array.isArray(definitions) || !Array.isArray(unavailable) ||
      definitions.length + unavailable.length > MAX_USER_TILE_DEFINITIONS ||
      !Array.isArray(notices) || notices.length > MAX_USER_TILE_DEFINITIONS ||
      !notices.every(notice => typeof notice === 'string' && fitsUtf8(notice, 1_024))) throw invalid();
  return {revision, definitions: definitions.map(parseUserTileDefinition), unavailable: unavailable.map(parseUnavailableUserTile), notices};
}

export function parseUserTileReview(json: string): UserTileDef {
  if (json.length > MAX_USER_TILE_DEFINITION_JSON) throw new TypeError('Invalid native user tile review');
  return parseUserTileDefinition(JSON.parse(json));
}

export function parseTileNode(json: string): TileNode {
  if (!fitsUtf8(json, MAX_TILE_NODE_BYTES)) throw new TypeError('Invalid user tile view');
  const root: unknown = JSON.parse(json);
  let count = 0;
  function check(node: unknown, depth: number): node is TileNode {
    if (++count > MAX_TILE_NODES || depth > MAX_TILE_NODE_DEPTH ||
        node === null || typeof node !== 'object' || Array.isArray(node)) return false;
    const { type, id, props, children } = node as Record<string, unknown>;
    if (typeof type !== 'string' || !type || (id !== undefined && typeof id !== 'string') ||
        (props !== undefined && (props === null || typeof props !== 'object' || Array.isArray(props)))) return false;
    for (const key in node) {
      if (key !== 'type' && key !== 'id' && key !== 'props' && key !== 'children') return false;
    }
    return children === undefined || (Array.isArray(children) &&
      children.length <= MAX_TILE_NODES - count && children.every(child => check(child, depth + 1)));
  }
  if (!check(root, 0)) throw new TypeError('Invalid user tile view');
  return root;
}

function parseStream(value: unknown): string {
  if (typeof value !== 'string' || !value || value.length > 128) throw new TypeError('Invalid transcript stream');
  return value;
}

function parseDelta(value: unknown): TranscriptDelta {
  if (!hasExactKeys(value, ['session', 'stream', 'from', 'to', 'id', 'role', 'text'])) {
    throw new TypeError('Invalid transcript delta');
  }
  const {session, stream, from, to, id, role, text} = value;
  if (typeof from !== 'number' || !Number.isSafeInteger(from) || from < 0 ||
      typeof to !== 'number' || !Number.isSafeInteger(to) || to <= from || !isNodeId(id) ||
      (role !== 'assistant' && role !== 'reasoning') || typeof text !== 'string') {
    throw new TypeError('Invalid transcript delta');
  }
  return {session: parseSessionId(session), stream: parseStream(stream), from, to, id, role, text};
}

export function parseSessionChanges(value: unknown): SessionChanges {
  const keys = ['cursor', 'resync', 'changed', 'removed'];
  if (!hasExactKeys(value, keys) && !hasExactKeys(value, [...keys, 'deltas'])) {
    throw new TypeError('Invalid session changes');
  }
  const {cursor, resync, changed, removed, deltas} = value;
  if (typeof cursor !== 'string' || !cursor || cursor.length > 128 || typeof resync !== 'boolean' ||
      !Array.isArray(changed) || !Array.isArray(removed)) {
    throw new TypeError('Invalid session changes');
  }
  const batch: SessionChanges = {cursor, resync, changed: changed.map(parseSessionId), removed: removed.map(parseSessionId)};
  if (deltas !== undefined) {
    if (resync || !Array.isArray(deltas)) throw new TypeError('Invalid session changes');
    batch.deltas = deltas.map(parseDelta);
    if (batch.deltas.some(delta => !batch.changed.includes(delta.session) || batch.removed.includes(delta.session))) {
      throw new TypeError('Invalid transcript delta session');
    }
  }
  return batch;
}

export function parseSessionRows(json: string): SessionRow[] {
  const rows: unknown = JSON.parse(json);
  if (!Array.isArray(rows)) throw new TypeError('Expected a session row array');

  return rows.map((row: unknown, index) => {
    if (typeof row !== 'object' || row === null || Array.isArray(row)) {
      throw new TypeError(`Invalid session row at index ${index}`);
    }

    const { id, title, project, delegated, harness, node, waiting, working, bound, updated, seq } = row as Record<string, unknown>;
    if (
      typeof id !== 'string' ||
      typeof title !== 'string' ||
      (project !== null && typeof project !== 'string') ||
      typeof delegated !== 'boolean' ||
      (harness !== null && typeof harness !== 'string') ||
      typeof node !== 'string' ||
      typeof waiting !== 'boolean' ||
      typeof working !== 'boolean' ||
      typeof bound !== 'boolean' ||
      typeof updated !== 'number' || !Number.isInteger(updated) ||
      typeof seq !== 'number' || !Number.isInteger(seq) || seq < 0
    ) {
      throw new TypeError(`Invalid session row at index ${index}`);
    }

    return { id, title, project, delegated, harness, node, waiting, working, bound, updated };
  });
}

export function parseHarnesses(json: string): HarnessChoice[] {
  const choices: unknown = JSON.parse(json);
  if (!Array.isArray(choices) || !choices.every(row => row && isHarnessId(row.id)
    && (row.unavailableReason === null || typeof row.unavailableReason === 'string'))) {
    throw new TypeError('Invalid harness list');
  }
  return choices;
}

function parsePendingDecision(value: unknown, index: number): PendingDecision {
  if (typeof value !== 'object' || value === null || Array.isArray(value)) {
    throw new TypeError(`Invalid pending decision at index ${index}`);
  }
  const { id, kind, title, body, options, multi, fields, target, sessionScope, status, reason } = value as Record<string, unknown>;
  if (!isNodeId(id) || typeof kind !== 'string' || typeof title !== 'string' ||
      typeof body !== 'string' || !Array.isArray(options) || typeof multi !== 'boolean' ||
      (fields !== null && typeof fields !== 'string') ||
      // Older peers and other projections omit these; they only add detail to a waiting card.
      (target !== undefined && target !== null && typeof target !== 'string') ||
      (sessionScope !== undefined && sessionScope !== null && typeof sessionScope !== 'string') ||
      (status !== undefined && status !== 'waiting' && status !== 'cancelled') ||
      (reason !== undefined && reason !== null && typeof reason !== 'string')) {
    throw new TypeError(`Invalid pending decision at index ${index}`);
  }
  return {
    id, kind, title, body, multi, fields,
    target: typeof target === 'string' ? target : null,
    sessionScope: typeof sessionScope === 'string' ? sessionScope : null,
    status: status === 'cancelled' ? 'cancelled' : 'waiting',
    reason: typeof reason === 'string' ? reason : null,
    options: options.map((option: unknown) => {
      if (typeof option !== 'object' || option === null || Array.isArray(option) ||
          !('value' in option) || typeof option.value !== 'string' ||
          !('label' in option) || typeof option.label !== 'string') {
        throw new TypeError(`Invalid option for pending decision at index ${index}`);
      }
      return { value: option.value, label: option.label };
    }),
  };
}

function parseSentImages(value: unknown): SentImage[] {
  if (!Array.isArray(value)) throw new TypeError('Invalid transcript images');
  return value.map((image: unknown) => {
    if (typeof image !== 'object' || image === null || Array.isArray(image)) {
      throw new TypeError('Invalid transcript image');
    }
    const { key, label } = image as Record<string, unknown>;
    if (typeof label !== 'string' || !/^Image [0-9]{1,10}$/.test(label)) {
      throw new TypeError('Invalid transcript image label');
    }
    return { key: key === null ? null : parseSentImageKey(key), label };
  });
}

function parseSentFiles(value: unknown): SentFile[] {
  if (!Array.isArray(value) || value.length > MAX_PROMPT_FILES) {
    throw new TypeError('Invalid transcript files');
  }
  return value.map((file: unknown) => {
    if (typeof file !== 'object' || file === null || Array.isArray(file)) {
      throw new TypeError('Invalid transcript file');
    }
    const { name, kind, bytes } = file as Record<string, unknown>;
    if (typeof name !== 'string' || validatePromptFileName(name) !== undefined ||
        typeof kind !== 'string' || !kind || kind.length > 128 ||
        typeof bytes !== 'number' || !Number.isSafeInteger(bytes) || bytes < 0 || bytes > MAX_PROMPT_FILE_BYTES) {
      throw new TypeError('Invalid transcript file');
    }
    return { name, kind, bytes };
  });
}

function parseTranscriptActivityPreview(value: unknown): TranscriptActivityPreview {
  if (typeof value !== 'object' || value === null || Array.isArray(value)) {
    throw new TypeError('Invalid transcript activity preview');
  }
  const {kind, input, output, path, startedAt} = value as Record<string, unknown>;
  if ((kind !== 'command' && kind !== 'edit' && kind !== 'write') ||
      typeof input !== 'string' || typeof output !== 'string' ||
      (path !== undefined && typeof path !== 'string') ||
      (startedAt !== undefined && (typeof startedAt !== 'number' || !Number.isSafeInteger(startedAt) || startedAt < 0))) {
    throw new TypeError('Invalid transcript activity preview');
  }
  return {kind, input, output, ...(path === undefined ? {} : {path}), ...(startedAt === undefined ? {} : {startedAt})};
}

function parseTranscriptActivity(value: unknown): TranscriptActivity {
  if (typeof value !== 'object' || value === null || Array.isArray(value)) {
    throw new TypeError('Invalid transcript activity');
  }
  const {kind, label, status, durationMs, preview, fullOutput} = value as Record<string, unknown>;
  if ((kind !== 'file' && kind !== 'search' && kind !== 'command' && kind !== 'agent' && kind !== 'tool' && kind !== 'thought') ||
      typeof label !== 'string' ||
      (status !== null && status !== 'pending' && status !== 'awaiting-approval' && status !== 'running' &&
        status !== 'streaming' && status !== 'done' && status !== 'error' && status !== 'denied' && status !== 'cancelled') ||
      (durationMs !== null && (typeof durationMs !== 'number' || !Number.isSafeInteger(durationMs) || durationMs < 0))) {
    throw new TypeError('Invalid transcript activity');
  }
  return {kind, label, status, durationMs,
    ...(preview === undefined ? {} : {preview: parseTranscriptActivityPreview(preview)}),
    ...(fullOutput === undefined ? {} : {fullOutput: parseFullOutputRef(fullOutput)}),
  };
}

function parseTranscriptTodos(value: unknown): NonNullable<Transcript['todos']> {
  if (!Array.isArray(value)) throw new TypeError('Invalid transcript todos');
  return value.map((todo: unknown) => {
    if (typeof todo !== 'object' || todo === null || Array.isArray(todo)) {
      throw new TypeError('Invalid transcript todo');
    }
    const {id, text, state, phase} = todo as Record<string, unknown>;
    if (typeof id !== 'string' || typeof text !== 'string' ||
        (state !== 'pending' && state !== 'in_progress' && state !== 'done' && state !== 'blocked' && state !== 'cancelled') ||
        (phase !== undefined && typeof phase !== 'string')) {
      throw new TypeError('Invalid transcript todo');
    }
    return {id, text, state, ...(phase === undefined ? {} : {phase})};
  });
}

function parseComposerCommands(value: unknown): readonly ComposerCommand[] {
  if (!Array.isArray(value)) throw new TypeError('Invalid transcript commands');
  return value.map((command: unknown) => {
    if (typeof command !== 'object' || command === null || Array.isArray(command)) {
      throw new TypeError('Invalid transcript command');
    }
    const {name, description, aliases} = command as Record<string, unknown>;
    if (typeof name !== 'string' || (description !== undefined && typeof description !== 'string') ||
        (aliases !== undefined && (!Array.isArray(aliases) || !aliases.every(alias => typeof alias === 'string')))) {
      throw new TypeError('Invalid transcript command');
    }
    return {name, ...(description === undefined ? {} : {description}), ...(aliases === undefined ? {} : {aliases})};
  });
}

export function parseTranscriptMessages(messages: unknown): Transcript['messages'] {
  if (!Array.isArray(messages)) throw new TypeError('Invalid transcript messages');
  return messages.map((message: unknown, index) => {
    if (typeof message !== 'object' || message === null || Array.isArray(message)) {
      throw new TypeError(`Invalid transcript message at index ${index}`);
    }
    const { id, role, text, images, files, activity } = message as Record<string, unknown>;
    if (typeof id !== 'string' || typeof role !== 'string' || typeof text !== 'string') {
      throw new TypeError(`Invalid transcript message at index ${index}`);
    }
    const projected: Transcript['messages'][number] = {id, role, text};
    if (images !== undefined) projected.images = parseSentImages(images);
    if (files !== undefined) projected.files = parseSentFiles(files);
    if (activity !== undefined) projected.activity = parseTranscriptActivity(activity);
    return projected;
  });
}

export function parseTranscript(json: string): Transcript {
  const transcript: unknown = JSON.parse(json);
  if (typeof transcript !== 'object' || transcript === null || Array.isArray(transcript)) {
    throw new TypeError('Invalid transcript');
  }
  const { messages, status, working, decisions, cwd, mode, model, activeTurn, composerActivity, disconnect, commands, todos, stream } = transcript as Record<string, unknown>;
  if (!Array.isArray(messages) || typeof status !== 'string' || typeof working !== 'boolean' || !Array.isArray(decisions)) {
    throw new TypeError('Invalid transcript');
  }
  if (activeTurn !== undefined && !isNodeId(activeTurn)) throw new TypeError('Invalid transcript active turn ID');
  if (disconnect !== undefined && (typeof disconnect !== 'string' || !disconnect.trim())) {
    throw new TypeError('Invalid session disconnect reason');
  }
  let activity: Transcript['composerActivity'];
  if (composerActivity !== undefined) {
    if (typeof composerActivity !== 'object' || composerActivity === null || Array.isArray(composerActivity)) {
      throw new TypeError('Invalid composer activity');
    }
    const {kind, detail} = composerActivity as Record<string, unknown>;
    if ((kind !== 'thinking' && kind !== 'tool' && kind !== 'retry') ||
        (detail !== undefined && typeof detail !== 'string')) {
      throw new TypeError('Invalid composer activity');
    }
    activity = {kind, detail};
  }

  return {
    ...(stream !== undefined && {stream: parseStream(stream)}),
    ...(typeof cwd === 'string' && cwd ? {cwd} : {}),
    ...(typeof mode === 'string' && mode ? {mode} : {}),
    ...(typeof model === 'string' && model ? {model} : {}),
    messages: parseTranscriptMessages(messages),
    status,
    working,
    ...(activeTurn !== undefined && {activeTurn}),
    ...(disconnect !== undefined && {disconnect}),
    ...(activity && {composerActivity: activity}),
    ...(commands !== undefined && {commands: parseComposerCommands(commands)}),
    ...(todos !== undefined && {todos: parseTranscriptTodos(todos)}),
    decisions: decisions.map(parsePendingDecision),
  };
}
