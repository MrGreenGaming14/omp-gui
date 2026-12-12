import type {
  SurfaceButton, SurfaceEntry, SurfaceInput, SurfaceLink, SurfaceModifiers, SurfaceMode, SurfacesSnapshot,
} from '../shared/surfaces';

/** The tab that shows the launcher instead of a surface. */
export const LAUNCHER = 'launcher';
const TAB_LABEL_CHARS = 18;
const LINE_PX = 40;
export const ZOOM = {min: 0.25, max: 4, step: 1.25} as const;

/** The surface the tile shows: the user's choice while it is open, else the first open one. */
export function activeSurface(open: readonly SurfaceEntry[], choice: string | null): SurfaceEntry | null {
  if (choice === LAUNCHER) return null;
  return open.find(entry => entry.uri === choice) ?? open[0] ?? null;
}

export function tabLabel(name: string): string {
  const chars = [...name];
  return chars.length > TAB_LABEL_CHARS ? `${chars.slice(0, TAB_LABEL_CHARS - 1).join('').trimEnd()}…` : name;
}

export function kindLabel(server: string, mode: SurfaceMode): string {
  if (server === 'browser') return 'Browser';
  if (server === 'docs' || mode === 'document') return 'Document';
  if (server === 'vm') return 'VM or desktop (VNC)';
  return server;
}

export function browserNote(snapshot: SurfacesSnapshot): {text: string; warning: boolean} {
  const {browser} = snapshot;
  if (!browser) {
    return {text: 'No Chrome or Chromium installed. Install one, or run `npx playwright install chromium`.', warning: true};
  }
  const kind = snapshot.capture === 'virtualDisplay' ? 'Headed' : 'Headless';
  const sandbox = browser.sandbox ? '' : ', without Chrome’s sandbox (this kernel restricts user namespaces)';
  return {text: `${kind} ${browser.label}${sandbox}`, warning: false};
}

export function captureNote(snapshot: SurfacesSnapshot): {text: string; warning: boolean} | null {
  if (snapshot.virtualDisplayUnavailable !== null) {
    return {text: `Virtual display unavailable: ${snapshot.virtualDisplayUnavailable}`, warning: true};
  }
  if (snapshot.capturePending) {
    return {text: 'The open browser tabs keep the current capture; new tabs use this one once they close.', warning: false};
  }
  if (snapshot.capture === 'virtualDisplay') {
    return {text: 'Each tab runs headed Chrome on its own Xvfb display, captured raw.', warning: false};
  }
  return null;
}

export interface Size {
  width: number;
  height: number;
}

export interface Placement {
  scale: number;
  x: number;
  y: number;
}

/** Where a picture of `size` sits when fitted into `box`, centered, as `object-fit: contain` puts it. */
export function placement(box: Size, size: Size): Placement | null {
  if (box.width <= 0 || box.height <= 0 || size.width <= 0 || size.height <= 0) return null;
  const scale = Math.min(box.width / size.width, box.height / size.height);
  return {scale, x: (box.width - size.width * scale) / 2, y: (box.height - size.height * scale) / 2};
}

/** A point in the box as surface pixels; outside the picture it is null unless clamped (a drag). */
export function toSurface(point: {x: number; y: number}, place: Placement, size: Size, clamp: boolean):
  {x: number; y: number} | null {
  const x = (point.x - place.x) / place.scale;
  const y = (point.y - place.y) / place.scale;
  if (x >= 0 && y >= 0 && x < size.width && y < size.height) return {x, y};
  if (!clamp) return null;
  return {x: Math.min(Math.max(x, 0), size.width - 1), y: Math.min(Math.max(y, 0), size.height - 1)};
}

export function modifiers(event: {shiftKey: boolean; ctrlKey: boolean; altKey: boolean; metaKey: boolean}): SurfaceModifiers {
  return {shift: event.shiftKey, ctrl: event.ctrlKey, alt: event.altKey, meta: event.metaKey};
}

export function mouseButton(button: number): SurfaceButton | null {
  return (['left', 'middle', 'right', 'back', 'forward'] as const)[button] ?? null;
}

/** Wheel movement in surface pixels; positive scrolls down and right, as the DOM does. */
export function wheelDelta(event: {deltaX: number; deltaY: number; deltaMode: number}, scale: number, pageHeight: number):
  {dx: number; dy: number} {
  const unit = event.deltaMode === 1 ? LINE_PX : event.deltaMode === 2 ? pageHeight : 1;
  const limit = (value: number) => Math.max(-100_000, Math.min(100_000, value * unit / scale));
  return {dx: limit(event.deltaX), dy: limit(event.deltaY)};
}

type KeyEvent = Pick<KeyboardEvent, 'key' | 'code' | 'shiftKey' | 'ctrlKey' | 'altKey' | 'metaKey'>;

/** A press that keeps a key or a mouse button down on the surface until its release. */
type Press = Extract<SurfaceInput, {pressed: boolean}>;

function heldId(input: Press): string {
  return input.kind === 'key' ? `key:${input.code}` : `button:${input.button}`;
}

/**
 * Sends a surface's input one event at a time, in order. Pointer moves that pile up
 * behind a slow send collapse into the newest, so input never lags far behind the pointer.
 * The keys and buttons it delivers are tracked so that `releaseHeld` and `close` can let
 * go of exactly what the surface holds, and no more.
 */
export class InputQueue {
  private pending: SurfaceInput[] = [];
  private readonly pressed = new Map<string, Press>();
  /** Presses the sender took: a close releases them, and never the ones it dropped. */
  private readonly started = new Set<string>();
  private point = {x: 0, y: 0};
  private modifiers: SurfaceModifiers = {shift: false, ctrl: false, alt: false, meta: false};
  private sending = false;
  private closed = false;

  constructor(
    private readonly send: (input: SurfaceInput) => Promise<void>,
    private readonly failed: (error: unknown) => void,
  ) {}

  get dragging(): boolean {
    for (const press of this.pressed.values()) if (press.kind === 'mouseButton') return true;
    return false;
  }

  /** Printable keys without a shortcut modifier type text. Only consume a keyup for a held key. */
  key(event: KeyEvent, pressed: boolean): boolean {
    const {key, code} = event;
    if (!key || key === 'Unidentified' || key === 'Dead' || key === 'Process') return false;
    const mods = modifiers(event);
    if (pressed && !mods.ctrl && !mods.alt && !mods.meta && [...key].length === 1 && !/\p{Cc}/u.test(key)) {
      return this.push({kind: 'text', text: key});
    }
    return this.push({kind: 'key', key, code, pressed, modifiers: mods});
  }

  push(input: SurfaceInput): boolean {
    if (this.closed) return false;
    if ('pressed' in input) {
      const id = heldId(input);
      if (input.pressed) this.pressed.set(id, input);
      // A missing press also suppresses late physical releases after blur or capture loss.
      else if (!this.pressed.delete(id)) return false;
    }
    // The newest pointer position and modifier state, for a release built without an event.
    if ('x' in input) this.point = input;
    if ('modifiers' in input) this.modifiers = input.modifiers;
    const last = this.pending.at(-1);
    if (input.kind === 'mouseMove' && last?.kind === 'mouseMove') this.pending[this.pending.length - 1] = input;
    else if (input.kind === 'resize' && last?.kind === 'resize') this.pending[this.pending.length - 1] = input;
    else this.pending.push(input);
    if (!this.sending) void this.drain();
    return true;
  }

  get size(): number {
    return this.pending.length;
  }

  /**
   * Lets go of the keys and buttons the surface still holds, newest press first, so a
   * click made with a shortcut down releases the button before the modifier. Only input
   * this queue accepted is released, and a second call sends nothing more.
   */
  releaseHeld(kind?: Press['kind']): void {
    if (!this.pressed.size) return;
    for (const [id, press] of [...this.pressed].reverse()) {
      if (kind && press.kind !== kind) continue;
      this.pressed.delete(id);
      if (this.closed && !this.started.has(id)) continue;
      const modifiers = this.modifiers;
      this.pending.push(press.kind === 'key'
        ? {kind: 'key', key: press.key, code: press.code, pressed: false, modifiers}
        : {kind: 'mouseButton', x: this.point.x, y: this.point.y, button: press.button, pressed: false, modifiers});
    }
    if (!this.sending && this.pending.length) void this.drain();
  }

  /**
   * Stops the queue: input the sender has not taken belongs to a surface the tile no
   * longer shows, so it is dropped. Presses the sender already took are released, along
   * with releases queued behind them, so the surface is not left holding them.
   */
  close(): void {
    if (this.closed) return;
    this.closed = true;
    // A queued up/down/up for the same code owes just the first release.
    this.pending = this.pending.filter(input =>
      'pressed' in input && !input.pressed && this.started.delete(heldId(input)));
    this.releaseHeld();
  }

  private async drain(): Promise<void> {
    this.sending = true;
    try {
      for (let input = this.pending.shift(); input; input = this.pending.shift()) {
        if ('pressed' in input) {
          const id = heldId(input);
          if (input.pressed) this.started.add(id);
          else this.started.delete(id);
        }
        try {
          await this.send(input);
        } catch (error) {
          this.failed(error);
        }
      }
    } finally {
      this.sending = false;
    }
  }
}

/**
 * Reads the session's surfaces until stopped, passing on each snapshot that changed.
 * A read is dropped when it lands after the tile stopped (a session switch or unmount),
 * so one session's surfaces never appear under another, and a failed read retries.
 */
export async function followSurfaces(
  read: (revision: string | null) => Promise<SurfacesSnapshot | null>,
  show: (snapshot: SurfacesSnapshot) => void,
  clear: () => void,
  fail: (error: unknown) => void,
  retry: () => Promise<void>,
  running: () => boolean,
): Promise<void> {
  let revision: string | null = null;
  while (running()) {
    try {
      const next = await read(revision);
      if (!running()) return;
      if (next) {
        revision = next.revision;
        show(next);
      }
      clear();
    } catch (error) {
      if (!running()) return;
      fail(error);
      revision = null;
      await retry();
    }
  }
}

export function nextZoom(zoom: number, larger: boolean): number {
  return larger ? Math.min(zoom * ZOOM.step, ZOOM.max) : Math.max(zoom / ZOOM.step, ZOOM.min);
}

/** The link under a point of a page, in page units. */
export function linkAt(links: readonly SurfaceLink[], x: number, y: number): {link: SurfaceLink; index: number} | null {
  const index = links.findIndex(link => x >= link.x && y >= link.y && x <= link.x + link.width && y <= link.y + link.height);
  return index < 0 ? null : {link: links[index]!, index};
}
