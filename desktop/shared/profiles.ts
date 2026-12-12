import {requestsFor} from './request';
import {exactRecord as hasExactKeys, fitsUtf8, record, utf8Text} from './validation';

export type ProfilePlace = 'topbar' | 'composer' | 'tile';
export type ProfileOrigin = 'local' | 'imported';

export interface ProfileButton {
  id: string;
  label: string;
  icon: string | null;
  tooltip: string | null;
  keys: string | null;
  iconOnly: boolean;
  steps: string[];
  script: string | null;
  file: string | null;
}

export interface ProfileBar {
  id: string;
  place: ProfilePlace;
  buttons: string[];
}

export type ProfileLayoutTile =
  | {split: 'row' | 'column'; ratio: number; a: ProfileLayoutTile; b: ProfileLayoutTile}
  | {tabs: string[]; active: number};

export interface ProfileHiddenStack {
  tabs: string[];
  active: number;
  beside: string;
  besideEnd: string | null;
  axis: 'row' | 'column';
  after: boolean;
  ratio: number;
}

export interface ProfileWindowTab {
  tab: string;
  width: number;
  height: number;
}

export interface ProfileLayout {
  main: ProfileLayoutTile;
  hidden: ProfileHiddenStack[];
  windows: ProfileWindowTab[];
}

export interface ProfileSummary {
  slug: string;
  name: string;
  isActive: boolean;
}

export interface ActiveProfile {
  slug: string;
  name: string;
  origin: ProfileOrigin;
  layout: ProfileLayout;
  bars: ProfileBar[];
  buttons: ProfileButton[];
}

export interface ProfilesSnapshot {
  activeSlug: string;
  profiles: ProfileSummary[];
  active: ActiveProfile | null;
  activeError: string | null;
  notices: string[];
}

export interface CreateProfileInput {
  name: string;
  sourceSlug: string;
  chatFirstPreview: boolean;
  layout?: ProfileLayout;
}

export interface ProfileCreateResult {
  createdSlug: string;
  snapshot: ProfilesSnapshot;
}

export interface SaveButtonInput {
  previousId: string | null;
  button: ProfileButton;
  bars: string[];
}

export type BarEditInput =
  | {kind: 'add' | 'move'; id: string; place: ProfilePlace}
  | {kind: 'remove'; id: string};

export interface ProfileExportResult {
  path: string;
  warnings: string[];
}

export interface ProfileImportResult {
  slug: string;
  warnings: string[];
  snapshot: ProfilesSnapshot;
}

/** One action the native script compiler collected, in run order. */
export type ButtonAction =
  | {kind: 'command' | 'prompt' | 'insert' | 'shell' | 'open' | 'close' | 'focus' | 'theme' | 'profile' | 'notify' | 'copy'; value: string}
  | {kind: 'set'; key: string; value: string};

/** Imported buttons may only invoke the Diff command. Check the exact retained
 * action, not the renderer destination (which can have other aliases). */
export function importedPolicyViolation(action: ButtonAction): string | null {
  let command: string;
  switch (action.kind) {
    case 'command': command = action.value; break;
    case 'open': command = `tab.${action.value}`; break;
    case 'theme': command = `theme.${action.value}`; break;
    case 'profile': command = `profile.${action.value}`; break;
    default: return null;
  }
  return command === 'tab.diff' ? null : `Command \`${command}\` is not allowed for imported profiles.`;
}

export function isShellStep(action: ButtonAction): boolean {
  return action.kind === 'shell' && !!action.value.trim();
}

/** The read-only values a Rhai button may inspect. Everything here is untrusted for authorization. */
export interface ProfileButtonContext {
  session: string | null;
  busy: boolean;
  project: string | null;
  cwd: string;
  profile: string;
  theme: string;
  tiles: string[];
  draft: string;
}

/** A compiled button run: the native compiler decides the actions and the trusted shell folder. */
export interface PreparedButton {
  id: string;
  origin: ProfileOrigin;
  actions: ButtonAction[];
  shellCwd: string | null;
}

export interface ProfilesApi {
  profilesSnapshot(): Promise<ProfilesSnapshot>;
  profilesSwitch(slug: string): Promise<ProfilesSnapshot>;
  profilesCreate(input: CreateProfileInput): Promise<ProfileCreateResult>;
  profilesRename(slug: string, name: string): Promise<ProfilesSnapshot>;
  profilesDelete(slug: string): Promise<ProfilesSnapshot>;
  profilesSaveLayout(layout: ProfileLayout): Promise<ProfilesSnapshot>;
  profilesExport(slug: string): Promise<ProfileExportResult | null>;
  profilesImport(): Promise<ProfileImportResult | null>;
  profilesOpenFolder(): Promise<void>;
  profilesSaveButton(input: SaveButtonInput): Promise<ProfilesSnapshot>;
  profilesDeleteButton(id: string): Promise<ProfilesSnapshot>;
  profilesSaveBar(input: BarEditInput): Promise<ProfilesSnapshot>;
  profilesPrepareButton(slug: string, id: string, context: ProfileButtonContext): Promise<PreparedButton>;
  profilesConfirmButton(planId: string): Promise<PreparedButton>;
  profilesRunButtonShell(planId: string, index: number): Promise<string | null>;
  profilesFinishButton(planId: string): Promise<void>;
}

const RESERVED_SLUGS = new Set([
  'con', 'prn', 'aux', 'nul',
  'com1', 'com2', 'com3', 'com4', 'com5', 'com6', 'com7', 'com8', 'com9',
  'lpt1', 'lpt2', 'lpt3', 'lpt4', 'lpt5', 'lpt6', 'lpt7', 'lpt8', 'lpt9',
]);

const MAX_CONTROL_ID = 128;
const MAX_NAME_BYTES = 256;
const MAX_TOOLTIP_BYTES = 512;
const MAX_STEPS = 64;
const MAX_STEP_BYTES = 4096;
const MAX_SCRIPT_BYTES = 64 * 1024;
const MAX_LAYOUT_DEPTH = 64;
const MAX_LAYOUT_TILES = 64;
const MAX_ACTIONS = 64;
const MAX_ACTION_BYTES = 64 * 1024;
const MAX_PLAN_PATH_BYTES = 4096;
const MAX_CONTEXT_TEXT_BYTES = 512;
const MAX_CONTEXT_SESSION_BYTES = 256;
const MAX_DRAFT_BYTES = 256 * 1024;
const MAX_CONTEXT_TILES = 64;
const PLAN_ID_RE = /^[A-Za-z0-9._:-]{1,128}$/;
const BUTTON_ACTION_KINDS: Readonly<Record<string, true>> = {
  command: true, prompt: true, insert: true, shell: true, open: true, close: true,
  focus: true, theme: true, profile: true, notify: true, copy: true,
};
const request = requestsFor<ProfilesApi>();

export function isValidControlId(value: unknown): value is string {
  return typeof value === 'string' && value.length > 0 && value.length <= MAX_CONTROL_ID &&
    !/[^a-z0-9-]/.test(value);
}

export function isValidProfileSlug(value: unknown): value is string {
  return isValidControlId(value) && !RESERVED_SLUGS.has(value);
}

export function parseProfileSlug(value: unknown): string {
  if (!isValidProfileSlug(value)) throw new TypeError('Invalid profile slug');
  return value;
}

/** Plan IDs are opaque; the host only checks their shape and its own lease table. */
export function parsePlanId(value: unknown): string {
  if (typeof value !== 'string' || !PLAN_ID_RE.test(value)) throw new TypeError('Invalid button run ID');
  return value;
}

function parseControlId(value: unknown, kind: string): string {
  if (!isValidControlId(value)) throw new TypeError(`Invalid ${kind} ID`);
  return value;
}

function parseSingleLineText(value: unknown, maxBytes: number, label: string): string {
  if (typeof value !== 'string' || /[\p{Cc}\uD800-\uDFFF]/u.test(value) || !fitsUtf8(value, maxBytes)) {
    throw new TypeError(`Invalid ${label}`);
  }
  return value;
}

function parseProfileName(value: unknown): string {
  const text = parseSingleLineText(value, MAX_NAME_BYTES, 'profile name').trim();
  if (!text) throw new TypeError('Profile name must not be empty');
  return text;
}

// Names stored by other tools are shown as-is; only type and size are checked.
function parseStoredText(value: unknown, maxBytes: number, label: string): string {
  if (typeof value !== 'string' || !fitsUtf8(value, maxBytes)) throw new TypeError(`Invalid ${label}`);
  return value;
}

function parseStoredName(value: unknown): string {
  return parseStoredText(value, MAX_NAME_BYTES * 4, 'profile name');
}

function parseOptionalSingleLine(value: unknown, maxBytes: number, label: string): string | null {
  if (value === null) return null;
  const trimmed = parseSingleLineText(value, maxBytes, label).trim();
  return trimmed || null;
}

function parsePlace(value: unknown): ProfilePlace {
  if (value === 'topbar' || value === 'composer' || value === 'tile') return value;
  throw new TypeError('Invalid bar placement');
}

function parseAxis(value: unknown): 'row' | 'column' {
  if (value === 'row' || value === 'column') return value;
  throw new TypeError('Invalid layout axis');
}

// Stored ratios can exceed the drag limits, so finite ratios are clamped.
function parseRatio(value: unknown): number {
  if (typeof value !== 'number' || !Number.isFinite(value) || value <= 0 || value >= 1) {
    throw new TypeError('Invalid layout ratio');
  }
  return Math.min(0.95, Math.max(0.05, value));
}

function parseTabList(value: unknown): string[] {
  if (!Array.isArray(value) || value.length === 0 || value.length > MAX_LAYOUT_TILES) {
    throw new TypeError('Invalid layout tabs');
  }
  return value.map(item => {
    const tab = parseSingleLineText(item, MAX_NAME_BYTES, 'layout tab').trim();
    if (!tab) throw new TypeError('Invalid layout tab');
    return tab;
  });
}

function parseLayoutTile(value: unknown, depth: number, counter: {count: number}): ProfileLayoutTile {
  if (depth >= MAX_LAYOUT_DEPTH) throw new TypeError('Layout is too deeply nested');
  const obj = record(value, 'layout node');
  if (Object.hasOwn(obj, 'split')) {
    const {split, ratio, a, b} = hasExactKeys(obj, ['split', 'ratio', 'a', 'b'], 'Invalid layout split');
    return {
      split: parseAxis(split),
      ratio: parseRatio(ratio),
      a: parseLayoutTile(a, depth + 1, counter),
      b: parseLayoutTile(b, depth + 1, counter),
    };
  }
  const {tabs, active} = hasExactKeys(obj, ['tabs', 'active'], 'Invalid layout pane');
  const parsedTabs = parseTabList(tabs);
  counter.count += parsedTabs.length;
  if (counter.count > MAX_LAYOUT_TILES) throw new TypeError('Layout has too many tiles');
  if (typeof active !== 'number' || !Number.isInteger(active) || active < 0 || active >= parsedTabs.length) {
    throw new TypeError('Invalid layout active tab index');
  }
  return {tabs: parsedTabs, active};
}

export function parseProfileLayout(value: unknown): ProfileLayout {
  const {main, hidden, windows} = hasExactKeys(value, ['main', 'hidden', 'windows'], 'Invalid profile layout');
  const counter = {count: 0};
  const parsedMain = parseLayoutTile(main, 0, counter);
  if (!Array.isArray(hidden) || hidden.length > MAX_LAYOUT_TILES) throw new TypeError('Invalid hidden layout');
  const parsedHidden: ProfileHiddenStack[] = hidden.map(item => {
    const entry = hasExactKeys(item, ['tabs', 'active', 'beside', 'besideEnd', 'axis', 'after', 'ratio'], 'Invalid hidden stack');
    const tabs = parseTabList(entry.tabs);
    counter.count += tabs.length;
    if (counter.count > MAX_LAYOUT_TILES) throw new TypeError('Layout has too many tiles');
    if (typeof entry.active !== 'number' || !Number.isInteger(entry.active) || entry.active < 0 || entry.active >= tabs.length) {
      throw new TypeError('Invalid hidden stack active tab');
    }
    const beside = parseSingleLineText(entry.beside, MAX_NAME_BYTES, 'hidden anchor').trim();
    if (!beside) throw new TypeError('Invalid hidden anchor');
    const besideEnd = entry.besideEnd === null
      ? null
      : parseSingleLineText(entry.besideEnd, MAX_NAME_BYTES, 'hidden anchor end').trim() || null;
    if (typeof entry.after !== 'boolean') throw new TypeError('Invalid hidden stack placement');
    return {
      tabs,
      active: entry.active,
      beside,
      besideEnd,
      axis: parseAxis(entry.axis),
      after: entry.after,
      ratio: parseRatio(entry.ratio),
    };
  });
  if (!Array.isArray(windows) || windows.length > MAX_LAYOUT_TILES) throw new TypeError('Invalid detached windows');
  const parsedWindows: ProfileWindowTab[] = windows.map(item => {
    const entry = hasExactKeys(item, ['tab', 'width', 'height'], 'Invalid detached window');
    const tab = parseSingleLineText(entry.tab, MAX_NAME_BYTES, 'window tab').trim();
    if (!tab || typeof entry.width !== 'number' || !Number.isFinite(entry.width) || entry.width <= 0 ||
        typeof entry.height !== 'number' || !Number.isFinite(entry.height) || entry.height <= 0) {
      throw new TypeError('Invalid detached window');
    }
    return {tab, width: entry.width, height: entry.height};
  });
  return {main: parsedMain, hidden: parsedHidden, windows: parsedWindows};
}

/** `stored` buttons come from the profile file, whose labels and steps Rust does not validate. */
function parseButton(value: unknown, stored: boolean): ProfileButton {
  const raw = hasExactKeys(
    value,
    ['id', 'label', 'icon', 'tooltip', 'keys', 'iconOnly', 'steps', 'script', 'file'],
    'Invalid profile button',
  );
  const id = parseControlId(raw.id, 'button');
  const label = stored
    ? parseStoredText(raw.label, MAX_NAME_BYTES * 4, 'button label').trim() || id
    : parseProfileName(raw.label);
  const icon = parseOptionalSingleLine(raw.icon, MAX_CONTROL_ID, 'button icon');
  const tooltip = parseOptionalSingleLine(raw.tooltip, MAX_TOOLTIP_BYTES, 'button tooltip');
  const keys = parseOptionalSingleLine(raw.keys, MAX_CONTROL_ID, 'button shortcut');
  if (typeof raw.iconOnly !== 'boolean') throw new TypeError('Invalid button iconOnly flag');
  if (!Array.isArray(raw.steps) || raw.steps.length > MAX_STEPS) throw new TypeError('Invalid button steps');
  const steps = stored
    ? raw.steps.map(item => parseStoredText(item, MAX_STEP_BYTES, 'button step'))
    : raw.steps.map(item => {
      const step = parseSingleLineText(item, MAX_STEP_BYTES, 'button step').trim();
      if (!step) throw new TypeError('Button steps must not be empty');
      return step;
    });
  let script: string | null = null;
  if (raw.script !== null) {
    const text = utf8Text(raw.script, MAX_SCRIPT_BYTES, 'button script');
    script = text.trim() ? text : null;
  }
  const file = parseOptionalSingleLine(raw.file, MAX_TOOLTIP_BYTES, 'button script file');
  const modes = Number(steps.length > 0) + Number(script !== null) + Number(file !== null);
  if (!stored && modes !== 1) {
    throw new TypeError('Button must set exactly one of steps, script, or file');
  }
  return {id, label, icon, tooltip, keys, iconOnly: raw.iconOnly, steps, script, file};
}

function parseCreateProfileInput(value: unknown): CreateProfileInput {
  const obj = hasExactKeys(value, ['name', 'sourceSlug', 'chatFirstPreview'], 'Invalid create profile input', 'layout');
  if (typeof obj.chatFirstPreview !== 'boolean') throw new TypeError('Invalid chat-first preview flag');
  const result: CreateProfileInput = {
    name: parseProfileName(obj.name),
    sourceSlug: parseProfileSlug(obj.sourceSlug),
    chatFirstPreview: obj.chatFirstPreview,
  };
  if (obj.layout !== undefined) result.layout = parseProfileLayout(obj.layout);
  return result;
}

function parseSaveButtonInput(value: unknown): SaveButtonInput {
  const {previousId, button, bars} = hasExactKeys(value, ['previousId', 'button', 'bars'], 'Invalid button edit');
  if (!Array.isArray(bars) || bars.length > 64) throw new TypeError('Invalid bar membership');
  return {
    previousId: previousId === null ? null : parseControlId(previousId, 'button'),
    button: parseButton(button, false),
    bars: bars.map(bar => parseControlId(bar, 'bar')),
  };
}

function parseBarEditInput(value: unknown): BarEditInput {
  const obj = record(value, 'bar edit');
  if (obj.kind === 'remove') {
    const {id} = hasExactKeys(obj, ['kind', 'id'], 'Invalid bar removal');
    return {kind: 'remove', id: parseControlId(id, 'bar')};
  }
  if (obj.kind === 'add' || obj.kind === 'move') {
    const {kind, id, place} = hasExactKeys(obj, ['kind', 'id', 'place'], 'Invalid bar edit');
    return {kind: kind as 'add' | 'move', id: parseControlId(id, 'bar'), place: parsePlace(place)};
  }
  throw new TypeError('Invalid bar edit');
}

export function parseProfilesSnapshot(raw: unknown): ProfilesSnapshot {
  const obj = hasExactKeys(raw, ['activeSlug', 'profiles', 'active', 'activeError', 'notices'], 'Invalid profiles snapshot');
  const activeSlug = parseProfileSlug(obj.activeSlug);
  if (!Array.isArray(obj.profiles)) throw new TypeError('Invalid profiles list');
  const profiles: ProfileSummary[] = obj.profiles.map(item => {
    const row = hasExactKeys(item, ['slug', 'name', 'isActive'], 'Invalid profile row');
    if (typeof row.isActive !== 'boolean') throw new TypeError('Invalid profile active flag');
    return {
      slug: parseProfileSlug(row.slug),
      name: parseStoredName(row.name),
      isActive: row.isActive,
    };
  });
  let active: ActiveProfile | null = null;
  if (obj.active !== null) {
    const a = hasExactKeys(
      obj.active,
      ['slug', 'name', 'origin', 'layout', 'bars', 'buttons'],
      'Invalid active profile',
    );
    if ((a.origin !== 'local' && a.origin !== 'imported') || !Array.isArray(a.bars) || !Array.isArray(a.buttons)) {
      throw new TypeError('Invalid active profile');
    }
    active = {
      slug: parseProfileSlug(a.slug),
      name: parseStoredName(a.name),
      origin: a.origin,
      layout: parseProfileLayout(a.layout),
      bars: a.bars.map(bar => {
        const b = hasExactKeys(bar, ['id', 'place', 'buttons'], 'Invalid profile bar');
        if (!Array.isArray(b.buttons)) throw new TypeError('Invalid bar buttons');
        return {
          id: parseControlId(b.id, 'bar'),
          place: parsePlace(b.place),
          buttons: b.buttons.map(btn => parseControlId(btn, 'button')),
        };
      }),
      buttons: a.buttons.map(button => parseButton(button, true)),
    };
  }
  if (obj.activeError !== null && typeof obj.activeError !== 'string') throw new TypeError('Invalid active error');
  if (!Array.isArray(obj.notices) || !obj.notices.every(n => typeof n === 'string')) throw new TypeError('Invalid profile notices');
  return {
    activeSlug,
    profiles,
    active,
    activeError: obj.activeError,
    notices: obj.notices,
  };
}

export function parseProfileCreateResult(raw: unknown): ProfileCreateResult {
  const obj = hasExactKeys(raw, ['createdSlug', 'snapshot'], 'Invalid create profile result');
  return {createdSlug: parseProfileSlug(obj.createdSlug), snapshot: parseProfilesSnapshot(obj.snapshot)};
}

export function parseProfileExportResult(raw: unknown): ProfileExportResult {
  const obj = hasExactKeys(raw, ['path', 'warnings'], 'Invalid export profile result');
  if (typeof obj.path !== 'string' || !Array.isArray(obj.warnings) || !obj.warnings.every(w => typeof w === 'string')) {
    throw new TypeError('Invalid export profile result');
  }
  return {path: obj.path, warnings: obj.warnings};
}

export function parseProfileImportResult(raw: unknown): ProfileImportResult {
  const obj = hasExactKeys(raw, ['slug', 'warnings', 'snapshot'], 'Invalid import profile result');
  if (!Array.isArray(obj.warnings) || !obj.warnings.every(w => typeof w === 'string')) {
    throw new TypeError('Invalid import profile result');
  }
  return {
    slug: parseProfileSlug(obj.slug),
    warnings: obj.warnings,
    snapshot: parseProfilesSnapshot(obj.snapshot),
  };
}

export function parseProfileButtonContext(value: unknown): ProfileButtonContext {
  const obj = hasExactKeys(
    value,
    ['session', 'busy', 'project', 'cwd', 'profile', 'theme', 'tiles', 'draft'],
    'Invalid button context',
  );
  if (obj.busy !== true && obj.busy !== false) throw new TypeError('Invalid button context');
  const session = obj.session === null
    ? null
    : parseSingleLineText(obj.session, MAX_CONTEXT_SESSION_BYTES, 'button context session');
  const project = obj.project === null
    ? null
    : parseSingleLineText(obj.project, MAX_CONTEXT_TEXT_BYTES, 'button context project');
  const theme = parseSingleLineText(obj.theme, MAX_CONTEXT_TEXT_BYTES, 'button context theme');
  if (!Array.isArray(obj.tiles) || obj.tiles.length > MAX_CONTEXT_TILES) {
    throw new TypeError('Invalid button context tiles');
  }
  const tiles = obj.tiles.map(tile => parseSingleLineText(tile, MAX_CONTEXT_TEXT_BYTES, 'button context tile'));
  const draft = utf8Text(obj.draft, MAX_DRAFT_BYTES, 'button context draft');
  return {
    session,
    busy: obj.busy,
    project,
    cwd: parseSingleLineText(obj.cwd, MAX_PLAN_PATH_BYTES, 'button context folder'),
    profile: parseProfileSlug(obj.profile),
    theme,
    tiles,
    draft,
  };
}

function parseButtonAction(value: unknown, index: number): ButtonAction {
  const kind = record(value, 'button action').kind;
  if (kind === 'set') {
    const {key, value: text} = hasExactKeys(value, ['kind', 'key', 'value'], 'Invalid button action');
    return {
      kind: 'set',
      key: utf8Text(key, MAX_ACTION_BYTES, `button action ${index}`),
      value: utf8Text(text, MAX_ACTION_BYTES, `button action ${index}`),
    };
  }
  if (typeof kind !== 'string' || !Object.hasOwn(BUTTON_ACTION_KINDS, kind)) throw new TypeError('Invalid button action');
  const {value: text} = hasExactKeys(value, ['kind', 'value'], 'Invalid button action');
  return {
    kind: kind as Exclude<ButtonAction['kind'], 'set'>,
    value: utf8Text(text, MAX_ACTION_BYTES, `button action ${index}`),
  };
}

export function parsePreparedButton(raw: unknown): PreparedButton {
  const obj = hasExactKeys(raw, ['id', 'origin', 'actions', 'shellCwd'], 'Invalid prepared button');
  if (obj.origin !== 'local' && obj.origin !== 'imported') throw new TypeError('Invalid prepared button');
  if (!Array.isArray(obj.actions) || obj.actions.length > MAX_ACTIONS) {
    throw new TypeError('Invalid prepared button actions');
  }
  const shellCwd = obj.shellCwd === null
    ? null
    : (() => {
      const cwd = parseSingleLineText(obj.shellCwd, MAX_PLAN_PATH_BYTES, 'button shell folder');
      if (!cwd) throw new TypeError('Invalid button shell folder');
      return cwd;
    })();
  return {
    id: parsePlanId(obj.id),
    origin: obj.origin,
    actions: obj.actions.map(parseButtonAction),
    shellCwd,
  };
}

function parseActionIndex(value: unknown): number {
  if (typeof value !== 'number' || !Number.isInteger(value) || value < 0 || value >= MAX_ACTIONS) {
    throw new TypeError('Invalid button action index');
  }
  return value;
}

export const profilesRequests = {
  profilesSnapshot: request('profilesSnapshot', 0, (): [] => []),
  profilesSwitch: request('profilesSwitch', 1, ([slug]): [string] => [parseProfileSlug(slug)]),
  profilesCreate: request('profilesCreate', 1, ([input]): [CreateProfileInput] => [parseCreateProfileInput(input)]),
  profilesRename: request('profilesRename', 2, ([slug, name]): [string, string] => [parseProfileSlug(slug), parseProfileName(name)]),
  profilesDelete: request('profilesDelete', 1, ([slug]): [string] => [parseProfileSlug(slug)]),
  profilesSaveLayout: request('profilesSaveLayout', 1, ([layout]): [ProfileLayout] => [parseProfileLayout(layout)]),
  profilesExport: request('profilesExport', 1, ([slug]): [string] => [parseProfileSlug(slug)]),
  profilesImport: request('profilesImport', 0, (): [] => []),
  profilesOpenFolder: request('profilesOpenFolder', 0, (): [] => []),
  profilesSaveButton: request('profilesSaveButton', 1, ([input]): [SaveButtonInput] => [parseSaveButtonInput(input)]),
  profilesDeleteButton: request('profilesDeleteButton', 1, ([id]): [string] => [parseControlId(id, 'button')]),
  profilesSaveBar: request('profilesSaveBar', 1, ([input]): [BarEditInput] => [parseBarEditInput(input)]),
  profilesPrepareButton: request('profilesPrepareButton', 3, ([slug, id, context]): [string, string, ProfileButtonContext] => [
    parseProfileSlug(slug), parseControlId(id, 'button'), parseProfileButtonContext(context),
  ]),
  profilesConfirmButton: request('profilesConfirmButton', 1, ([planId]): [string] => [parsePlanId(planId)]),
  profilesRunButtonShell: request('profilesRunButtonShell', 2, ([planId, index]): [string, number] => [
    parsePlanId(planId), parseActionIndex(index),
  ]),
  profilesFinishButton: request('profilesFinishButton', 1, ([planId]): [string] => [parsePlanId(planId)]),
};
