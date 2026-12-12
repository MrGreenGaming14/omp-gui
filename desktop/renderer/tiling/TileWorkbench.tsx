import {Activity, memo, useCallback, useEffect, useLayoutEffect, useMemo, useRef, useState} from 'react';
import type {CSSProperties, DragEvent as ReactDragEvent, KeyboardEvent, PointerEvent, ReactNode, RefObject} from 'react';
import {createPortal} from 'react-dom';
import {Button} from '@astryxdesign/core/Button';
import {Dialog, DialogHeader} from '@astryxdesign/core/Dialog';
import {Icon, type IconName} from '@astryxdesign/core/Icon';
import {HStack, VStack} from '@astryxdesign/core/Layout';
import {Text} from '@astryxdesign/core/Text';
import type {UnavailableUserTile, UserTileDef} from '../../shared/api';
import {DetachedTile, useDetachedTiles} from './detach';
import {formatShortcut, KEYMAP, matchShortcut, type LayoutShortcutId, type WorkspaceShortcutId} from '../keymap';
import {CommandPicker, type PickerAction} from './CommandPicker';
import {
  BUILTIN_TILES, isBuiltinTile, MAX_LAYOUT_TILES, MAX_RATIO, MIN_RATIO, parseUserTileInstance,
  type BuiltinTile, type LayoutState, type Pane, type Split, type Tile, type Tree, type UserTileInstance,
} from '../../shared/layout';
import {TILE_CATALOG, type TileIcon} from './catalog';
import {adjacentPaneInDirection, type LayoutAction, type LayoutSnapshot, type PaneDirection} from './model';
import {useLayout} from './useLayout';
import './tiling.css';

type GlyphName = TileIcon | 'plus' | 'maximize' | 'restore' | 'lock';
const paneMinPixels = 50;

type Dispatch = (action: LayoutAction) => void;
type Zone = Extract<LayoutAction, {type: 'move'}>['zone'];
type Dragged = {pane: string; tile: Tile | null};
type DropTarget = {pane: string; zone: Zone; before?: Tile};
type PickerLocation = {source?: Tile; root?: HTMLElement};
type PickerRequest = PickerLocation & {kind: 'commands' | 'catalog'};
const noPanes: readonly Pane[] = [];

export type TileAuthorStart = {mode: 'create'} | {mode: 'edit'; id: string};
type CatalogStatus = 'loading' | 'ready' | 'error';
type AuthorControls = {
  status: CatalogStatus;
  open: (initial?: TileAuthorStart) => void;
  retry: () => void;
};
type TileChoice = {key: string; label: string; icon: GlyphName; value: Tile | UserTileDef};

function makeTile(choice: TileChoice): Tile {
  return typeof choice.value === 'string' ? choice.value : `user:${choice.value.id}:${crypto.randomUUID()}`;
}

function panesIn(tree: Tree, result: Pane[] = []): Pane[] {
  if (tree.type === 'pane') result.push(tree);
  else {
    panesIn(tree.first, result);
    panesIn(tree.second, result);
  }
  return result;
}

function Glyph({name}: {name: GlyphName}) {
  const path = name === 'plus' ? 'M8 3v10M3 8h10'
    : name === 'maximize' ? 'M9 2h5v5m0-5L9 7M7 14H2V9m0 5 5-5'
    : name === 'restore' ? 'M14 2 9 7m0-5v5h5M2 14l5-5M2 9h5v5'
    : name === 'chat' ? 'm8 2 1.4 4.6L14 8l-4.6 1.4L8 14 6.6 9.4 2 8l4.6-1.4L8 2Z'
    : name === 'lock' ? 'M5 7V5a3 3 0 0 1 6 0v2M3 7h10v7H3z'
    : name === 'folder' ? 'M2 4h4l1.5 2H14v7H2z'
    : name === 'notes' ? 'M3 2h7l3 3v9H3zM10 2v4h3M5.5 8h5M5.5 11h5'
    : name === 'script' ? 'M6 4 2 8l4 4m4-8 4 4-4 4' : undefined;
  if (path) return <svg data-omgui-icon={name === 'restore' ? 'minimize' : name === 'script' ? 'file-code' : name === 'notes' ? 'file-text' : name}
    viewBox="0 0 16 16" aria-hidden="true" fill="none" stroke="currentColor" strokeLinecap="round" strokeLinejoin="round"><path d={path} /></svg>;
  return <Icon icon={name as IconName} size="sm" aria-hidden="true" />;
}

function IconButton({label, icon, onClick, popover, disabled, draggable, onDragStart, onDragEnd}: {
  label: string;
  icon: GlyphName;
  onClick?: () => void;
  popover?: string;
  disabled?: boolean;
  draggable?: boolean;
  onDragStart?: (event: ReactDragEvent<HTMLButtonElement>) => void;
  onDragEnd?: () => void;
}) {
  return <button type="button" className="tile-icon" aria-label={label} title={label} aria-haspopup={popover ? 'dialog' : undefined}
    onClick={onClick} popoverTarget={popover} disabled={disabled} draggable={draggable}
    onDragStart={onDragStart} onDragEnd={onDragEnd}><Glyph name={icon} /></button>;
}

const tabId = (tile: Tile) => `workbench-tab-${tile}`;
const panelId = (tile: Tile) => `workbench-panel-${tile}`;
const messageSelector = 'textarea[aria-label="Message"]';

function refocusTab() {
  requestAnimationFrame(() => {
    document.querySelector<HTMLElement>('[data-pane][data-focused="true"] [role="tab"][aria-selected="true"]')?.focus();
  });
}

function MenuItem({label, icon, disabled, onClick}: {
  label: string; icon?: GlyphName; disabled?: boolean; onClick: () => void;
}) {
  return <Button className="tile-menu-item" size="sm" variant="ghost" width="100%" label={label}
    icon={icon && <Glyph name={icon} />} isDisabled={disabled} onClick={onClick} />;
}

function AuthorMenuItems({status, onOpen, onRetry}: {
  status: CatalogStatus; onOpen: AuthorControls['open']; onRetry: () => void;
}) {
  return <>
    {status === 'error' && <MenuItem label="Retry loading user tiles" onClick={onRetry} />}
    <MenuItem label="Create tile" icon="plus" onClick={() => onOpen({mode: 'create'})} />
    <MenuItem label="Manage tiles" icon="script" onClick={() => onOpen()} />
  </>;
}

function AddMenu({id, pane, available, reveal, hidden, canAdd, canSplit, titleFor, dispatch, author, onSplit}: {
  id: string; pane: Pane; available: readonly TileChoice[]; reveal: readonly TileChoice[]; hidden: readonly Pane[];
  canAdd: boolean; canSplit: boolean; titleFor: (tile: Tile) => string; dispatch: Dispatch; author: AuthorControls;
  onSplit: (side: SplitZone) => void;
}) {
  const popover = useRef<HTMLElement>(null);
  function open(choice: TileChoice) {
    popover.current?.hidePopover();
    dispatch({type: 'open', pane: pane.id, tile: makeTile(choice)});
    refocusTab();
  }
  function split(side: SplitZone) {
    popover.current?.hidePopover();
    onSplit(side);
  }
  return <section ref={popover} id={id} className="tile-popover" popover="auto" role="dialog" aria-label="Add tile">
    <VStack gap={0}>
      <MenuItem label="Split right" disabled={!canSplit} onClick={() => split('right')} />
      <MenuItem label="Split down" disabled={!canSplit} onClick={() => split('bottom')} />
      <AuthorMenuItems status={author.status} onRetry={() => {
        popover.current?.hidePopover();
        author.retry();
        refocusTab();
      }} onOpen={initial => {
        popover.current?.hidePopover();
        author.open(initial);
      }} />
      {canAdd && available.length > 0 && <Text className="tile-menu-caption">Add tile</Text>}
      {canAdd && available.map(choice => <MenuItem key={choice.key} label={choice.label} icon={choice.icon} onClick={() => open(choice)} />)}
      {!canAdd && <Text className="tile-menu-caption">Tile limit reached. Close a tile or replace it in Arrange layout.</Text>}
      {reveal.length > 0 && <Text className="tile-menu-caption">Reveal tile</Text>}
      {reveal.map(choice => <MenuItem key={choice.key} label={choice.label} icon={choice.icon} onClick={() => open(choice)} />)}
      {hidden.length > 0 && <Text className="tile-menu-caption">Hidden panes</Text>}
      {hidden.map(other => <MenuItem key={other.id} label={`Restore ${titleFor(other.active)} pane`} onClick={() => {
        popover.current?.hidePopover();
        dispatch({type: 'restore', pane: other.id});
        refocusTab();
      }} />)}
    </VStack>
  </section>;
}

type SplitZone = 'left' | 'right' | 'top' | 'bottom';
type Arrangement = SplitZone | 'add' | 'move' | 'replace' | 'swap' | 'restore';
type SplitRequest = {pane: string; side: SplitZone; nonce: number; addId?: string};

const splitCommandSides: Partial<Record<LayoutShortcutId, SplitZone>> = {
  'tile.split.left': 'left',
  'tile.split.right': 'right',
  'tile.split.up': 'top',
  'tile.split.down': 'bottom',
};

const focusCommandDirections: Partial<Record<LayoutShortcutId, PaneDirection>> = {
  'tile.focus.left': 'left',
  'tile.focus.right': 'right',
  'tile.focus.up': 'up',
  'tile.focus.down': 'down',
};

function panePopoverInvoker(element: HTMLElement, id = element.id) {
  return element.closest('[data-pane]')?.querySelector<HTMLElement>(`.tile-bar [popovertarget="${id}"]`);
}

function showPanePopover(element: HTMLElement, invoker?: HTMLElement | null) {
  // Anchor positioning uses the source option, which TypeScript's DOM lib doesn't declare yet.
  const show = element.showPopover as (options?: {source?: HTMLElement}) => void;
  try {
    show.call(element, invoker ? {source: invoker} : undefined);
  } catch {
    // Ignore if disconnected or the popover API is unavailable.
  }
}

function ArrangeMenu({id, pane, panes, available, reveal, hidden, locked, canAdd, canSplit, canClose, windowLabel, maximizeLabel,
  dispatch, closeDetached, onClose, onWindow, onRequestReset, openTemplates, titleFor, choiceFor, author, editDefinition, splitRequest, takeSplitRequest}: {
  id: string; pane: Pane; panes: readonly Pane[]; available: readonly TileChoice[]; reveal: readonly TileChoice[]; hidden: readonly Pane[];
  locked: boolean; canAdd: boolean; canSplit: boolean; canClose: boolean; windowLabel: string; maximizeLabel?: string; dispatch: Dispatch;
  closeDetached: (tile: Tile) => void; onClose: (tile: Tile) => void; onWindow: () => void; onRequestReset: () => void;
  openTemplates: () => void;
  titleFor: (tile: Tile) => string; choiceFor: (tile: Tile) => TileChoice; author: AuthorControls; editDefinition?: string;
  splitRequest?: SplitRequest;
  takeSplitRequest: (nonce: number) => boolean;
}) {
  const [mode, setMode] = useState<Arrangement | null>(null);
  const popover = useRef<HTMLElement>(null);
  const splitAddId = useRef<string>(undefined);
  useLayoutEffect(() => {
    if (!splitRequest || !takeSplitRequest(splitRequest.nonce) || locked || !canSplit) return;
    splitAddId.current = splitRequest.addId;
    setMode(splitRequest.side);
    const element = popover.current;
    if (!element || element.matches(':popover-open')) return;
    const invoker = panePopoverInvoker(element, splitRequest.addId ?? id);
    if (splitRequest.addId) invoker?.focus();
    showPanePopover(element, invoker);
  }, [canSplit, id, locked, splitRequest, takeSplitRequest]);
  useLayoutEffect(() => {
    if (popover.current?.matches(':popover-open')) popover.current.querySelector('button')?.focus();
  }, [mode]);

  function back() {
    setMode(null);
    const addId = splitAddId.current;
    if (!addId) return;
    splitAddId.current = undefined;
    const addPopover = document.getElementById(addId);
    if (!addPopover) return;
    popover.current?.hidePopover();
    showPanePopover(addPopover, panePopoverInvoker(addPopover));
  }

  function apply(action: LayoutAction) {
    popover.current?.hidePopover();
    dispatch(action);
    refocusTab();
  }

  const activeIndex = pane.tabs.indexOf(pane.active);
  const others = panes.filter(other => other.id !== pane.id);
  const choices = mode === 'add' ? (canAdd ? [...available, ...reveal] : reveal)
    : mode === 'move' ? others.flatMap(other => other.tabs.map(choiceFor))
    : mode === 'replace' ? [...available, ...hidden.flatMap(other => other.tabs.map(choiceFor))]
    : mode === 'left' || mode === 'right' || mode === 'top' || mode === 'bottom' ? [
      ...(canAdd ? available : []),
      ...hidden.flatMap(other => other.tabs.map(choiceFor)),
      ...others.flatMap(other => other.tabs.map(choiceFor)),
      ...(pane.tabs.length > 1 ? pane.tabs.map(choiceFor) : []),
    ] : [];
  function openAuthor(initial?: TileAuthorStart) {
    popover.current?.hidePopover();
    author.open(initial);
  }
  return <section ref={popover} id={id} className="tile-popover" popover="auto" role="dialog" aria-label="Arrange layout"
    onToggle={event => {
      if (event.newState !== 'closed') return;
      splitAddId.current = undefined;
      setMode(null);
    }}>
    <VStack gap={0}>
      {locked ? <MenuItem label="Unlock layout" onClick={() => apply({type: 'lock'})} /> : mode === null ? <>
        <section className="tile-arrange-small">
          <MenuItem label="Add or reveal tile" disabled={!(canAdd && available.length || reveal.length)} onClick={() => setMode('add')} />
          {pane.active !== 'blank' && <MenuItem label={windowLabel} onClick={() => {
            popover.current?.hidePopover();
            onWindow();
          }} />}
          {maximizeLabel && <MenuItem label={maximizeLabel} onClick={() => apply({type: 'maximize', pane: pane.id})} />}
          <MenuItem label={`Close ${titleFor(pane.active)}`} disabled={!canClose} onClick={() => {
            popover.current?.hidePopover();
            onClose(pane.active);
          }} />
        </section>
        <MenuItem label="Split horizontally" disabled={!canSplit} onClick={() => setMode('right')} />
        <MenuItem label="Split vertically" disabled={!canSplit} onClick={() => setMode('bottom')} />
        <MenuItem label="Move tile here" disabled={!others.length} onClick={() => setMode('move')} />
        {activeIndex > 0 && <MenuItem label="Move active tab earlier" onClick={() =>
          apply({type: 'move', pane: pane.id, tile: pane.active, zone: 'center', before: pane.tabs[activeIndex - 1]})} />}
        {activeIndex + 1 < pane.tabs.length && <MenuItem label="Move active tab later" onClick={() =>
          apply({type: 'move', pane: pane.id, tile: pane.active, zone: 'center', before: pane.tabs[activeIndex + 2]})} />}
        <MenuItem label="Replace tile" disabled={!available.length && !hidden.length} onClick={() => setMode('replace')} />
        <MenuItem label="Swap pane" disabled={!others.length} onClick={() => setMode('swap')} />
        <MenuItem label="Hide pane" disabled={!others.length} onClick={() => apply({type: 'hide', pane: pane.id})} />
        {hidden.length > 0 && <MenuItem label="Restore hidden pane" onClick={() => setMode('restore')} />}
        <MenuItem label="Lock layout" onClick={() => apply({type: 'lock'})} />
        <MenuItem label="Layout templates" onClick={() => {
          popover.current?.hidePopover();
          openTemplates();
        }} />
        <MenuItem label="Reset layout" onClick={() => {
          popover.current?.hidePopover();
          onRequestReset();
        }} />
      </> : <>
        <MenuItem label="Back" icon="chevronLeft" onClick={back} />
        <Text className="tile-menu-caption">{mode === 'restore' || mode === 'swap' ? 'Choose a pane' : 'Choose a tile'}</Text>
        {mode === 'restore' ? hidden.map(other => <MenuItem key={other.id} label={`Restore ${titleFor(other.active)} pane`}
          onClick={() => apply({type: 'restore', pane: other.id})} />)
          : mode === 'swap' ? others.map(other => <MenuItem key={other.id} label={`${titleFor(other.active)} pane`}
            onClick={() => apply({type: 'swap', pane: pane.id, target: other.id})} />)
          : choices.map(choice => {
            const label = typeof choice.value === 'string' && !isBuiltinTile(choice.value) && mode !== 'add'
              ? `${mode === 'replace' ? 'Restore' : 'Move'} ${choice.label}` : choice.label;
            return <MenuItem key={choice.key} label={label} icon={choice.icon} onClick={() => {
              const tile = makeTile(choice);
              if (mode === 'replace') {
                closeDetached(pane.active);
                apply({type: 'replace', pane: pane.id, tile});
              } else if (mode === 'add') {
                apply({type: 'open', pane: pane.id, tile});
              } else {
                apply({type: 'move', tile, pane: pane.id, zone: mode === 'move' ? 'center' : mode});
              }
            }} />;
          })}
      </>}
      {mode === null && <>
        {editDefinition !== undefined && <MenuItem label="Edit tile" onClick={() => openAuthor({mode: 'edit', id: editDefinition})} />}
        <AuthorMenuItems status={author.status} onOpen={openAuthor} onRetry={() => {
          popover.current?.hidePopover();
          author.retry();
          refocusTab();
        }} />
      </>}
    </VStack>
  </section>;
}

function TileSlot({tile, mount, tabbed}: {tile: Tile; mount: HTMLElement; tabbed: boolean}) {
  const attach = useCallback((element: HTMLElement | null) => {
    if (!element) return;
    element.appendChild(mount);
    return () => { if (mount.parentNode === element) mount.remove(); };
  }, [mount]);
  return <section className="tile-viewport" ref={attach} id={panelId(tile)}
    role={tabbed ? 'tabpanel' : undefined} aria-labelledby={tabbed ? tabId(tile) : undefined} />;
}

function DetachedPlaceholder({tile, title, locked, tabbed, onShow, onReturn}: {
  tile: Tile; title: string; locked: boolean; tabbed: boolean; onShow: () => void; onReturn: () => void;
}) {
  return <VStack className="tile-placeholder" align="center" justify="center" gap={3} padding={3}
    id={panelId(tile)} role={tabbed ? 'tabpanel' : 'region'} aria-label={tabbed ? undefined : title}
    aria-labelledby={tabbed ? tabId(tile) : undefined}>
    <Icon icon="externalLink" size="md" aria-hidden="true" />
    <Text>{title} is in its own window</Text>
    <HStack wrap="wrap" justify="center" gap={2}>
      <Button label="Show window" size="sm" onClick={onShow} />
      {!locked && <Button label="Reattach here" size="sm" variant="primary" onClick={onReturn} />}
    </HStack>
  </VStack>;
}

function SplitView({split, locked, dispatch, children}: {
  split: Split; locked: boolean; dispatch: Dispatch; children: [ReactNode, ReactNode];
}) {
  const drag = useRef<{
    pointer: number; handle: HTMLElement; tracks: CSSStyleDeclaration;
    origin: number; start: number; size: number; next?: number; frame?: number;
  }>(null);
  const row = split.axis === 'row';
  const ratio = split.ratio;
  const trackSizes = {'--tile-first': `${ratio}fr`, '--tile-second': `${1 - ratio}fr`} as CSSProperties;

  useLayoutEffect(() => () => finish(), [locked, row, ratio]);

  function dimensions(handle: HTMLElement) {
    const {width, height} = handle.parentElement!.getBoundingClientRect();
    const handleRect = handle.getBoundingClientRect();
    const firstRect = handle.previousElementSibling!.getBoundingClientRect();
    const size = Math.max(1, row ? width - handleRect.width : height - handleRect.height);
    const start = (row ? firstRect.width : firstRect.height) / size;
    return {size, start};
  }

  function clamp(next: number, size: number) {
    const min = Math.min(.5, paneMinPixels / size);
    return Math.max(MIN_RATIO, min, Math.min(MAX_RATIO, 1 - min, next));
  }

  function start(event: PointerEvent<HTMLElement>) {
    if (event.button !== 0 || drag.current) return;
    const handle = event.currentTarget;
    handle.setPointerCapture(event.pointerId);
    drag.current = {
      pointer: event.pointerId, handle, tracks: handle.parentElement!.style,
      origin: row ? event.clientX : event.clientY, ...dimensions(handle),
    };
  }
  function move(event: PointerEvent<HTMLElement>) {
    const active = drag.current;
    if (!active || active.pointer !== event.pointerId) return;
    const delta = (row ? event.clientX : event.clientY) - active.origin;
    if (!delta && active.next === undefined) return;
    active.next = clamp(active.start + delta / active.size, active.size);
    active.frame ??= requestAnimationFrame(() => {
      active.frame = undefined;
      const next = active.next!;
      active.tracks.setProperty('--tile-first-preview', `${next}fr`);
      active.tracks.setProperty('--tile-second-preview', `${1 - next}fr`);
      active.handle.setAttribute('aria-valuenow', String(Math.round(100 * next)));
      active.handle.dataset.resizing = 'true';
    });
  }
  function finish(event?: PointerEvent<HTMLElement>) {
    const active = drag.current;
    if (!active || (event && active.pointer !== event.pointerId)) return;
    drag.current = null;
    if (active.frame !== undefined) cancelAnimationFrame(active.frame);
    active.tracks.removeProperty('--tile-first-preview');
    active.tracks.removeProperty('--tile-second-preview');
    active.handle.setAttribute('aria-valuenow', String(Math.round(100 * ratio)));
    delete active.handle.dataset.resizing;
    // pointerup is authoritative even when its preceding move hasn't painted.
    if (event?.type === 'pointerup') {
      const delta = (row ? event.clientX : event.clientY) - active.origin;
      if (delta) dispatch({type: 'resize', split: split.id, ratio: clamp(active.start + delta / active.size, active.size)});
    } else if (active.handle.hasPointerCapture(active.pointer)) {
      active.handle.releasePointerCapture(active.pointer);
    }
  }
  function resizeKey(event: KeyboardEvent<HTMLElement>) {
    if (drag.current || event.ctrlKey || event.metaKey || event.altKey) return;
    const sign = event.key === (row ? 'ArrowLeft' : 'ArrowUp') ? -1
      : event.key === (row ? 'ArrowRight' : 'ArrowDown') ? 1 : 0;
    if (!sign && event.key !== 'Home' && event.key !== 'End') return;
    event.preventDefault();
    const {size, start: current} = dimensions(event.currentTarget);
    const next = sign ? current + sign * (event.shiftKey ? .1 : .05) : event.key === 'Home' ? MIN_RATIO : MAX_RATIO;
    dispatch({type: 'resize', split: split.id, ratio: clamp(next, size)});
  }

  return <section className="tile-split" data-split={split.id} data-axis={split.axis} style={trackSizes}>
    {children[0]}
    <section className="tile-separator" role="separator" aria-orientation={row ? 'vertical' : 'horizontal'}
      aria-label={row ? 'Resize side-by-side panes' : 'Resize stacked panes'} aria-disabled={locked || undefined}
      tabIndex={locked ? undefined : 0} aria-valuemin={MIN_RATIO * 100} aria-valuemax={MAX_RATIO * 100}
      aria-valuenow={Math.round(100 * ratio)}
      onPointerDown={locked ? undefined : start} onPointerMove={locked ? undefined : move}
      onPointerUp={finish} onPointerCancel={finish} onLostPointerCapture={finish}
      onKeyDown={locked ? undefined : resizeKey} />
    {children[1]}
  </section>;
}

function getDropTarget(pane: Pane, bounds: DOMRect, event: DragEvent, drag: Dragged): DropTarget | undefined {
  if (!drag.tile) return drag.pane === pane.id ? undefined : {pane: pane.id, zone: 'center'};
  const target = event.target as HTMLElement;
  if (target.closest('.tile-bar')) {
    const button = target.closest<HTMLElement>('[data-tab]');
    const over = button?.dataset.tab as Tile | undefined;
    if (over) {
      const bounds = button!.getBoundingClientRect();
      const before = event.clientX < bounds.left + bounds.width / 2 ? over : pane.tabs[pane.tabs.indexOf(over) + 1];
      return {pane: pane.id, zone: 'center', before};
    }
    return {pane: pane.id, zone: 'center'};
  }
  if (pane.id === drag.pane && pane.tabs.length === 1) return {pane: pane.id, zone: 'center'};
  const x = (event.clientX - bounds.left) / bounds.width;
  const y = (event.clientY - bounds.top) / bounds.height;
  const distance = Math.min(x, 1 - x, y, 1 - y);
  const zone = distance >= .25 ? 'center' : distance === x ? 'left' : distance === 1 - x ? 'right' : distance === y ? 'top' : 'bottom';
  return {pane: pane.id, zone};
}

export interface TileWorkbenchCommands {
  openCommandPalette(owner: Document): void;
  openTile(tile: Tile): void;
  closeTile(tile: Tile): void;
  focusTile(tile: Tile): boolean;
  closeActiveTile(): void;
  maximizeActivePane(): void;
  resetLayout(): void;
  runLayoutCommand(command: LayoutShortcutId): void;
  applyLayout(next: LayoutState): void;
  readonly snapshot: LayoutSnapshot | undefined;
}

/** What a built-in tile sees: whether a pane or window shows it, every visible tile, and its own window. */
export type TileView = {shown: boolean; visible: ReadonlySet<Tile>; detached: boolean};
/** One renderer per built-in tile; the Blank placeholder belongs to the workbench. */
export type TileRenderers = {readonly [T in Exclude<BuiltinTile, 'blank'>]: (view: TileView) => ReactNode};

type WorkbenchProps = {
  tiles: TileRenderers;
  renderUserTile: (instance: UserTileInstance, definition: UserTileDef) => ReactNode;
  definitions: readonly UserTileDef[];
  unavailable: readonly UnavailableUserTile[];
  author: AuthorControls;
  compact: boolean;
  initialSessionReady: boolean;
  revealSidebarRequest?: number;
  dialogOpen?: boolean;
  workspaceDialogOpen: boolean;
  workspacePage: RefObject<HTMLDialogElement | null>;
  /** The compact Sessions picker, while `session.first` may run from inside it. */
  sessionsPicker?: RefObject<HTMLDialogElement | null>;
  runWorkspaceCommand: (command: WorkspaceShortcutId) => void;
  openTemplates: () => void;
  composerActions?: readonly PickerAction[];
  commandsRef?: RefObject<TileWorkbenchCommands | null>;
};

/** Applies the tile's catalog lifecycle while it is hidden. */
const BuiltinTileContent = memo(function BuiltinTileContent({tile, shown, visible, detached, tiles}: {
  tile: Exclude<BuiltinTile, 'blank'>; shown: boolean; visible: ReadonlySet<Tile>; detached: boolean; tiles: TileRenderers;
}) {
  const lastVisible = useRef<ReactNode>(null);
  const {lifecycle} = TILE_CATALOG[tile];
  const content = shown || lifecycle === 'own' || lifecycle === 'slots' ? tiles[tile]({shown, visible, detached}) : lastVisible.current;
  useLayoutEffect(() => {
    if (shown) lastVisible.current = content;
  }, [shown, content]);
  return lifecycle === 'own' || lifecycle === 'retain' ? content : <Activity mode={shown ? 'visible' : 'hidden'}>{content}</Activity>;
}, (previous, next) => !previous.shown && !next.shown ||
  previous.shown === next.shown && previous.visible === next.visible &&
  previous.detached === next.detached && previous.tiles === next.tiles);

export function TileWorkbench({tiles, renderUserTile, definitions, unavailable, author, compact, initialSessionReady,
  revealSidebarRequest, dialogOpen, workspaceDialogOpen, workspacePage, sessionsPicker, runWorkspaceCommand, composerActions,
  openTemplates, commandsRef}: WorkbenchProps) {
  const {snapshot, dispatch, replaceLayout} = useLayout();
  const layout = snapshot?.layout;
  const workbench = useRef<HTMLElement>(null);
  const startupFocus = useRef<LayoutState | 'settled'>(undefined);
  const [picker, setPicker] = useState<PickerRequest>();
  const pickerDialog = useRef<HTMLDialogElement>(null);
  const restoreDetached = useCallback((tile: Tile) => {
    setPicker(current => current?.source === tile ? undefined : current);
    dispatch({type: 'open', tile});
  }, [dispatch]);
  const {windows, open, redock, focus: showWindow, closeAll} = useDetachedTiles(restoreDetached);
  // Stable portal containers follow tiles between panes and detached windows.
  const [mounts] = useState(() => new Map<Tile, HTMLElement>());
  function mountFor(tile: Tile) {
    let node = mounts.get(tile);
    if (!node) {
      node = document.createElement('section');
      node.className = 'tile-mount';
      mounts.set(tile, node);
    }
    return node;
  }
  const [visited, setVisited] = useState<ReadonlySet<BuiltinTile>>(() => new Set());
  const drag = useRef<Dragged | null>(null);
  const [drop, setDrop] = useState<DropTarget>();
  const [detachError, setDetachError] = useState<Tile>();
  const [splitRequest, setSplitRequest] = useState<SplitRequest>();
  const lastSplitNonce = useRef(0);
  const [resetFrom, setResetFrom] = useState<string>();
  const cancelResetButton = useRef<HTMLButtonElement>(null);
  const lastRevealSidebar = useRef(0);

  useEffect(() => {
    if (resetFrom) cancelResetButton.current?.focus();
  }, [resetFrom]);

  const root = layout?.root;
  const allPanes = useMemo(() => root ? panesIn(root) : [], [root]);
  const hidden = layout?.hidden ?? noPanes;
  const {docked, placed, instanceIds, usedDefinitionIds} = useMemo(() => {
    const docked = allPanes.flatMap(pane => pane.tabs);
    const placed = new Set(docked);
    for (const pane of hidden) for (const tile of pane.tabs) placed.add(tile);
    const instanceIds = new Map<UserTileInstance, string>();
    const usedDefinitionIds = new Set<string>();
    for (const tile of placed) {
      if (isBuiltinTile(tile)) continue;
      const {definitionId} = parseUserTileInstance(tile)!;
      instanceIds.set(tile, definitionId);
      usedDefinitionIds.add(definitionId);
    }
    return {docked, placed, instanceIds, usedDefinitionIds};
  }, [allPanes, hidden]);
  const definitionsById = useMemo(() => new Map(definitions.map(definition => [definition.id, definition])), [definitions]);
  const unavailableById = useMemo(() => new Map(unavailable.map(tile => [tile.id, tile])), [unavailable]);
  const titleFor = useCallback((tile: Tile) => {
    if (isBuiltinTile(tile)) return TILE_CATALOG[tile].title;
    const id = instanceIds.get(tile)!;
    return definitionsById.get(id)?.title ?? unavailableById.get(id)?.title ?? id;
  }, [definitionsById, instanceIds, unavailableById]);
  const choiceFor = useCallback((tile: Tile): TileChoice => {
    return {key: tile, label: titleFor(tile), icon: isBuiltinTile(tile) ? TILE_CATALOG[tile].icon : 'script', value: tile};
  }, [titleFor]);
  const maximized = allPanes.find(pane => pane.id === layout?.maximized);
  const visible = useMemo(() => {
    const active = new Set(windows.keys());
    if (root) {
      if (compact) active.add('chat');
      else if (maximized) active.add(maximized.active);
      else for (const pane of allPanes) active.add(pane.active);
    }
    return active;
  }, [allPanes, compact, maximized, root, windows]);

  const focus = layout?.focus;
  const locked = layout?.locked ?? false;
  useLayoutEffect(() => {
    // Some tile contents are React portals owned by the workspace. The DOM
    // event path still identifies the pane they are physically docked in.
    const element = workbench.current!;
    function focusPane(event: Event) {
      startupFocus.current = 'settled';
      const pane = (event.target as Element).closest<HTMLElement>('[data-pane]')?.dataset.pane;
      if (pane && pane !== focus) dispatch({type: 'focus', pane});
    }
    element.addEventListener('pointerdown', focusPane, true);
    element.addEventListener('focusin', focusPane, true);
    return () => {
      element.removeEventListener('pointerdown', focusPane, true);
      element.removeEventListener('focusin', focusPane, true);
    };
  }, [dispatch, focus]);

  useLayoutEffect(() => {
    if (!layout || startupFocus.current === 'settled') return;
    startupFocus.current ??= layout;
    if (startupFocus.current !== layout || dialogOpen || document.activeElement !== document.body) {
      startupFocus.current = 'settled';
      return;
    }
    const tile = compact ? 'chat' : (maximized ?? allPanes.find(pane => pane.id === layout.focus)!).active;
    const editor = tile === 'chat' || tile === 'composer'
      ? document.getElementById(panelId(tile))?.querySelector<HTMLTextAreaElement>(messageSelector)
      : undefined;
    // Selecting the initial session remounts Chat. Wait for that commit only
    // if Message is the target; a selected tab doesn't depend on history.
    if (editor && !initialSessionReady) return;

    startupFocus.current = 'settled';
    if (editor) editor.focus({preventScroll: true});
    else if (!compact) document.getElementById(tabId(tile))?.focus();
  }, [allPanes, compact, dialogOpen, initialSessionReady, layout, maximized]);

  useLayoutEffect(() => {
    if (locked || compact) return;
    const element = workbench.current!;
    function updateDrop(event: DragEvent) {
      const item = drag.current;
      if (!item) return;
      const slot = (event.target as Element).closest<HTMLElement>('[data-pane]');
      if (!slot) return;
      const pane = allPanes.find(candidate => candidate.id === slot.dataset.pane);
      if (!pane) return;
      const target = getDropTarget(pane, slot.getBoundingClientRect(), event, item);
      if (!target) {
        setDrop(undefined);
        return;
      }
      event.preventDefault();
      event.dataTransfer!.dropEffect = 'move';
      if (event.type === 'drop') {
        if (item.tile) dispatch({type: 'move', tile: item.tile, ...target});
        else dispatch({type: 'swap', pane: item.pane, target: pane.id});
        drag.current = null;
        setDrop(undefined);
        refocusTab();
      } else setDrop(old => old?.pane === target.pane && old.zone === target.zone && old.before === target.before ? old : target);
    }
    function leavePane(event: DragEvent) {
      if (!drag.current) return;
      const pane = (event.target as Element).closest<HTMLElement>('[data-pane]');
      const next = event.relatedTarget;
      if (pane && (!(next instanceof Node) || !pane.contains(next))) {
        setDrop(old => old?.pane === pane.dataset.pane ? undefined : old);
      }
    }
    element.addEventListener('dragover', updateDrop, true);
    element.addEventListener('drop', updateDrop, true);
    element.addEventListener('dragleave', leavePane, true);
    return () => {
      element.removeEventListener('dragover', updateDrop, true);
      element.removeEventListener('drop', updateDrop, true);
      element.removeEventListener('dragleave', leavePane, true);
    };
  }, [allPanes, compact, dispatch, locked]);

  useLayoutEffect(() => {
    for (const tile of mounts.keys()) if (!isBuiltinTile(tile) && !placed.has(tile) && !windows.has(tile)) mounts.delete(tile);
  }, [mounts, placed, windows]);

  useLayoutEffect(() => {
    let next: Set<BuiltinTile> | undefined;
    for (const tile of BUILTIN_TILES) if (visible.has(tile) && !visited.has(tile)) (next ??= new Set(visited)).add(tile);
    if (next) setVisited(next);
  }, [visible, visited]);

  useLayoutEffect(() => {
    for (const [tile, record] of windows) record.root.ownerDocument.title = `${titleFor(tile)} — Oh My GUI`;
  }, [titleFor, windows]);

  const canClose = layout ? allPanes.length > 1 || allPanes[0].tabs.length > 1 : false;
  const canAdd = placed.size < MAX_LAYOUT_TILES;
  const available = useMemo(() => {
    const list = BUILTIN_TILES.filter(tile => tile !== 'blank' && !placed.has(tile)).map(choiceFor);
    if (author.status === 'ready') {
      for (const definition of definitions) {
        if (definition.multiple || !usedDefinitionIds.has(definition.id)) {
          list.push({key: `definition:${definition.id}`, label: definition.title, icon: 'script', value: definition});
        }
      }
    }
    return list;
  }, [author.status, choiceFor, definitions, placed, usedDefinitionIds]);
  const canSplitPane = useCallback((pane: Pane) =>
    (canAdd && available.length > 0) || hidden.length > 0 || allPanes.length > 1 || pane.tabs.length > 1,
  [allPanes.length, available.length, canAdd, hidden.length]);
  const requestSplit = useCallback((pane: Pane, side: SplitZone, addId?: string) => {
    if (locked || !canSplitPane(pane)) return;
    setSplitRequest(current => ({pane: pane.id, side, addId, nonce: (current?.nonce ?? 0) + 1}));
  }, [canSplitPane, locked]);
  const takeSplitRequest = useCallback((nonce: number) => {
    // A split can remount the target pane. Do not reopen a request it already handled.
    if (nonce === lastSplitNonce.current) return false;
    lastSplitNonce.current = nonce;
    return true;
  }, []);

  const toggleLock = useCallback(() => {
    dispatch({type: 'lock'});
  }, [dispatch]);

  useLayoutEffect(() => {
    if (!revealSidebarRequest || revealSidebarRequest === lastRevealSidebar.current) return;
    lastRevealSidebar.current = revealSidebarRequest;
    if (windows.has('sidebar')) showWindow('sidebar');
    else dispatch({type: 'open', tile: 'sidebar'});
  }, [revealSidebarRequest, dispatch, showWindow, windows]);

  const runWorkspaceAction = useCallback((command: WorkspaceShortcutId, source?: Tile) => {
    // Session navigation can update a detached view in place. Main-window
    // controls need to be brought forward unless search belongs to the sidebar.
    if (source && (command === 'keymap.show' || (command === 'sidebar.search' && !windows.has('sidebar')))) window.focus();
    runWorkspaceCommand(command);
  }, [runWorkspaceCommand, windows]);

  const handleLayoutCommand = useCallback((command: LayoutShortcutId) => {
    if (resetFrom) return;
    if (command === 'layout.lock.toggle') {
      toggleLock();
      return;
    }
    if (command === 'panel.agents') {
      if (windows.has('agents')) showWindow('agents');
      else if (layout && !compact) {
        dispatch({type: 'open', tile: 'agents'});
        requestAnimationFrame(() => document.getElementById(tabId('agents'))?.focus());
      }
      return;
    }
    if (!layout || compact) return;
    if (command === 'sidebar.toggle') {
      if (windows.has('sidebar')) {
        showWindow('sidebar');
        return;
      }
      const sidebarPane = allPanes.find(pane => pane.tabs.includes('sidebar'));
      const sidebarShownInline = Boolean(
        sidebarPane && sidebarPane.active === 'sidebar' && (!maximized || maximized.id === sidebarPane.id),
      );
      if (sidebarShownInline) {
        if (!locked && allPanes.length > 1) {
          dispatch({type: 'hide', pane: sidebarPane!.id});
          refocusTab();
        }
      } else {
        dispatch({type: 'open', tile: 'sidebar'});
      }
      return;
    }
    const splitSide = splitCommandSides[command];
    if (splitSide) {
      const focusedPane = allPanes.find(pane => pane.id === layout.focus);
      if (focusedPane) requestSplit(focusedPane, splitSide);
      return;
    }
    const focusDirection = focusCommandDirections[command];
    if (focusDirection) {
      const targetPane = adjacentPaneInDirection(maximized ?? layout.root, layout.focus, focusDirection);
      if (targetPane) {
        dispatch({type: 'focus', pane: targetPane});
        refocusTab();
      }
    }
  }, [allPanes, compact, dispatch, layout, locked, maximized, requestSplit, resetFrom, showWindow, toggleLock, windows]);

  useEffect(() => {
    function register(owner: Window, location: PickerLocation) {
      function onKeyDown(event: globalThis.KeyboardEvent) {
        const match = matchShortcut(event, {
          platform: owner.navigator.platform, dialogOpen: !location.source && workspaceDialogOpen, workspacePage: workspacePage.current,
          commandPalette: picker?.kind === 'commands' ? pickerDialog.current : undefined, sessionsPicker: sessionsPicker?.current,
        });
        if (!match || match.scope === 'conversation') return;
        if (match.scope === 'workspace') {
          if (location.source && dialogOpen) return;
          event.preventDefault();
          runWorkspaceAction(match.id, location.source);
          return;
        }
        if ((!location.source && dialogOpen) || resetFrom) return;
        if (workspaceDialogOpen && (match.id === 'palette.toggle' || match.id === 'panel.catalog')) return;
        event.preventDefault();
        if (match.id === 'palette.toggle') {
          if (picker?.kind === 'commands' && picker.root === location.root) {
            pickerDialog.current?.close();
            setPicker(undefined);
          } else {
            setPicker({...location, kind: 'commands'});
          }
        } else if (match.id === 'panel.catalog') {
          setPicker({...location, kind: 'catalog'});
        } else {
          handleLayoutCommand(match.id);
        }
      }
      owner.addEventListener('keydown', onKeyDown);
      return () => owner.removeEventListener('keydown', onKeyDown);
    }

    const cleanups = [register(window, {})];
    for (const [source, {popup, root}] of windows) cleanups.push(register(popup, {source, root}));
    return () => { for (const cleanup of cleanups) cleanup(); };
  }, [dialogOpen, handleLayoutCommand, picker, resetFrom, runWorkspaceAction, sessionsPicker, windows, workspaceDialogOpen, workspacePage]);

  useLayoutEffect(() => {
    if (!commandsRef) return;
    commandsRef.current = {
      openCommandPalette(owner) {
        if (dialogOpen || resetFrom) return;
        if (owner === document) {
          setPicker({kind: 'commands'});
          return;
        }
        for (const [source, {root}] of windows) {
          if (root.ownerDocument === owner) {
            setPicker({kind: 'commands', source, root});
            return;
          }
        }
      },
      openTile(tile) {
        if (windows.has(tile)) showWindow(tile);
        else dispatch({type: 'open', tile});
      },
      closeTile(tile) {
        if (locked || !canClose) return;
        if (windows.has(tile)) redock(tile);
        dispatch({type: 'close', tile});
        refocusTab();
      },
      focusTile(tile) {
        if (windows.has(tile)) {
          showWindow(tile);
          return true;
        }
        const pane = allPanes.find(candidate => candidate.tabs.includes(tile));
        if (!pane) return false;
        dispatch({type: 'select', pane: pane.id, tile});
        return true;
      },
      closeActiveTile() {
        if (!layout || locked || !canClose) return;
        const pane = allPanes.find(candidate => candidate.id === layout.focus);
        if (!pane) return;
        if (windows.has(pane.active)) redock(pane.active);
        dispatch({type: 'close', tile: pane.active});
        refocusTab();
      },
      maximizeActivePane() {
        if (!layout || locked) return;
        if (allPanes.length > 1 || layout.maximized) {
          dispatch({type: 'maximize', pane: layout.focus});
          refocusTab();
        }
      },
      resetLayout() {
        if (locked) return;
        closeAll();
        setDetachError(undefined);
        dispatch({type: 'reset'});
      },
      runLayoutCommand: handleLayoutCommand,
      applyLayout(next) {
        closeAll();
        setDetachError(undefined);
        replaceLayout(next);
      },
      snapshot,
    };
    return () => { commandsRef.current = null; };
  }, [allPanes, canClose, closeAll, commandsRef, dialogOpen, dispatch, handleLayoutCommand, layout, locked, redock, replaceLayout, resetFrom, showWindow, snapshot, windows]);

  if (!layout) return <section className="tile-workbench" ref={workbench} aria-label="Tile workspace" aria-busy="true" />;

  function cancelReset(arrangeId: string) {
    const closingFocus = document.activeElement;
    setResetFrom(undefined);
    requestAnimationFrame(() => {
      const active = document.activeElement;
      // The dialog may already have returned focus and the user moved on.
      if (active !== document.body && active !== closingFocus) return;
      workbench.current?.querySelector<HTMLButtonElement>(`button[popovertarget="${CSS.escape(arrangeId)}"]`)?.focus();
    });
  }
  function confirmReset() {
    setResetFrom(undefined);
    closeAll();
    setDetachError(undefined);
    dispatch({type: 'reset'});
    // The dialog may restore focus to a surviving pane as it unmounts.
    requestAnimationFrame(() => document.getElementById(tabId('chat'))?.focus());
  }
  function closeDetached(tile: Tile) {
    if (windows.has(tile)) redock(tile);
  }
  function closeTile(tile: Tile) {
    closeDetached(tile);
    dispatch({type: 'close', tile});
    if ((tile === 'files' || tile === 'terminal' || tile === 'diff') && placed.has('chat')
      && allPanes.some(pane => pane.active === tile)) {
      dispatch({type: 'open', tile: 'chat'});
      requestAnimationFrame(() => workbench.current?.querySelector<HTMLTextAreaElement>(messageSelector)?.focus());
      return;
    }
    refocusTab();
  }
  function finishDrag() {
    drag.current = null;
    setDrop(undefined);
  }
  function startDrag(event: ReactDragEvent<HTMLButtonElement>, pane: string, tile: Tile | null) {
    drag.current = {pane, tile};
    event.dataTransfer.effectAllowed = 'move';
    event.dataTransfer.setData('application/x-omgui-tile', tile ?? pane);
  }
  function selectWithKey(event: KeyboardEvent<HTMLButtonElement>, pane: Pane, index: number) {
    if (event.ctrlKey || event.metaKey || event.altKey) return;
    if (event.key === 'Delete' && canClose && !locked) {
      event.preventDefault();
      closeTile(pane.tabs[index]);
      return;
    }
    const count = pane.tabs.length;
    const next = event.key === 'ArrowLeft' ? (index + count - 1) % count
      : event.key === 'ArrowRight' ? (index + 1) % count
      : event.key === 'Home' ? 0 : event.key === 'End' ? count - 1 : undefined;
    if (next === undefined) return;
    event.preventDefault();
    const tile = pane.tabs[next];
    dispatch({type: 'select', pane: pane.id, tile});
    document.getElementById(tabId(tile))?.focus();
  }
  function body(tile: Tile) {
    return windows.has(tile)
      ? <DetachedPlaceholder tile={tile} title={titleFor(tile)} locked={locked} tabbed={!compact}
        onShow={() => showWindow(tile)} onReturn={() => redock(tile)} />
      : <TileSlot tile={tile} mount={mountFor(tile)} tabbed={!compact} />;
  }
  function userBody(tile: UserTileInstance) {
    const id = instanceIds.get(tile)!;
    const definition = definitionsById.get(id);
    if (author.status === 'ready' && definition) return renderUserTile(tile, definition);
    const missing = unavailableById.get(id);
    const loading = author.status === 'loading';
    const last = !canClose && allPanes[0].active === tile;
    return <VStack className="tile-placeholder" align="center" justify="center" gap={3} padding={3} style={{overflowWrap: 'anywhere'}}>
      <Text role="status">{loading ? 'Loading user tiles…'
        : author.status === 'error' ? 'Could not load user tiles for this profile.'
        : missing ? `Script missing for “${missing.title}”.`
        : `The tile definition “${id}” is not available in this profile.`}</Text>
      {missing && <Text>Restore <code style={{whiteSpace: 'pre-wrap'}}>{missing.scriptPath}</code> in this profile, then choose Reload tile catalog.</Text>}
      {!loading && <HStack wrap="wrap" justify="center" gap={2}>
        <Button label={author.status === 'error' ? 'Retry loading user tiles' : 'Reload tile catalog'} size="sm" onClick={author.retry} />
        <Button label="Manage tiles" size="sm" onClick={() => {
          if (windows.has(tile)) window.focus();
          author.open();
        }} />
        {!locked && <Button label={last ? 'Replace with Chat' : 'Remove tile'} size="sm" onClick={() => {
          if (last) {
            closeDetached(tile);
            dispatch({type: 'replace', pane: allPanes[0].id, tile: 'chat'});
            refocusTab();
          } else closeTile(tile);
        }} />}
      </HStack>}
    </VStack>;
  }
  function renderGrid(tree: Tree): ReactNode {
    if (tree.type === 'split') return <SplitView key={tree.id} split={tree} dispatch={dispatch} locked={locked}>
      {renderGrid(tree.first)}{renderGrid(tree.second)}
    </SplitView>;
    const pane = tree;
    const addId = `workbench-add-${pane.id}`;
    const arrangeId = `workbench-arrange-${pane.id}`;
    const canSplit = canSplitPane(pane);
    const isDetached = windows.has(pane.active);
    const windowLabel = isDetached ? 'Reattach here' : 'Open in a window';
    const maximizeLabel = allPanes.length > 1 || maximized ? (maximized ? 'Restore pane' : 'Maximize pane') : undefined;
    const reveal = docked.filter(tile => tile !== pane.active).map(tile => {
      const choice = choiceFor(tile);
      if (!isBuiltinTile(tile)) choice.label = `Reveal ${choice.label}`;
      return choice;
    });
    const editDefinition = !isBuiltinTile(pane.active) && author.status === 'ready'
      ? definitionsById.get(instanceIds.get(pane.active)!)?.id : undefined;
    function toggleWindow() {
      if (isDetached) redock(pane.active);
      else setDetachError(open(pane.active, titleFor(pane.active)) ? undefined : pane.active);
    }
    const paneDrop = drop?.pane === pane.id ? drop : undefined;
    return <section key={pane.id} className="tile-pane" data-pane={pane.id} data-active-tile={pane.active}
      data-focused={pane.id === focus} data-drop={paneDrop?.before ? undefined : paneDrop?.zone}>
      <header className="tile-toolbar">
        <section className="tile-bar">
          <IconButton label="Arrange layout" icon={locked ? 'lock' : 'drag'} popover={arrangeId}
            draggable={!locked && !maximized && allPanes.length > 1} onDragStart={event => startDrag(event, pane.id, null)} onDragEnd={finishDrag} />
          <section className="tile-tabs" role="tablist" aria-label={`${titleFor(pane.active)} pane tiles`} onWheel={event => {
            if (Math.abs(event.deltaY) > Math.abs(event.deltaX) && event.currentTarget.scrollWidth > event.currentTarget.clientWidth) {
              event.currentTarget.scrollLeft += event.deltaY * (event.deltaMode === 1 ? 16 : 1);
            }
          }}>
            {pane.tabs.map((tile, index) => <section className="tile-tab-group" key={tile} role="presentation" data-tab={tile}
              data-insert-before={paneDrop?.before === tile || undefined}>
              <button type="button" className="tile-tab" id={tabId(tile)} role="tab" aria-selected={pane.active === tile}
                data-tile={tile} aria-controls={panelId(tile)} tabIndex={pane.active === tile ? 0 : -1}
                draggable={!locked} onDragStart={event => startDrag(event, pane.id, tile)} onDragEnd={finishDrag}
                onClick={() => dispatch({type: 'select', pane: pane.id, tile})} onKeyDown={event => selectWithKey(event, pane, index)}>
                <Glyph name={isBuiltinTile(tile) ? TILE_CATALOG[tile].icon : 'script'} />
                <span className="tile-tab-title" title={titleFor(tile)}>{titleFor(tile)}</span>
              </button>
              {!locked && <IconButton label={`Close ${titleFor(tile)}`} icon="close" disabled={!canClose} onClick={() => closeTile(tile)} />}
            </section>)}
          </section>
          {!locked && <section className="tile-actions" aria-label="Pane controls">
            <IconButton label="Add tile" icon="plus" popover={addId} />
            {pane.active !== 'blank' && <IconButton label={windowLabel} icon="externalLink" onClick={toggleWindow} />}
            {maximizeLabel && <IconButton label={maximizeLabel} icon={maximized ? 'restore' : 'maximize'} onClick={() => {
              dispatch({type: 'maximize', pane: pane.id});
              refocusTab();
            }} />}
          </section>}
        </section>
        <ArrangeMenu id={arrangeId} pane={pane} panes={allPanes} available={available} reveal={reveal} hidden={hidden}
          locked={locked} canAdd={canAdd} canSplit={canSplit} canClose={canClose} dispatch={dispatch} windowLabel={windowLabel} maximizeLabel={maximizeLabel}
          titleFor={titleFor} choiceFor={choiceFor} author={author} editDefinition={editDefinition}
          openTemplates={openTemplates}
          splitRequest={splitRequest?.pane === pane.id ? splitRequest : undefined} takeSplitRequest={takeSplitRequest}
          closeDetached={closeDetached} onClose={closeTile} onWindow={toggleWindow} onRequestReset={() => setResetFrom(arrangeId)} />
        {!locked && <AddMenu id={addId} pane={pane} available={available} reveal={reveal} hidden={hidden} canAdd={canAdd}
          canSplit={canSplit} titleFor={titleFor} dispatch={dispatch} author={author} onSplit={side => requestSplit(pane, side, addId)} />}
      </header>
      {detachError === pane.active && <Text role="status" className="tile-error">Could not open {titleFor(pane.active)} in a window.</Text>}
      {body(pane.active)}
      {pane.tabs.filter(tile => tile !== pane.active).map(tile =>
        <section key={tile} hidden id={panelId(tile)} role="tabpanel" aria-labelledby={tabId(tile)} />)}
    </section>;
  }

  function pickerActions(request: PickerRequest, state: LayoutState): PickerAction[] {
    const {root, source} = request;
    const focusedPane = allPanes.find(pane => pane.id === state.focus)!;
    const sourcePane = source && (allPanes.find(pane => pane.tabs.includes(source)) ?? hidden.find(pane => pane.tabs.includes(source)));
    const pane = sourcePane || focusedPane;
    const actions: PickerAction[] = [];

    if (request.kind === 'commands') {
      if (composerActions) actions.push(...composerActions);
      const platform = root?.ownerDocument.defaultView?.navigator.platform ?? navigator.platform;
      for (const entry of KEYMAP) {
        const {id, label, scope} = entry;
        if (scope === 'conversation' || id === 'palette.toggle') continue;
        if (scope === 'workspace') {
          actions.push({id, label, description: formatShortcut(entry.keys, platform), run: () => runWorkspaceAction(id, source)});
          continue;
        }
        const direction = focusCommandDirections[id];
        const isAvailable = id === 'panel.catalog' || id === 'layout.lock.toggle'
          || id === 'panel.agents' && (windows.has('agents') || !compact && (docked.includes('agents') || !locked && (placed.has('agents') || canAdd)))
          || !compact && (id === 'sidebar.toggle' || !!splitCommandSides[id] && !locked && canSplitPane(focusedPane)
            || direction && adjacentPaneInDirection(maximized ?? state.root, focusedPane.id, direction));
        if (!isAvailable) continue;
        actions.push({id, label, description: formatShortcut(entry.keys, platform), run: () => {
          if (id === 'panel.catalog') setPicker({...request, kind: 'catalog'});
          else {
            if (source && (splitCommandSides[id] || focusCommandDirections[id])) window.focus();
            handleLayoutCommand(id);
          }
        }});
      }
      if (!locked && !compact) {
        if (canClose) {
          const tile = source ?? pane.active;
          actions.push({id: 'tile.close', label: `Close ${titleFor(tile)}`, run: () => {
            window.focus();
            closeTile(tile);
          }});
        }
        if (allPanes.includes(pane) && (allPanes.length > 1 || maximized)) {
          actions.push({id: 'tile.maximize', label: maximized === pane ? 'Restore pane' : 'Maximize pane', run: () => {
            window.focus();
            dispatch({type: 'maximize', pane: pane.id});
            refocusTab();
          }});
        }
        actions.push({id: 'layout.templates', label: 'Layout templates', description: 'New profile', run: () => {
          window.focus();
          openTemplates();
        }});
        actions.push({id: 'layout.reset', label: 'Reset layout', run: () => {
          window.focus();
          setResetFrom(`workbench-arrange-${focusedPane.id}`);
        }});
      }
    }

    const commands = request.kind === 'commands';
    function addPlacedTile(tile: Tile, isHidden: boolean) {
      if (tile === 'blank' && request.kind === 'catalog') return;
      const detached = windows.has(tile);
      if (!detached && (compact && tile !== 'chat' || isHidden && locked)) return;
      const title = titleFor(tile);
      actions.push({id: tile, label: commands ? `Open ${title} tile` : title, description: detached ? 'Detached' : isHidden ? 'Hidden' : 'In layout', run: () => {
        if (detached) {
          showWindow(tile);
        } else {
          dispatch({type: 'open', tile});
          window.focus();
          refocusTab();
        }
      }});
    }
    for (const owner of allPanes) for (const tile of owner.tabs) addPlacedTile(tile, false);
    for (const owner of hidden) for (const tile of owner.tabs) addPlacedTile(tile, true);
    if (!locked && !compact && canAdd) for (const choice of available) {
      actions.push({id: choice.key, label: commands ? `Open ${choice.label} tile` : choice.label, description: 'Add tile', run: () => {
        if (!allPanes.includes(pane)) dispatch({type: 'restore', pane: pane.id});
        dispatch({type: 'open', pane: pane.id, tile: makeTile(choice)});
        window.focus();
        refocusTab();
      }});
    }
    if (author.status === 'error') actions.push({id: 'catalog.retry', label: 'Retry loading user tiles', run: author.retry});
    actions.push(
      {id: 'catalog.create', label: 'Create tile', run: () => { window.focus(); author.open({mode: 'create'}); }},
      {id: 'catalog.manage', label: 'Manage tiles', run: () => { window.focus(); author.open(); }},
    );
    return actions;
  }

  const activePicker = picker && (!picker.source || windows.get(picker.source)?.root === picker.root) ? picker : undefined;
  const pickerBody = activePicker && <CommandPicker key={activePicker.kind}
    title={activePicker.kind === 'commands' ? 'Command palette' : 'Tile catalog'} actions={pickerActions(activePicker, layout)}
    dialog={pickerDialog} onDismiss={() => setPicker(undefined)} />;

  return <section className="tile-workbench" ref={workbench} aria-label="Tile workspace" data-compact={compact} data-locked={locked}>
    {compact ? body('chat') : renderGrid(maximized ?? layout.root)}
    {resetFrom && <Dialog aria-label="Reset layout?" isOpen purpose="info" width="min(90vw, 27rem)"
      onOpenChange={open => { if (!open) cancelReset(resetFrom); }}>
      <VStack gap={3}>
        <DialogHeader title="Reset layout?" />
        <Text as="p">Restore the default pane, tab, and divider arrangement? Any detached tile windows will close.</Text>
        <HStack gap={2} hAlign="end">
          <Button ref={cancelResetButton} label="Cancel" variant="ghost" onClick={() => cancelReset(resetFrom)} />
          <Button label="Reset layout" variant="destructive" onClick={confirmReset} />
        </HStack>
      </VStack>
    </Dialog>}
    {Array.from(windows, ([tile, record]) => {
      const title = titleFor(tile);
      return <DetachedTile key={tile} tile={tile} window={title === record.title ? record : {...record, title}} mount={mountFor(tile)}
        onReturn={() => redock(tile)} locked={locked} />;
    })}
    {activePicker?.root ? createPortal(pickerBody, activePicker.root) : pickerBody}
    {BUILTIN_TILES.map(tile => visible.has(tile) || visited.has(tile) ? createPortal(
      tile === 'blank' ? <VStack className="tile-placeholder" align="center" justify="center" gap={2}>
        {locked ? <Text>Unlock the layout to add a tile.</Text>
          : <Button label="Choose a tile" onClick={() => setPicker({kind: 'catalog'})} />}
      </VStack> : <BuiltinTileContent tile={tile} shown={visible.has(tile)} visible={visible} detached={windows.has(tile)} tiles={tiles} />,
      mountFor(tile), tile) : null)}
    {Array.from(visible, tile => isBuiltinTile(tile) ? null : createPortal(userBody(tile), mountFor(tile), tile))}
  </section>;
}
