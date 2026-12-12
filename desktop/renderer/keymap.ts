export type KeyModifier = 'primary' | 'ctrl' | 'alt' | 'shift' | 'meta';
export type ShortcutScope = 'workspace' | 'layout' | 'conversation';

export interface KeyChord {
  readonly key: string;
  readonly code?: string;
  readonly modifiers: readonly KeyModifier[];
}

export interface KeymapEntry<Id extends string = string, Scope extends ShortcutScope = ShortcutScope> {
  readonly id: Id;
  readonly label: string;
  readonly keys: KeyChord;
  readonly scope: Scope;
  /** True when the shortcut should still fire while an editable input or terminal is focused. */
  readonly global: boolean;
}

function alphanumericCode(key: string): string | undefined {
  if (/^[a-z]$/.test(key)) return `Key${key.toUpperCase()}`;
  if (/^[0-9]$/.test(key)) return `Digit${key}`;
  return undefined;
}

function shortcut<Scope extends ShortcutScope, Id extends string>(
  scope: Scope, id: Id, label: string, key: string, modifiers: readonly KeyModifier[], global = true,
): KeymapEntry<Id, Scope> {
  const code = key === '/' ? 'Slash' : alphanumericCode(key) ?? key;
  return {id, label, keys: {key, code, modifiers}, scope, global};
}

const directions = [
  {side: 'left', key: 'ArrowLeft', focus: 'to the left'},
  {side: 'right', key: 'ArrowRight', focus: 'to the right'},
  {side: 'up', key: 'ArrowUp', focus: 'above'},
  {side: 'down', key: 'ArrowDown', focus: 'below'},
] as const;

const paneShortcuts = [
  ...directions.map(({side, key}) =>
    shortcut('layout', `tile.split.${side}` as const, `Split focused pane ${side}`, key, ['primary'], false)),
  ...directions.map(({side, key, focus}) =>
    shortcut('layout', `tile.focus.${side}` as const, `Focus pane ${focus}`, key, ['ctrl', 'alt'])),
];

export const KEYMAP = [
  shortcut('workspace', 'session.new', 'New session', 'n', ['primary']),
  shortcut('workspace', 'session.next', 'Next session', 'Tab', ['ctrl']),
  shortcut('workspace', 'session.previous', 'Previous session', 'Tab', ['ctrl', 'shift']),
  shortcut('workspace', 'session.first', 'First visible session', '1', ['primary']),
  shortcut('workspace', 'project.next', 'First session in next project', 'PageDown', ['primary']),
  shortcut('workspace', 'project.previous', 'First session in previous project', 'PageUp', ['primary']),
  shortcut('workspace', 'sidebar.search', 'Search sessions', 'f', ['primary', 'shift']),
  shortcut('workspace', 'keymap.show', 'Keyboard shortcuts', '/', ['primary']),
  shortcut('workspace', 'composer.focus', 'Focus the composer', 'l', ['primary']),
  // TileWorkbench dispatches layout commands in both main and detached windows.
  shortcut('layout', 'palette.toggle', 'Command palette', 'k', ['primary'], false),
  shortcut('layout', 'panel.catalog', 'Open tile catalog', 'p', ['primary', 'shift'], false),
  shortcut('layout', 'panel.agents', 'Open Live Agents', 'a', ['alt']),
  shortcut('layout', 'layout.lock.toggle', 'Lock or unlock tile layout', 'l', ['primary', 'shift']),
  shortcut('layout', 'sidebar.toggle', 'Hide or show sidebar', 'b', ['primary']),
  ...paneShortcuts,
  shortcut('conversation', 'conversation.find', 'Find in conversation', 'f', ['primary']),
] as const;

export function isPaneShortcut(id: string): id is (typeof paneShortcuts)[number]['id'] {
  return paneShortcuts.some(entry => entry.id === id);
}

// Note: Tab / Shift+Tab focus traversal (focus.next / focus.previous) is handled natively by the browser.

export type ShortcutEntry = (typeof KEYMAP)[number];
export type ShortcutId = ShortcutEntry['id'];
export type WorkspaceShortcutId = Extract<ShortcutEntry, {scope: 'workspace'}>['id'];
export type LayoutShortcutId = Extract<ShortcutEntry, {scope: 'layout'}>['id'];

export interface ShortcutDialog {
  getClientRects?(): {readonly length: number};
  matches?(selector: string): boolean;
  readonly parentElement?: ShortcutTarget | null;
}

/** The parts of a DOM document the dialog guard reads; tests supply plain objects. */
export interface ShortcutDocument {
  querySelector?(selector: string): unknown;
  querySelectorAll?(selector: string): ArrayLike<ShortcutDialog>;
}

export interface ShortcutTarget extends ShortcutDocument {
  readonly tagName?: string;
  readonly isContentEditable?: boolean;
  readonly nodeType?: number;
  closest?(selector: string): unknown;
  readonly ownerDocument?: ShortcutDocument | null;
}

export interface ShortcutEvent {
  readonly key: string;
  readonly code?: string;
  readonly ctrlKey: boolean;
  readonly metaKey: boolean;
  readonly shiftKey: boolean;
  readonly altKey: boolean;
  readonly repeat: boolean;
  readonly isComposing: boolean;
  readonly defaultPrevented: boolean;
  readonly keyCode?: number;
  readonly target?: EventTarget | ShortcutTarget | null;
}

export interface MatchShortcutOptions {
  readonly platform?: string;
  readonly dialogOpen?: boolean;
  readonly workspacePage?: ShortcutDialog | null;
  readonly commandPalette?: ShortcutDialog | null;
  /** The compact Sessions picker; only `session.first` passes it, from inside it. */
  readonly sessionsPicker?: ShortcutDialog | null;
}

export function isMacPlatform(platform: string): boolean {
  return /^(?:mac|darwin)/i.test(platform);
}

const keyLabels: Record<string, readonly [other: string, mac: string]> = {
  ArrowUp: ['Up', '↑'],
  ArrowDown: ['Down', '↓'],
  ArrowLeft: ['Left', '←'],
  ArrowRight: ['Right', '→'],
  PageUp: ['PageUp', '⇞'],
  PageDown: ['PageDown', '⇟'],
  Tab: ['Tab', '⇥'],
};

const CTRL = 1, ALT = 2, SHIFT = 4, META = 8;

function chordModifiers(chord: KeyChord, mac: boolean): number {
  let mask = 0;
  for (const modifier of chord.modifiers) {
    switch (modifier) {
      case 'primary': mask |= mac ? META : CTRL; break;
      case 'ctrl': mask |= CTRL; break;
      case 'alt': mask |= ALT; break;
      case 'shift': mask |= SHIFT; break;
      case 'meta': mask |= META; break;
    }
  }
  return mask;
}

/** Formats a shortcut chord for display in the current platform's notation. */
export function formatShortcut(keys: KeyChord, platform = ''): string {
  const mac = isMacPlatform(platform);
  const modifiers = chordModifiers(keys, mac);

  let out = '';
  if (modifiers & CTRL) out += mac ? '⌃' : 'Ctrl+';
  if (modifiers & ALT) out += mac ? '⌥' : 'Alt+';
  if (modifiers & SHIFT) out += mac ? '⇧' : 'Shift+';
  if (modifiers & META) out += mac ? '⌘' : 'Super+';

  const named = keyLabels[keys.key];
  if (named) return out + (mac ? named[1] : named[0]);
  return out + (keys.key.length === 1 ? keys.key.toUpperCase() : keys.key);
}

// An open popover blocks shortcuts only when it is a modal or picker layer: a native light-dismiss
// popover, or a manual one that is a dialog, menu, listbox, Astryx popover or trigger menu. Open
// popovers that take no input stay out: Astryx's ToastViewport keeps its unlabelled `popover="manual"`
// shell shown for as long as it is mounted, tooltips, and exit copies left `inert` or `aria-hidden`.
const pickerRoles = '[role="dialog"], [role="alertdialog"], [role="menu"], [role="listbox"]';
const openPopoverSelector =
  `[popover]:popover-open:is([popover="auto"], [popover=""], ${pickerRoles}, :has(${pickerRoles}), ` +
  '.astryx-popover, .astryx-trigger-menu)' +
  ':not([role="tooltip"], .astryx-tooltip, [inert], [aria-hidden="true"])';
const targetOverlaySelector =
  `${openPopoverSelector}, dialog, [role="dialog"], [role="alertdialog"], .astryx-dialog, .astryx-popover:not(.astryx-tooltip)`;
// Astryx keeps closed popups (e.g. the composer's model and role pickers) in the DOM without any
// attribute marking them closed, so a document match only counts when the element is rendered.
const documentDialogSelector =
  'dialog[open], [role="dialog"]:not([popover]):not([hidden]):not([aria-hidden="true"]), ' +
  '[role="alertdialog"]:not([hidden]):not([aria-hidden="true"]), ' +
  '.astryx-popover:not(.astryx-tooltip):not([hidden]):not([aria-hidden="true"])';
const editableOrTerminalSelector =
  '[contenteditable=""], [contenteditable="true"], [contenteditable="plaintext-only"], ' +
  '.terminal-output, .terminal-command, [data-terminal], .xterm';

function asShortcutTarget(target: ShortcutEvent['target']): ShortcutTarget | null {
  return target && typeof target === 'object' ? (target as ShortcutTarget) : null;
}

function openDialogIn(doc: ShortcutDocument, ignoredDialog: ShortcutDialog | null | undefined): boolean {
  // Astryx keeps an empty zero-sized layer-root popover open for the whole session, and it may hold
  // closed pickers, so an open popover only counts when it is rendered. A candidate without layout
  // information (a test double) still counts as open. A document that lists no match can still
  // answer a single query.
  const popovers = doc.querySelectorAll?.(openPopoverSelector);
  if (popovers?.length) {
    for (let i = 0; i < popovers.length; i++) {
      if ((popovers[i]!.getClientRects?.().length ?? 1) > 0) return true;
    }
  } else if (doc.querySelector?.(openPopoverSelector)) {
    return true;
  }
  // A candidate without layout information (a test double) counts as open.
  const dialogs = doc.querySelectorAll?.(documentDialogSelector);
  if (!dialogs) return false;
  for (let i = 0; i < dialogs.length; i++) {
    const node = dialogs[i]!;
    if (node !== ignoredDialog && (node.getClientRects?.().length ?? 1) > 0) return true;
  }
  return false;
}

function isDialogOrPickerOpen(
  target: ShortcutEvent['target'],
  ignoredDialog: ShortcutDialog | null | undefined,
): boolean {
  const element = asShortcutTarget(target);
  if (!element) return false;
  const closestOverlay = element.closest?.(targetOverlaySelector);
  if (closestOverlay) {
    if (closestOverlay !== ignoredDialog) return true;
    // Skipping one dialog must not skip an open popover or another overlay above it.
    if (ignoredDialog?.matches?.(openPopoverSelector) || ignoredDialog?.parentElement?.closest?.(targetOverlaySelector)) {
      return true;
    }
  }
  const doc = element.ownerDocument ?? (typeof element.querySelector === 'function' ? element : null);
  return doc ? openDialogIn(doc, ignoredDialog) : false;
}

function isEditableOrTerminalTarget(target: ShortcutEvent['target']): boolean {
  const element = asShortcutTarget(target);
  if (!element) return false;
  const tag = element.tagName?.toUpperCase();
  if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT' || element.isContentEditable) {
    return true;
  }
  return typeof element.closest === 'function' && Boolean(element.closest(editableOrTerminalSelector));
}

function eventModifiers(event: ShortcutEvent): number {
  return (event.ctrlKey ? CTRL : 0) | (event.altKey ? ALT : 0) |
    (event.shiftKey ? SHIFT : 0) | (event.metaKey ? META : 0);
}

function matchesChord(event: ShortcutEvent, modifiers: number, chord: KeyChord, mac: boolean): boolean {
  if (modifiers !== chordModifiers(chord, mac)) return false;
  if (chord.code && event.code === chord.code) return true;
  if (chord.key.length === 1) return event.key.toLowerCase() === chord.key.toLowerCase();
  return event.key === chord.key;
}

/** Matches a keyboard event against the unified keymap, enforcing composition, dialog, and input/terminal guards. */
export function matchShortcut(event: ShortcutEvent, options: MatchShortcutOptions = {}): ShortcutEntry | null {
  if (event.defaultPrevented || event.repeat || event.isComposing || event.keyCode === 229) {
    return null;
  }
  const mac = isMacPlatform(options.platform ?? '');
  const modifiers = eventModifiers(event);
  let restrictedTarget: boolean | undefined;
  for (const entry of KEYMAP) {
    if (!matchesChord(event, modifiers, entry.keys, mac)) continue;
    // The palette chord can close its own dialog, and the first-session chord works in the compact
    // Sessions picker, each only from a target whose nearest overlay is exactly that dialog.
    const exception = entry.id === 'palette.toggle' ? options.commandPalette
      : entry.id === 'session.first' ? options.sessionsPicker : undefined;
    const exceptionDialog = exception && asShortcutTarget(event.target)?.closest?.(targetOverlaySelector) === exception
      ? exception : undefined;
    if (options.dialogOpen && !(entry.id === 'session.first' && exceptionDialog)) return null;
    // macOS Option transforms letter keys into text, e.g. Option+A types å.
    const optionText = mac && event.altKey && !event.ctrlKey && !event.metaKey &&
      entry.keys.key.length === 1 && event.key.toLowerCase() !== entry.keys.key;
    if (!exceptionDialog && (!entry.global || optionText) &&
      (restrictedTarget ??= isEditableOrTerminalTarget(event.target))) continue;
    const ignoredDialog = entry.id === 'composer.focus' ? options.workspacePage : exceptionDialog;
    return isDialogOrPickerOpen(event.target, ignoredDialog) ? null : entry;
  }
  return null;
}

const namedKeys: Readonly<Record<string, readonly [key: string, code: string]>> = {
  enter: ['Enter', 'Enter'], tab: ['Tab', 'Tab'], space: [' ', 'Space'], escape: ['Escape', 'Escape'],
  backspace: ['Backspace', 'Backspace'], delete: ['Delete', 'Delete'],
  ...Object.fromEntries(directions.map(({side, key}) => [side, [key, key]])),
  home: ['Home', 'Home'], end: ['End', 'End'], pageup: ['PageUp', 'PageUp'], pagedown: ['PageDown', 'PageDown'],
  ...Object.fromEntries(Array.from({length: 12}, (_, i) => [`f${i + 1}`, [`F${i + 1}`, `F${i + 1}`]])),
};
const modifierNames: Readonly<Record<string, KeyModifier>> = {
  ctrl: 'ctrl', shift: 'shift', alt: 'alt', cmd: 'meta', super: 'meta', logo: 'meta', primary: 'primary',
};

/** Parses a profile button shortcut such as `ctrl+shift+r`. */
export function parseShortcut(text: string): KeyChord | null {
  const parts = text.split('+').map(part => part.trim());
  const last = parts.pop();
  if (!last) return null;
  const modifiers: KeyModifier[] = [];
  for (const part of parts) {
    const modifier = modifierNames[part.toLowerCase()];
    if (!modifier) return null;
    if (!modifiers.includes(modifier)) modifiers.push(modifier);
  }
  const named = namedKeys[last.toLowerCase()];
  if (named) return {key: named[0], code: named[1], modifiers};
  if ([...last].length !== 1) return null;
  const key = last.toLowerCase();
  const code = alphanumericCode(key);
  return code ? {key, code, modifiers} : {key, modifiers};
}

/** Whether two chords press the same keys on this platform. */
export function sameShortcut(a: KeyChord, b: KeyChord, platform = ''): boolean {
  const mac = isMacPlatform(platform);
  return chordModifiers(a, mac) === chordModifiers(b, mac) &&
    (a.code && b.code ? a.code === b.code : a.key.toLowerCase() === b.key.toLowerCase());
}

/** The built-in shortcut that already uses `chord`, if any; built-ins win over profile buttons. */
export function builtinShortcutFor(chord: KeyChord, platform = ''): ShortcutEntry | undefined {
  return KEYMAP.find(entry => sameShortcut(entry.keys, chord, platform));
}

/**
 * Matches profile button shortcuts with the same guards as `matchShortcut`. A chord with
 * Ctrl, Alt or the platform key also fires in text inputs; a bare or Shift chord does not.
 */
export function matchCustomShortcut<T>(
  event: ShortcutEvent,
  bindings: readonly {readonly keys: KeyChord; readonly value: T}[],
  options: MatchShortcutOptions = {},
): T | null {
  if (event.defaultPrevented || event.repeat || event.isComposing || event.keyCode === 229) return null;
  const mac = isMacPlatform(options.platform ?? '');
  const modifiers = eventModifiers(event);
  if (KEYMAP.some(entry => matchesChord(event, modifiers, entry.keys, mac))) return null;
  const binding = bindings.find(candidate => matchesChord(event, modifiers, candidate.keys, mac));
  if (!binding || options.dialogOpen) return null;
  const global = binding.keys.modifiers.some(modifier => modifier !== 'shift');
  if (!global && isEditableOrTerminalTarget(event.target)) return null;
  return isDialogOrPickerOpen(event.target, undefined) ? null : binding.value;
}
