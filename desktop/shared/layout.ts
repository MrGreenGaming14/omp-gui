// Tile IDs are persisted and cross IPC. Labels, icons and actions belong to the renderer.
export const BUILTIN_TILES = [
  'sidebar', 'chat', 'composer', 'decisions', 'notes', 'files', 'terminal', 'process-manager', 'surfaces', 'diff',
  'jam', 'jam.board', 'jam.graph', 'agents', 'jobs', 'session', 'session-activity', 'btw', 'harnesses', 'tools', 'usage', 'screen.updates',
  'appearance', 'sandbox', 'screen.sessions', 'screen.projects', 'screen.models', 'screen.agents', 'screen.workflows',
  'profiles', 'buttons', 'peers', 'screen.peers', 'remote-shell', 'blank',
] as const;
export type BuiltinTile = (typeof BUILTIN_TILES)[number];

export type UserTileInstance = `user:${string}:${string}`;

export function isUserTileDefinitionId(value: unknown): value is string {
  return typeof value === 'string' && value.length > 0 && value.length <= 64 &&
    !/[^a-z0-9-]/.test(value) && !/^(?:aux|con|nul|prn|com[1-9]|lpt[1-9])$/.test(value);
}

export function parseUserTileInstance(value: unknown): { definitionId: string } | null {
  if (typeof value !== 'string' || value.length > 106 || !value.startsWith('user:')) return null;
  const separator = value.indexOf(':', 5);
  if (separator < 0 || value.length - separator !== 37) return null;
  const definitionId = value.slice(5, separator);
  if (!isUserTileDefinitionId(definitionId) ||
      !/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/.test(value.slice(separator + 1))) {
    return null;
  }
  return { definitionId };
}

// Legacy tile IDs used when decoding Electron layouts or applying profile layouts.
export const LEGACY_TILE_IDS: Readonly<Record<string, BuiltinTile>> = {
  'screen.decisions': 'decisions',
};
export type Tile = BuiltinTile | UserTileInstance;
export type Pane = {type: 'pane'; id: string; tabs: Tile[]; active: Tile};
export type Split = {type: 'split'; id: string; axis: 'row' | 'column'; ratio: number; first: Tree; second: Tree};
export type Tree = Pane | Split;
type Placement = {split: string; beside: string; axis: Split['axis']; ratio: number; after: boolean};
export type HiddenPane = Pane & {placement?: Placement};
export type LayoutState = {root: Tree; focus: string; locked: boolean; maximized: string | null; hidden?: HiddenPane[]};

export const MIN_RATIO = 0.05;
export const MAX_RATIO = 0.95;
export const MAX_LAYOUT_TILES = 64;

export function defaultLayout(): LayoutState {
  return {
    root: {
      type: 'split', id: 'workspace', axis: 'row', ratio: 272 / 1280,
      first: {type: 'pane', id: 'sidebar', tabs: ['sidebar'], active: 'sidebar'},
      second: {type: 'pane', id: 'chat', tabs: ['chat'], active: 'chat'},
    },
    focus: 'chat',
    locked: false,
    maximized: null,
  };
}

export function findNode(node: Tree, id: string): Tree | undefined {
  if (node.id === id) return node;
  if (node.type === 'split') return findNode(node.first, id) ?? findNode(node.second, id);
}

export function adjacentPane(node: Tree, last: boolean): Pane {
  while (node.type === 'split') node = last ? node.second : node.first;
  return node;
}

type RecordValue = Record<string, unknown>;
type ReadContext = {
  repair: boolean;
  ids: Set<string>;
  tiles: Set<Tile>;
  rawPaneIds: Set<string>;
  rawTabCount: number;
  focus: string;
};
type PaneResult<T extends Pane> =
  | {malformed: true}
  | {malformed: false; tree: T | null; hasFocus: boolean};
type TreeResult =
  | {malformed: true}
  | {malformed: false; tree: Tree | null; hasFocus: boolean};

const MAX_RAW_TILE_ID_LENGTH = 256;
const builtinTileSet = new Set<string>(BUILTIN_TILES);

function hasKeys(value: unknown, required: string[], optional?: string): value is RecordValue {
  if (value === null || typeof value !== 'object') return false;
  const proto = Object.getPrototypeOf(value);
  return (proto === Object.prototype || proto === null) &&
    required.every(key => Object.hasOwn(value, key)) &&
    Object.keys(value).every(key => key === optional || required.includes(key));
}

function isId(id: unknown): id is string {
  return typeof id === 'string' && id.length > 0 && id.length <= 64 && !/[^A-Za-z0-9_-]/.test(id);
}

function claimId(id: unknown, ids: Set<string>): id is string {
  if (!isId(id) || ids.has(id)) return false;
  ids.add(id);
  return true;
}

export function isBuiltinTile(tile: unknown): tile is BuiltinTile {
  return typeof tile === 'string' && builtinTileSet.has(tile);
}

export function isTile(tile: unknown): tile is Tile {
  return isBuiltinTile(tile) || parseUserTileInstance(tile) !== null;
}

export function resolveTileId(raw: string): Tile | null {
  const mapped = Object.hasOwn(LEGACY_TILE_IDS, raw) ? LEGACY_TILE_IDS[raw] : raw;
  return isTile(mapped) ? mapped : null;
}

function isAxis(axis: unknown): axis is Split['axis'] {
  return axis === 'row' || axis === 'column';
}

function isRatio(ratio: unknown): ratio is number {
  return typeof ratio === 'number' && ratio >= MIN_RATIO && ratio <= MAX_RATIO;
}

function readPane(value: unknown, ctx: ReadContext, hidden: false): PaneResult<Pane>;
function readPane(value: unknown, ctx: ReadContext, hidden: true): PaneResult<HiddenPane>;
function readPane(value: unknown, ctx: ReadContext, hidden: boolean): PaneResult<HiddenPane> {
  if (!hasKeys(value, ['type', 'id', 'tabs', 'active'], hidden ? 'placement' : undefined)) return {malformed: true};
  const {type, id, tabs, active, placement} = value;
  if (type !== 'pane' || !claimId(id, ctx.ids) || !Array.isArray(tabs) || !tabs.length) return {malformed: true};
  if (ctx.repair) {
    if (ctx.ids.size > MAX_LAYOUT_TILES * 4 || tabs.length > MAX_LAYOUT_TILES * 2 ||
      ctx.rawTabCount + tabs.length > MAX_LAYOUT_TILES * 2) return {malformed: true};
    ctx.rawTabCount += tabs.length;
  } else if (tabs.length > MAX_LAYOUT_TILES - ctx.tiles.size) {
    return {malformed: true};
  }
  if (typeof active !== 'string' || active.length === 0 || active.length > MAX_RAW_TILE_ID_LENGTH) {
    return {malformed: true};
  }
  ctx.rawPaneIds.add(id);

  const validated: Tile[] = [];
  for (const rawTab of tabs) {
    if (ctx.repair) {
      if (typeof rawTab !== 'string' || rawTab.length === 0 || rawTab.length > MAX_RAW_TILE_ID_LENGTH) {
        return {malformed: true};
      }
      const tile = resolveTileId(rawTab);
      if (tile === null || ctx.tiles.has(tile)) continue;
      if (ctx.tiles.size >= MAX_LAYOUT_TILES) return {malformed: true};
      ctx.tiles.add(tile);
      validated.push(tile);
    } else {
      if (!isTile(rawTab) || ctx.tiles.has(rawTab)) return {malformed: true};
      ctx.tiles.add(rawTab);
      validated.push(rawTab);
    }
  }

  let validPlacement: Placement | undefined;
  if (Object.hasOwn(value, 'placement')) {
    if (!hasKeys(placement, ['split', 'beside', 'axis', 'ratio', 'after'])) return {malformed: true};
    const {split, beside, axis, ratio, after} = placement;
    if (!claimId(split, ctx.ids) || !isId(beside) || beside === id || beside === split ||
      !isAxis(axis) || !isRatio(ratio) || typeof after !== 'boolean') return {malformed: true};
    validPlacement = {split, beside, axis, ratio, after};
  }

  const hasFocus = id === ctx.focus;
  if (!validated.length) return {malformed: false, tree: null, hasFocus};

  let selected: Tile | undefined;
  if (ctx.repair) {
    const resolvedActive = resolveTileId(active);
    selected = resolvedActive !== null && validated.includes(resolvedActive) ? resolvedActive : validated[0];
  } else {
    selected = validated.find(tab => tab === active);
    if (!selected) return {malformed: true};
  }

  const pane: HiddenPane = validPlacement
    ? {type, id, tabs: validated, active: selected, placement: validPlacement}
    : {type, id, tabs: validated, active: selected};
  return {malformed: false, tree: pane, hasFocus};
}

function readTree(value: unknown, ctx: ReadContext, depth: number): TreeResult {
  // Every leaf needs a distinct tile, so no valid root-to-leaf path is deeper.
  if (depth >= MAX_LAYOUT_TILES) return {malformed: true};
  if (value !== null && typeof value === 'object' && Object.hasOwn(value, 'type') && (value as RecordValue).type === 'pane') {
    return readPane(value, ctx, false);
  }
  if (!hasKeys(value, ['type', 'id', 'axis', 'ratio', 'first', 'second']) || value.type !== 'split') return {malformed: true};
  const {id, axis, ratio} = value;
  if (!claimId(id, ctx.ids) || !isAxis(axis) || !isRatio(ratio)) return {malformed: true};
  if (ctx.repair && ctx.ids.size > MAX_LAYOUT_TILES * 4) return {malformed: true};
  const first = readTree(value.first, ctx, depth + 1);
  if (first.malformed) return first;
  const second = readTree(value.second, ctx, depth + 1);
  if (second.malformed) return second;
  const hasFocus = first.hasFocus || second.hasFocus;
  if (!first.tree && !second.tree) return {malformed: false, tree: null, hasFocus};
  if (!first.tree) {
    if (first.hasFocus) ctx.focus = adjacentPane(second.tree!, false).id;
    return {malformed: false, tree: second.tree, hasFocus};
  }
  if (!second.tree) {
    if (second.hasFocus) ctx.focus = adjacentPane(first.tree, true).id;
    return {malformed: false, tree: first.tree, hasFocus};
  }
  return {malformed: false, tree: {type: 'split', id, axis, ratio, first: first.tree, second: second.tree}, hasFocus};
}

function readLayout(raw: unknown, repair: boolean): LayoutState | null {
  if (!hasKeys(raw, ['root', 'focus', 'locked', 'maximized'], 'hidden')) return null;
  const {focus, locked, maximized} = raw;
  if (!isId(focus) || typeof locked !== 'boolean' || (maximized !== null && !isId(maximized))) return null;
  const ctx: ReadContext = {
    repair,
    ids: new Set(),
    tiles: new Set(),
    rawPaneIds: new Set(),
    rawTabCount: 0,
    focus,
  };
  const rootResult = readTree(raw.root, ctx, 0);
  if (rootResult.malformed || !rootResult.hasFocus) return null;
  if (maximized !== null && !ctx.rawPaneIds.has(maximized)) return null;
  const root = rootResult.tree;
  if (!root) return null;
  const resolvedMaximized = maximized !== null && findNode(root, maximized)?.type === 'pane' ? maximized : null;
  const state: LayoutState = {root, focus: ctx.focus, locked, maximized: resolvedMaximized};
  if (!Object.hasOwn(raw, 'hidden')) return state;
  if (!Array.isArray(raw.hidden) || raw.hidden.length > MAX_LAYOUT_TILES - (repair ? 0 : ctx.tiles.size)) return null;
  const hidden: HiddenPane[] = [];
  for (const item of raw.hidden) {
    const paneResult = readPane(item, ctx, true);
    if (paneResult.malformed) return null;
    if (paneResult.tree) hidden.push(paneResult.tree);
  }
  return {...state, hidden};
}

/** Validates persisted data without replacing an invalid layout with a default. */
export function parseLayout(raw: unknown): LayoutState | null {
  return readLayout(raw, false);
}

/** Decodes persisted data, aliasing legacy tile IDs and collapsing unknown or duplicate tabs. */
export function decodeLayout(raw: unknown): LayoutState {
  return readLayout(raw, true) ?? defaultLayout();
}
