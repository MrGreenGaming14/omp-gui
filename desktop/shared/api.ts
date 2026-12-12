export type {
  AccountAuth, AccountCredential, AccountLoginPhase, AccountLoginPrompt, AccountLoginState,
  AccountProviderEntry, AccountProviderKey, AccountRemovalKind, AccountSignOutResult,
} from './accounts';
import type {BusySendMode} from './preferences';
import type {MermaidPreview} from './mermaid';
import type {FeatureApi} from './features';
import type {InspectedImage, LocalImageStatus} from './localImage';
import type {NotesCloseAnswer, ProjectNote} from './notes';
import type {SessionLaunchChoices} from './sessionControls';
import type {Tile} from './layout';

export interface HarnessChoice {
  id: string;
  unavailableReason: string | null;
}

export type SessionStartResult =
  | {status: 'started'; session: string}
  | {status: 'canceled'}
  | {status: 'project-repaired'; folder: string};

export interface SessionRow {
  id: string;
  title: string;
  project: string | null;
  delegated?: boolean;
  harness: string | null;
  node: string;
  waiting: boolean;
  working?: boolean;
  done?: boolean;
  bound: boolean;
  updated: number;
}

/** A contiguous range of visible appends relative to one live snapshot. */
export interface TranscriptDelta {
  session: string;
  stream: string;
  from: number;
  to: number;
  id: string;
  role: 'assistant' | 'reasoning';
  text: string;
}

export interface SessionChanges {
  cursor: string;
  resync: boolean;
  changed: readonly string[];
  removed: readonly string[];
  deltas?: readonly TranscriptDelta[];
}

const noStateChanges: readonly string[] = [];
// Native replay suppresses every delta for a session if the batch also
// contains a structural edit. Only those proven text-only IDs can be skipped.
export function sessionStateIds({changed, deltas}: Pick<SessionChanges, 'changed' | 'deltas'>) {
  if (!deltas?.length) return changed;
  if (changed.length === 1) return noStateChanges;
  const textOnly = new Set(deltas.map(delta => delta.session));
  return changed.filter(id => !textOnly.has(id));
}

export interface PendingDecision {
  id: string;
  kind: string;
  title: string;
  body: string;
  options: { value: string; label: string }[];
  multi: boolean;
  fields: string | null;
  /** The exact file a file-tool approval names, when its call is uniquely linked. */
  target: string | null;
  /** What "Allow for this session" would remember: `file`, `target`, `directory: <label>` or `tool`. */
  sessionScope: string | null;
  /** `cancelled` cards are shown settled and reason-only; they cannot be answered. */
  status: 'waiting' | 'cancelled';
  reason: string | null;
}

export interface SentImage {
  key: string | null;
  label: string;
}

export interface PromptFile {
  name: string;
  bytes: Uint8Array;
}

export interface SentFile {
  name: string;
  kind: string;
  bytes: number;
}

export interface TranscriptActivityPreview {
  kind: 'command' | 'edit' | 'write';
  input: string;
  output: string;
  path?: string;
  startedAt?: number;
}

export type FullOutputRef = {callId: string} | {status: 'unavailable'};

export interface TranscriptActivity {
  kind: 'file' | 'search' | 'command' | 'agent' | 'tool' | 'thought';
  label: string;
  status: 'pending' | 'awaiting-approval' | 'running' | 'streaming' | 'done' | 'error' | 'denied' | 'cancelled' | null;
  durationMs: number | null;
  preview?: TranscriptActivityPreview;
  fullOutput?: FullOutputRef;
}

export interface ComposerActivity {
  kind: 'thinking' | 'tool' | 'retry';
  detail?: string;
}

export interface TranscriptTodo {
  id: string;
  text: string;
  state: 'pending' | 'in_progress' | 'done' | 'blocked' | 'cancelled';
  phase?: string;
}

export interface ComposerCommand {
  name: string;
  description?: string;
  aliases?: readonly string[];
}

export interface Transcript {
  stream?: string;
  cwd?: string;
  branch?: string;
  mode?: string;
  model?: string;
  messages: { id: string; role: string; text: string; images?: SentImage[]; files?: SentFile[]; activity?: TranscriptActivity }[];
  status: string;
  working: boolean;
  activeTurn?: string;
  disconnect?: string;
  composerActivity?: ComposerActivity;
  commands?: readonly ComposerCommand[];
  todos?: TranscriptTodo[];
  decisions: PendingDecision[];
}

export const MAX_USER_TILE_TITLE_BYTES = 128;
export const MAX_USER_TILE_SOURCE_BYTES = 65_536;

export interface UserTileInput {
  id: string;
  title: string;
  source: string;
  sessionRead: boolean;
}

export interface UserTileDef extends UserTileInput {
  multiple: boolean;
  granted: boolean;
  revision: string;
}

export interface UnavailableUserTile {
  id: string;
  title: string;
  scriptPath: string;
}

export interface UserTileCatalog {
  revision: string;
  definitions: UserTileDef[];
  unavailable: UnavailableUserTile[];
  notices: string[];
}

export interface TileNode {
  type: string;
  id?: string;
  props?: Record<string, unknown>;
  children?: TileNode[];
}

export interface TileEvent {
  kind: 'press' | 'toggle' | 'change' | 'submit' | 'select' | 'sort' | 'expand';
  id: string;
  value: unknown;
}

export type DeliveryOutcome =
  | {state: 'accepted'}
  | {state: 'withdrawn'}
  | {state: 'rejected' | 'unconfirmed'; message: string};

export type SendOutcome = Exclude<DeliveryOutcome, {state: 'withdrawn'}> | {state: 'queued'; receipt: string; rowId: string};

export interface OmguiApi extends FeatureApi {
  /** Only exposed when running from a source checkout. */
  readonly fastRefresh?: {enabled: boolean; toggle(): Promise<void>};
  listSessions(): Promise<SessionRow[]>;
  /** A null update means the feed is temporarily unavailable. */
  watchSessionChanges(listener: (changes: SessionChanges | null) => void): () => void;
  listSessionPins(): Promise<string[]>;
  setSessionPinned(id: string, pinned: boolean): Promise<void>;
  listProjectPins(): Promise<string[]>;
  setProjectPinned(project: string, pinned: boolean): Promise<void>;
  renameProject(from: string, to: string): Promise<void>;
  deleteProject(project: string): Promise<void>;
  renameSession(id: string, title: string): Promise<void>;
  moveSession(id: string, project: string | null): Promise<void>;
  deleteSession(id: string): Promise<void>;
  transcript(id: string): Promise<Transcript>;
  renderMermaidPreview(source: string): Promise<MermaidPreview>;
  copyFullOutput(id: string, callId: string): Promise<{status: 'copied' | 'unavailable'}>;
  sentImage(id: string, key: string): Promise<Uint8Array | null>;
  harnesses(): Promise<HarnessChoice[]>;
  startSession(harness: string, choices?: SessionLaunchChoices, project?: string): Promise<SessionStartResult>;
  reconnectSession(id: string): Promise<void>;
  send(id: string, text: string, images?: Uint8Array[], mode?: BusySendMode, files?: PromptFile[], turn?: string): Promise<SendOutcome>;
  awaitDelivery(id: string, receipt: string): Promise<DeliveryOutcome>;
  withdrawQueuedMessage(id: string, receipt: string): Promise<void>;
  answer(id: string, decision: string, values: string[], reason: string): Promise<void>;
  interrupt(id: string): Promise<void>;
  backgroundMode(): Promise<boolean>;
  setBackgroundMode(enabled: boolean): Promise<void>;
  quitApp(): Promise<void>;
  loadLayout(): Promise<unknown>;
  saveLayout(state: unknown): Promise<void>;
  authorizeTileWindow(tile: Tile): string | null;
  userTiles(revision: string | null): Promise<UserTileCatalog | null>;
  userTilePreview(source: string, sessionRead: boolean): Promise<TileNode>;
  saveUserTile(definition: UserTileInput): Promise<void>;
  grantUserTile(id: string, allow: boolean): Promise<void>;
  runUserTile(instance: string, session: string | null, event: TileEvent | null, revision: string): Promise<TileNode>;
  probeSessionImage(id: string, destination: string): Promise<LocalImageStatus>;
  readSessionImage(id: string, destination: string): Promise<InspectedImage | null>;
  listNoteProjects(): Promise<string[]>;
  chooseNoteProject(): Promise<string | null>;
  loadProjectNote(project: string): Promise<ProjectNote>;
  saveProjectNote(project: string, revision: string, text: string, shared: boolean): Promise<ProjectNote>;
  onNotesCloseRequested(listener: (id: number) => void): () => void;
  answerNotesClose(id: number, answer: NotesCloseAnswer): Promise<void>;
}

declare global {
  interface Window {
    readonly omgui: OmguiApi;
  }
}
