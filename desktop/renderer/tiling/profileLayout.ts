import {
  adjacentPane, decodeLayout, findNode, LEGACY_TILE_IDS, MAX_RATIO, MIN_RATIO, parseUserTileInstance, resolveTileId,
  type LayoutState, type Pane, type Tile, type Tree,
} from '../../shared/layout';
import type {ProfileHiddenStack, ProfileLayout, ProfileLayoutTile} from '../../shared/profiles';
import type {LayoutSnapshot} from './model';

type RecordValue = Record<string, unknown>;

const PROFILE_USER_TAB = /^tile\.([a-z0-9-]+)(?:#[1-9][0-9]*)?$/;
const PROFILE_BAR_TAB = /^bar\.[a-z0-9-]+$/;
const PROFILE_TAB_IDS: ReadonlyMap<Tile, string> = new Map(
  Object.entries(LEGACY_TILE_IDS).map(([legacy, tile]) => [tile, legacy] as const),
);

/**
 * Maps a tab ID from an `omgui-settings::app` profile layout to an Electron tile: legacy
 * IDs through `LEGACY_TILE_IDS`, scripted tiles (`tile.<id>`, `tile.<id>#<n>`) to a new
 * user tile instance, and tile-placed button bars (`bar.<id>`) to the Buttons tile.
 */
export function profileTabToTile(tab: string, newInstanceId: () => string = () => crypto.randomUUID()): Tile | null {
  const user = PROFILE_USER_TAB.exec(tab);
  if (user) return resolveTileId(`user:${user[1]}:${newInstanceId()}`);
  if (PROFILE_BAR_TAB.test(tab)) return 'buttons';
  return resolveTileId(tab);
}

function profileRatio(ratio: number): number {
  return Number.isFinite(ratio) ? Math.min(MAX_RATIO, Math.max(MIN_RATIO, ratio)) : 0.5;
}

/**
 * Converts a profile layout into an Electron layout. Tabs Electron does not know are
 * dropped, detached windows open as tabs in the focused pane, and hidden stacks keep
 * their restore position beside the pane that holds their anchor tab.
 */
export function profileLayoutToElectronLayout(
  layout: ProfileLayout,
  newInstanceId: () => string = () => crypto.randomUUID(),
): LayoutState {
  let panes = 0;
  let splits = 0;
  const paneByTab = new Map<string, string>();
  const paneRecords = new Map<string, {tabs: string[]}>();
  let firstPane: string | undefined;
  let chatPane: string | undefined;

  function stack(rawTabs: readonly string[], active: number): {id: string; tabs: string[]; active: string} {
    const id = `pane-${++panes}`;
    const tabs: string[] = [];
    let selected: string | undefined;
    rawTabs.forEach((raw, index) => {
      const tile = profileTabToTile(raw, newInstanceId);
      if (!tile) return;
      tabs.push(tile);
      if (index === active) selected = tile;
    });
    // An all-unknown stack keeps a placeholder so decoding collapses it like any empty pane.
    if (!tabs.length) tabs.push('unknown');
    return {id, tabs, active: selected ?? tabs[0]};
  }

  function convert(node: ProfileLayoutTile): RecordValue {
    if ('split' in node) {
      return {
        type: 'split', id: `split-${++splits}`, axis: node.split, ratio: profileRatio(node.ratio),
        first: convert(node.a), second: convert(node.b),
      };
    }
    const pane = stack(node.tabs, node.active);
    firstPane ??= pane.id;
    if (pane.tabs.includes('chat')) chatPane ??= pane.id;
    for (const raw of node.tabs) if (!paneByTab.has(raw)) paneByTab.set(raw, pane.id);
    const record = {type: 'pane', ...pane};
    paneRecords.set(pane.id, record);
    return record;
  }

  const root = convert(layout.main);
  const focus = chatPane ?? firstPane!;
  const hidden: RecordValue[] = layout.hidden.map(entry => {
    const pane = stack(entry.tabs, entry.active);
    const beside = paneByTab.get(entry.beside);
    return beside
      ? {type: 'pane', ...pane, placement: {
        split: `split-${++splits}`, beside, axis: entry.axis, ratio: profileRatio(entry.ratio), after: entry.after,
      }}
      : {type: 'pane', ...pane};
  });
  const focused = paneRecords.get(focus)!;
  for (const window of layout.windows) {
    const tile = profileTabToTile(window.tab, newInstanceId);
    if (tile) focused.tabs.push(tile);
  }
  return decodeLayout({root, focus, locked: false, maximized: null, hidden});
}

/**
 * Converts an Electron layout into the stored profile format: legacy IDs are
 * restored and user tile instances become `tile.<id>` tabs.
 */
export function electronLayoutToProfileLayout(state: LayoutState): ProfileLayout {
  const instances = new Map<string, number>();
  const tabs = new Map<Tile, string>();
  function tab(tile: Tile): string {
    let mapped = tabs.get(tile);
    if (mapped) return mapped;
    const user = parseUserTileInstance(tile);
    if (user) {
      const n = (instances.get(user.definitionId) ?? 0) + 1;
      instances.set(user.definitionId, n);
      mapped = n === 1 ? `tile.${user.definitionId}` : `tile.${user.definitionId}#${n}`;
    } else {
      mapped = PROFILE_TAB_IDS.get(tile) ?? tile;
    }
    tabs.set(tile, mapped);
    return mapped;
  }
  function stack(pane: Pane): {tabs: string[]; active: number} {
    return {tabs: pane.tabs.map(tab), active: Math.max(0, pane.tabs.indexOf(pane.active))};
  }
  function convert(node: Tree): ProfileLayoutTile {
    if (node.type === 'pane') return stack(node);
    return {split: node.axis, ratio: profileRatio(node.ratio), a: convert(node.first), b: convert(node.second)};
  }

  const main = convert(state.root);
  const fallback = findNode(state.root, state.focus) ?? state.root;
  const hidden: ProfileHiddenStack[] = (state.hidden ?? []).map(pane => {
    const anchor = (pane.placement && findNode(state.root, pane.placement.beside)) || fallback;
    const first = adjacentPane(anchor, false);
    const last = adjacentPane(anchor, true);
    return {
      ...stack(pane),
      beside: tab(first.active),
      besideEnd: first === last ? null : tab(last.active),
      axis: pane.placement?.axis ?? 'row',
      after: pane.placement?.after ?? true,
      ratio: profileRatio(pane.placement?.ratio ?? 0.5),
    };
  });
  return {main, hidden, windows: []};
}

/**
 * The layout to store when leaving a profile. An untouched layout returns nothing, so a
 * switch never rewrites unsupported detached windows or tabs this app does not know.
 */
export function profileLayoutForSave(snapshot: LayoutSnapshot | undefined): ProfileLayout | undefined {
  return snapshot?.dirty ? electronLayoutToProfileLayout(snapshot.layout) : undefined;
}
