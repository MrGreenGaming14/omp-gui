import {
  adjacentPane, defaultLayout, findNode, MAX_LAYOUT_TILES, MAX_RATIO, MIN_RATIO,
  type HiddenPane, type LayoutState, type Pane, type Split, type Tile, type Tree,
} from '../../shared/layout';

export type LayoutAction =
  | {type: 'focus' | 'maximize' | 'hide' | 'restore'; pane: string}
  | {type: 'select' | 'replace'; pane: string; tile: Tile}
  | {type: 'open'; pane?: string; tile: Tile}
  | {type: 'close'; tile: Tile}
  | {type: 'swap'; pane: string; target: string}
  | {type: 'move'; tile: Tile; pane: string; zone: 'center' | 'left' | 'right' | 'top' | 'bottom'; before?: Tile}
  | {type: 'resize'; split: string; ratio: number}
  | {type: 'lock'}
  | {type: 'reset'};

export type LayoutSnapshot = {layout: LayoutState; dirty: boolean};

// Selection preserves the tab array. Skip unchanged subtrees when distinguishing
// navigation from edits, even for actions (open, drop) that can do either.
function sameStructure(a: Tree, b: Tree): boolean {
  if (a === b) return true;
  if (a.id !== b.id) return false;
  if (a.type === 'pane') return b.type === 'pane' && a.tabs === b.tabs;
  return b.type === 'split' && a.axis === b.axis && a.ratio === b.ratio &&
    sameStructure(a.first, b.first) && sameStructure(a.second, b.second);
}

export function updateLayout(current: LayoutSnapshot, action: LayoutAction): LayoutSnapshot {
  const previous = current.layout;
  const layout = reducer(previous, action);
  if (layout === previous) return current;
  const dirty = current.dirty || previous.hidden !== layout.hidden || !sameStructure(previous.root, layout.root);
  return {layout, dirty};
}

function findTile(node: Tree, tile: Tile): Pane | undefined {
  if (node.type === 'pane') return node.tabs.includes(tile) ? node : undefined;
  return findTile(node.first, tile) ?? findTile(node.second, tile);
}

function updateTree(node: Tree, edit: (node: Tree) => Tree): Tree {
  const replacement = edit(node);
  if (replacement !== node || node.type === 'pane') return replacement;
  const first = updateTree(node.first, edit);
  const second = updateTree(node.second, edit);
  return first === node.first && second === node.second ? node : {...node, first, second};
}

function replaceNode(node: Tree, id: string, replacement: Tree): Tree {
  return updateTree(node, item => item.id === id ? replacement : item);
}

function nextId(state: LayoutState, prefix: 'pane' | 'split'): string {
  for (let n = 1; ; n++) {
    const id = `${prefix}-${n}`;
    if (!findNode(state.root, id) && !state.hidden?.some(pane =>
      pane.id === id || pane.placement?.split === id || pane.placement?.beside === id
    )) return id;
  }
}

function focusPane(state: LayoutState, pane: string): LayoutState {
  const maximized = state.maximized === pane ? pane : null;
  return state.focus === pane && state.maximized === maximized ? state : {...state, focus: pane, maximized};
}

function selectTab(state: LayoutState, pane: Pane, tile: Tile): LayoutState {
  if (pane.active !== tile) state = {...state, root: replaceNode(state.root, pane.id, {...pane, active: tile})};
  return focusPane(state, pane.id);
}

type Cut = {root: Tree; sibling: Tree; split: Split; after: boolean};

function cutPane(node: Tree, pane: Pane): Cut | undefined {
  if (node.type === 'pane') return;
  if (node.first === pane) return {root: node.second, sibling: node.second, split: node, after: false};
  if (node.second === pane) return {root: node.first, sibling: node.first, split: node, after: true};
  const first = cutPane(node.first, pane);
  if (first) return {...first, root: {...node, first: first.root}};
  const second = cutPane(node.second, pane);
  if (second) return {...second, root: {...node, second: second.root}};
}

export type PaneDirection = 'left' | 'right' | 'up' | 'down';

type PaneRect = {
  readonly id: string;
  readonly left: number;
  readonly top: number;
  readonly right: number;
  readonly bottom: number;
};

const GEOMETRY_EPSILON = 1e-9;

function collectPaneRects(
  node: Tree,
  left = 0,
  top = 0,
  width = 1,
  height = 1,
  result: PaneRect[] = [],
): PaneRect[] {
  if (node.type === 'pane') {
    result.push({id: node.id, left, top, right: left + width, bottom: top + height});
    return result;
  }
  if (node.axis === 'row') {
    const firstWidth = width * node.ratio;
    collectPaneRects(node.first, left, top, firstWidth, height, result);
    collectPaneRects(node.second, left + firstWidth, top, width - firstWidth, height, result);
  } else {
    const firstHeight = height * node.ratio;
    collectPaneRects(node.first, left, top, width, firstHeight, result);
    collectPaneRects(node.second, left, top + firstHeight, width, height - firstHeight, result);
  }
  return result;
}

/** Finds the closest adjacent pane in `direction` using normalized split-tree geometry. */
export function adjacentPaneInDirection(
  tree: Tree,
  paneId: string,
  direction: PaneDirection,
): string | null {
  const rects = collectPaneRects(tree);
  const source = rects.find(rect => rect.id === paneId);
  if (!source) return null;

  const horizontal = direction === 'left' || direction === 'right';
  const sourceCenter = horizontal
    ? (source.top + source.bottom) / 2
    : (source.left + source.right) / 2;

  let best: {
    id: string;
    gap: number;
    overlap: number;
    centerDist: number;
    top: number;
    left: number;
  } | null = null;

  for (const candidate of rects) {
    if (candidate.id === source.id) continue;
    const gap = direction === 'left' ? source.left - candidate.right
      : direction === 'right' ? candidate.left - source.right
      : direction === 'up' ? source.top - candidate.bottom
      : candidate.top - source.bottom;
    if (gap < -GEOMETRY_EPSILON) continue;

    const overlap = horizontal
      ? Math.min(candidate.bottom, source.bottom) - Math.max(candidate.top, source.top)
      : Math.min(candidate.right, source.right) - Math.max(candidate.left, source.left);
    if (overlap <= GEOMETRY_EPSILON) continue;

    const candidateCenter = horizontal
      ? (candidate.top + candidate.bottom) / 2
      : (candidate.left + candidate.right) / 2;
    const centerDist = Math.abs(candidateCenter - sourceCenter);

    if (
      !best ||
      gap < best.gap - GEOMETRY_EPSILON ||
      (Math.abs(gap - best.gap) <= GEOMETRY_EPSILON && (
        overlap > best.overlap + GEOMETRY_EPSILON ||
        (Math.abs(overlap - best.overlap) <= GEOMETRY_EPSILON && (
          centerDist < best.centerDist - GEOMETRY_EPSILON ||
          (Math.abs(centerDist - best.centerDist) <= GEOMETRY_EPSILON && (
            candidate.top < best.top - GEOMETRY_EPSILON ||
            (Math.abs(candidate.top - best.top) <= GEOMETRY_EPSILON && candidate.left < best.left - GEOMETRY_EPSILON)
          ))
        ))
      ))
    ) {
      best = {id: candidate.id, gap, overlap, centerDist, top: candidate.top, left: candidate.left};
    }
  }
  return best?.id ?? null;
}

function afterCut(state: LayoutState, pane: Pane, cut: Cut): LayoutState {
  return {
    ...state,
    root: cut.root,
    focus: state.focus === pane.id ? adjacentPane(cut.sibling, cut.after).id : state.focus,
    maximized: state.maximized === pane.id ? null : state.maximized,
  };
}

function withoutTab<T extends Pane>(pane: T, tile: Tile): T | null {
  if (pane.tabs.length === 1) return null;
  const index = pane.tabs.indexOf(tile);
  const tabs = pane.tabs.slice();
  tabs.splice(index, 1);
  const active = pane.active === tile ? tabs[Math.min(index, tabs.length - 1)] : pane.active;
  return {...pane, tabs, active};
}

function removeTab(state: LayoutState, pane: Pane, tile: Tile): LayoutState {
  const remaining = withoutTab(pane, tile);
  if (remaining) return {...state, root: replaceNode(state.root, pane.id, remaining)};
  const cut = cutPane(state.root, pane);
  return cut ? afterCut(state, pane, cut) : state;
}

function removeHiddenTab(state: LayoutState, tile: Tile): LayoutState {
  const {hidden} = state;
  if (!hidden) return state;
  const index = hidden.findIndex(pane => pane.tabs.includes(tile));
  if (index < 0) return state;
  const remaining = withoutTab(hidden[index], tile);
  const next = hidden.slice();
  if (remaining) next[index] = remaining;
  else next.splice(index, 1);
  return {...state, hidden: next};
}

function addToSplit(root: Tree, beside: string, pane: Pane, split: string, axis: Split['axis'], ratio: number, after: boolean): Tree {
  return updateTree(root, item => item.id !== beside ? item : {
    type: 'split', id: split, axis, ratio, first: after ? item : pane, second: after ? pane : item,
  });
}

function restorePane(state: LayoutState, pane: HiddenPane, active = pane.active): LayoutState {
  const {placement, ...stack} = pane;
  const beside = placement && findNode(state.root, placement.beside) ? placement.beside : state.focus;
  const root = addToSplit(
    state.root, beside, active === stack.active ? stack : {...stack, active},
    placement?.split ?? nextId(state, 'split'), placement?.axis ?? 'row', placement?.ratio ?? 0.5, placement?.after ?? true,
  );
  return {...state, root, focus: pane.id, maximized: null, hidden: state.hidden?.filter(item => item !== pane)};
}

function countTabs(node: Tree): number {
  return node.type === 'pane' ? node.tabs.length : countTabs(node.first) + countTabs(node.second);
}

function hasRoom(state: LayoutState): boolean {
  return countTabs(state.root) + (state.hidden?.reduce((count, pane) => count + pane.tabs.length, 0) ?? 0) < MAX_LAYOUT_TILES;
}

function moveTile(state: LayoutState, target: Pane, action: Extract<LayoutAction, {type: 'move'}>): LayoutState {
  const {tile, zone, before} = action;
  const source = findTile(state.root, tile);
  if (!source && !state.hidden?.some(pane => pane.tabs.includes(tile)) && !hasRoom(state)) return state;
  if (zone === 'center') {
    const from = source === target ? target.tabs.indexOf(tile) : -1;
    const marker = before === undefined ? -1 : target.tabs.indexOf(before);
    let index = marker < 0 ? target.tabs.length : marker;
    // The marker measures the order before we remove the dragged tab.
    if (from >= 0 && from < index) index--;
    if (from === index) return selectTab(state, target, tile);
    const tabs = target.active === 'blank' && target.tabs.length === 1 ? [] : target.tabs.slice();
    if (from >= 0) tabs.splice(from, 1);
    else if (source) state = removeTab(state, source, tile);
    else state = removeHiddenTab(state, tile);
    tabs.splice(index, 0, tile);
    return focusPane({...state, root: replaceNode(state.root, target.id, {...target, tabs, active: tile})}, target.id);
  }
  if (source === target && source.tabs.length === 1) return state;
  const pane: Pane = {type: 'pane', id: nextId(state, 'pane'), tabs: [tile], active: tile};
  const split = nextId(state, 'split');
  if (source) state = removeTab(state, source, tile);
  else state = removeHiddenTab(state, tile);
  const axis = zone === 'left' || zone === 'right' ? 'row' : 'column';
  const after = zone === 'right' || zone === 'bottom';
  return focusPane({...state, root: addToSplit(state.root, target.id, pane, split, axis, 0.5, after)}, pane.id);
}

export function reducer(state: LayoutState, action: LayoutAction): LayoutState {
  if (action.type === 'lock') return {...state, locked: !state.locked};
  if (action.type === 'open') {
    const existing = findTile(state.root, action.tile);
    if (existing) return selectTab(state, existing, action.tile);
  }
  if (state.locked && action.type !== 'select' && action.type !== 'focus') return state;
  if (action.type === 'reset') return defaultLayout();
  if (action.type === 'close') {
    const pane = findTile(state.root, action.tile);
    return pane ? removeTab(state, pane, action.tile) : removeHiddenTab(state, action.tile);
  }
  if (action.type === 'resize') {
    if (!Number.isFinite(action.ratio)) return state;
    const split = findNode(state.root, action.split);
    const ratio = Math.min(MAX_RATIO, Math.max(MIN_RATIO, action.ratio));
    if (split?.type !== 'split' || split.ratio === ratio) return state;
    return {...state, root: replaceNode(state.root, split.id, {...split, ratio})};
  }
  if (action.type === 'restore') {
    const pane = state.hidden?.find(item => item.id === action.pane);
    return pane ? restorePane(state, pane) : state;
  }
  const pane = findNode(state.root, action.pane ?? state.focus);
  if (pane?.type !== 'pane') return state;
  switch (action.type) {
    case 'focus': return focusPane(state, pane.id);
    case 'select': return pane.tabs.includes(action.tile) ? selectTab(state, pane, action.tile) : state;
    case 'maximize': return {...state, focus: pane.id, maximized: state.maximized === pane.id ? null : pane.id};
    case 'open': {
      const hidden = state.hidden?.find(item => item.tabs.includes(action.tile));
      if (hidden) return restorePane(state, hidden, action.tile);
      if (!hasRoom(state)) return state;
      // A blank layout has a real, persistable pane until the user picks its first tile.
      const tabs = pane.active === 'blank' && pane.tabs.length === 1 ? [action.tile] : [...pane.tabs, action.tile];
      const root = replaceNode(state.root, pane.id, {...pane, tabs, active: action.tile});
      return focusPane({...state, root}, pane.id);
    }
    case 'move': return moveTile(state, pane, action);
    case 'hide': {
      const cut = cutPane(state.root, pane);
      if (!cut) return state;
      const placement = {split: cut.split.id, beside: cut.sibling.id, axis: cut.split.axis, ratio: cut.split.ratio, after: cut.after};
      return {...afterCut(state, pane, cut), hidden: [...(state.hidden ?? []), {...pane, placement}]};
    }
    case 'swap': {
      const target = findNode(state.root, action.target);
      if (target?.type !== 'pane' || target === pane) return state;
      const root = updateTree(state.root, node => node === pane ? target : node === target ? pane : node);
      return focusPane({...state, root}, pane.id);
    }
    case 'replace': {
      if (findTile(state.root, action.tile)) return state;
      state = removeHiddenTab(state, action.tile);
      const tabs = pane.tabs.map(tile => tile === pane.active ? action.tile : tile);
      const root = replaceNode(state.root, pane.id, {...pane, tabs, active: action.tile});
      return focusPane({...state, root}, pane.id);
    }
  }
  return state;
}
