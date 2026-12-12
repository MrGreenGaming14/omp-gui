import {parseSessionId} from './sessionId';
import {requestsFor} from './request';
import {int, isPlainRecord, plainText} from './validation';

/** How long the tile waits on the host for a change before asking again. */
export const SURFACES_WAIT_MS = 25_000;
export const SURFACE_FRAME_WAIT_MS = 10_000;
export const MAX_SURFACES_WAIT_MS = 30_000;
const MAX_URI = 512;
const MAX_URL = 8_192;
const MAX_ADDRESS = 255;
const MAX_PASSWORD = 1_024;
const MAX_KEY = 64;
const MAX_TEXT = 4_096;
const MAX_TEXT_FIELD = 4_096;
const MAX_EDGE = 8_192;
const MAX_SCROLL = 100_000;
const MAX_PAGES = 100_000;
const MAX_LINKS = 512;
const MAX_SURFACES = 512;
const MAX_REVISION = 32;
const MIN_PAGE_SCALE = 0.05;
const MAX_PAGE_SCALE = 8;

/** Files the Open file dialog offers: the document formats the hub renders, and HTML for the browser. */
export const SURFACE_DOCUMENT_EXTENSIONS = ['pdf', 'xlsx', 'xlsm', 'docx', 'pptx', 'png', 'jpg', 'jpeg', 'gif', 'webp', 'bmp'] as const;
export const SURFACE_HTML_EXTENSIONS = ['html', 'htm', 'xhtml'] as const;

export type SurfaceMode = 'pixel' | 'document';
export type BrowserCapture = 'screencast' | 'virtualDisplay';

export interface SurfaceEntry {
  uri: string;
  name: string;
  server: string;
  mode: SurfaceMode;
  width: number;
  height: number;
  /** Open to every session rather than owned by the one shown. */
  shared: boolean;
  /** Bumps when the file behind a document or page changed and was reloaded. */
  version: number;
  problem: string | null;
}

export interface SurfaceOffer {
  uri: string;
  name: string;
  server: string;
  mode: SurfaceMode;
  width: number;
  height: number;
}

export interface SurfacesSnapshot {
  revision: string;
  browser: {label: string; sandbox: boolean} | null;
  capture: BrowserCapture;
  virtualDisplayUnavailable: string | null;
  capturePending: boolean;
  open: SurfaceEntry[];
  available: SurfaceOffer[];
}

export interface SurfaceFrame {
  generation: number;
  width: number;
  height: number;
  mime: 'image/png' | 'image/jpeg' | '';
  data: Uint8Array | null;
  problem: string | null;
}

export interface SurfaceLink {
  x: number;
  y: number;
  width: number;
  height: number;
  page: number | null;
  url: string | null;
}

export interface SurfacePage {
  width: number;
  height: number;
  links: SurfaceLink[];
}

export interface SurfaceDocument {
  version: number;
  format: string;
  pages: SurfacePage[];
}

export interface SurfaceModifiers {
  shift: boolean;
  ctrl: boolean;
  alt: boolean;
  meta: boolean;
}

export type SurfaceButton = 'left' | 'middle' | 'right' | 'back' | 'forward';

export type SurfaceInput =
  | {kind: 'mouseMove'; x: number; y: number}
  | {kind: 'mouseButton'; x: number; y: number; button: SurfaceButton; pressed: boolean; modifiers: SurfaceModifiers}
  | {kind: 'scroll'; x: number; y: number; dx: number; dy: number; modifiers: SurfaceModifiers}
  | {kind: 'key'; key: string; code: string; pressed: boolean; modifiers: SurfaceModifiers}
  | {kind: 'text'; text: string}
  | {kind: 'resize'; width: number; height: number};

export interface SurfacesApi {
  surfacesSnapshot(sessionId: string | null, revision: string | null, waitMs: number): Promise<SurfacesSnapshot | null>;
  surfacesOpenUrl(sessionId: string | null, url: string): Promise<SurfaceEntry>;
  /** Asks for a file in the host's open dialog; null when the user cancels. */
  surfacesOpenFile(sessionId: string | null): Promise<SurfaceEntry | null>;
  surfacesConnect(sessionId: string | null, address: string, password: string): Promise<SurfaceEntry>;
  surfacesOpenAvailable(sessionId: string | null, uri: string): Promise<SurfaceEntry>;
  surfacesClose(sessionId: string | null, uri: string): Promise<void>;
  surfacesSetCapture(capture: BrowserCapture): Promise<void>;
  surfacesFrame(sessionId: string | null, uri: string, generation: number | null, waitMs: number): Promise<SurfaceFrame | null>;
  surfacesRelease(sessionId: string | null, uri: string): Promise<void>;
  surfacesInput(sessionId: string | null, uri: string, input: SurfaceInput): Promise<void>;
  surfacesDocument(sessionId: string | null, uri: string): Promise<SurfaceDocument>;
  surfacesPage(sessionId: string | null, uri: string, version: number, page: number, scale: number): Promise<Uint8Array>;
  /** Opens a document's web link in the user's browser; the host looks the address up itself. */
  surfacesOpenLink(sessionId: string | null, uri: string, version: number, page: number, link: number): Promise<void>;
}

function nullableText(value: unknown, max: number, label: string): string | null {
  return value === null || value === undefined ? null : plainText(value, max, label);
}

function finite(value: unknown, min: number, max: number, label: string): number {
  if (typeof value !== 'number' || !Number.isFinite(value) || value < min || value > max) {
    throw new TypeError(`Invalid ${label}`);
  }
  return value;
}

export function parseSurfaceSession(value: unknown): string | null {
  return value === null ? null : parseSessionId(value);
}

export function parseSurfaceUri(value: unknown): string {
  const uri = plainText(value, MAX_URI, 'surface');
  if (!/^surface:\/\/[^/]+\/.+$/u.test(uri)) throw new TypeError('Invalid surface');
  return uri;
}

/** What the user typed for a page: the native host normalizes it, and only web pages pass there. */
export function parseSurfaceUrl(value: unknown): string {
  const url = plainText(value, MAX_URL, 'page address').trim();
  if (!url) throw new TypeError('Enter a page address');
  const scheme = /^([a-z][a-z0-9+.-]*):\/\//iu.exec(url)?.[1]?.toLowerCase();
  if ((scheme && scheme !== 'http' && scheme !== 'https') || /^(about|data|file|chrome|javascript|mailto):/iu.test(url)) {
    throw new TypeError('Only http and https pages open in a browser surface');
  }
  return url;
}

export function parseSurfaceAddress(value: unknown): string {
  const address = plainText(value, MAX_ADDRESS, 'VNC address').trim();
  if (!address || /\s/u.test(address)) throw new TypeError('Enter the VNC server as host:port');
  return address;
}

function parsePassword(value: unknown): string {
  if (typeof value !== 'string' || value.length > MAX_PASSWORD || value.includes('\0')) {
    throw new TypeError('Invalid VNC password');
  }
  return value;
}

function parseWait(value: unknown): number {
  return int(value, 0, MAX_SURFACES_WAIT_MS, 'wait');
}

function parseRevision(value: unknown): string | null {
  if (value === null) return null;
  if (typeof value !== 'string' || !/^[0-9]{1,32}$/u.test(value)) throw new TypeError('Invalid surfaces revision');
  return value;
}

function parseCapture(value: unknown): BrowserCapture {
  if (value === 'screencast' || value === 'virtualDisplay') return value;
  throw new TypeError('Invalid browser capture');
}

function parseModifiers(value: unknown): SurfaceModifiers {
  if (!isPlainRecord(value)) throw new TypeError('Invalid input modifiers');
  const {shift, ctrl, alt, meta, ...rest} = value;
  if (typeof shift !== 'boolean' || typeof ctrl !== 'boolean' || typeof alt !== 'boolean' || typeof meta !== 'boolean' ||
      Object.keys(rest).length) {
    throw new TypeError('Invalid input modifiers');
  }
  return {shift, ctrl, alt, meta};
}

function coordinate(value: unknown): number {
  return finite(value, 0, MAX_EDGE, 'input position');
}

function parseButton(value: unknown): SurfaceButton {
  if (value === 'left' || value === 'middle' || value === 'right' || value === 'back' || value === 'forward') return value;
  throw new TypeError('Invalid mouse button');
}

export function parseSurfaceInput(value: unknown): SurfaceInput {
  if (!isPlainRecord(value)) throw new TypeError('Invalid surface input');
  const fields = Object.keys(value).length;
  const exactly = (count: number) => {
    if (fields !== count) throw new TypeError('Invalid surface input');
  };
  switch (value.kind) {
    case 'mouseMove':
      exactly(3);
      return {kind: 'mouseMove', x: coordinate(value.x), y: coordinate(value.y)};
    case 'mouseButton':
      exactly(6);
      if (typeof value.pressed !== 'boolean') throw new TypeError('Invalid surface input');
      return {kind: 'mouseButton', x: coordinate(value.x), y: coordinate(value.y), button: parseButton(value.button),
        pressed: value.pressed, modifiers: parseModifiers(value.modifiers)};
    case 'scroll':
      exactly(6);
      return {kind: 'scroll', x: coordinate(value.x), y: coordinate(value.y),
        dx: finite(value.dx, -MAX_SCROLL, MAX_SCROLL, 'scroll'), dy: finite(value.dy, -MAX_SCROLL, MAX_SCROLL, 'scroll'),
        modifiers: parseModifiers(value.modifiers)};
    case 'key': {
      exactly(5);
      const key = plainText(value.key, MAX_KEY, 'key');
      if (!key || typeof value.pressed !== 'boolean') throw new TypeError('Invalid surface input');
      return {kind: 'key', key, code: plainText(value.code, MAX_KEY, 'key code'), pressed: value.pressed,
        modifiers: parseModifiers(value.modifiers)};
    }
    case 'text': {
      exactly(2);
      const text = plainText(value.text, MAX_TEXT, 'text input');
      if (!text) throw new TypeError('Invalid text input');
      return {kind: 'text', text};
    }
    case 'resize':
      exactly(3);
      return {kind: 'resize', width: int(value.width, 1, MAX_EDGE, 'surface size'), height: int(value.height, 1, MAX_EDGE, 'surface size')};
    default:
      throw new TypeError('Invalid surface input');
  }
}

const surfaceRequest = requestsFor<SurfacesApi>();

function surfaceArgs([session, uri]: readonly unknown[]): [string | null, string] {
  return [parseSurfaceSession(session), parseSurfaceUri(uri)];
}

export const surfacesRequests = {
  surfacesSnapshot: surfaceRequest('surfacesSnapshot', 3, ([session, revision, wait]): [string | null, string | null, number] =>
    [parseSurfaceSession(session), parseRevision(revision), parseWait(wait)]),
  surfacesOpenUrl: surfaceRequest('surfacesOpenUrl', 2, ([session, url]): [string | null, string] =>
    [parseSurfaceSession(session), parseSurfaceUrl(url)]),
  surfacesOpenFile: surfaceRequest('surfacesOpenFile', 1, ([session]): [string | null] => [parseSurfaceSession(session)]),
  surfacesConnect: surfaceRequest('surfacesConnect', 3, ([session, address, password]): [string | null, string, string] =>
    [parseSurfaceSession(session), parseSurfaceAddress(address), parsePassword(password)]),
  surfacesOpenAvailable: surfaceRequest('surfacesOpenAvailable', 2, surfaceArgs),
  surfacesClose: surfaceRequest('surfacesClose', 2, surfaceArgs),
  surfacesSetCapture: surfaceRequest('surfacesSetCapture', 1, ([capture]): [BrowserCapture] => [parseCapture(capture)]),
  surfacesFrame: surfaceRequest('surfacesFrame', 4, ([session, uri, generation, wait]): [string | null, string, number | null, number] =>
    [parseSurfaceSession(session), parseSurfaceUri(uri),
      generation === null ? null : int(generation, 0, Number.MAX_SAFE_INTEGER, 'frame generation'), parseWait(wait)]),
  surfacesRelease: surfaceRequest('surfacesRelease', 2, surfaceArgs),
  surfacesInput: surfaceRequest('surfacesInput', 3, ([session, uri, input]): [string | null, string, SurfaceInput] =>
    [parseSurfaceSession(session), parseSurfaceUri(uri), parseSurfaceInput(input)]),
  surfacesDocument: surfaceRequest('surfacesDocument', 2, surfaceArgs),
  surfacesPage: surfaceRequest('surfacesPage', 5, ([session, uri, version, page, scale]): [string | null, string, number, number, number] =>
    [parseSurfaceSession(session), parseSurfaceUri(uri), int(version, 0, 0xFFFF_FFFF, 'document version'),
      int(page, 0, MAX_PAGES - 1, 'page'), finite(scale, MIN_PAGE_SCALE, MAX_PAGE_SCALE, 'page scale')]),
  surfacesOpenLink: surfaceRequest('surfacesOpenLink', 5, ([session, uri, version, page, link]): [string | null, string, number, number, number] =>
    [parseSurfaceSession(session), parseSurfaceUri(uri), int(version, 0, 0xFFFF_FFFF, 'document version'),
      int(page, 0, MAX_PAGES - 1, 'page'), int(link, 0, MAX_LINKS - 1, 'link')]),
};

function parseMode(value: unknown): SurfaceMode {
  if (value === 'pixel' || value === 'document') return value;
  throw new TypeError('Invalid surface mode');
}

function parseOffer(value: unknown): SurfaceOffer {
  if (!isPlainRecord(value)) throw new TypeError('Invalid surface');
  return {
    uri: parseSurfaceUri(value.uri),
    name: plainText(value.name, MAX_TEXT_FIELD, 'surface name'),
    server: plainText(value.server, MAX_TEXT_FIELD, 'surface server'),
    mode: parseMode(value.mode),
    width: int(value.width, 0, 0xFFFF_FFFF, 'surface width'),
    height: int(value.height, 0, 0xFFFF_FFFF, 'surface height'),
  };
}

function parseEntryValue(value: unknown): SurfaceEntry {
  const offer = parseOffer(value);
  const record = value as Record<string, unknown>;
  if (typeof record.shared !== 'boolean') throw new TypeError('Invalid surface');
  return {
    ...offer,
    shared: record.shared,
    version: int(record.version, 0, 0xFFFF_FFFF, 'document version'),
    problem: nullableText(record.problem, MAX_TEXT_FIELD, 'surface problem'),
  };
}

export function parseSurfaceEntry(json: string): SurfaceEntry {
  return parseEntryValue(JSON.parse(json));
}

/** The host's answer to a snapshot request: null when nothing changed while it waited. */
export function parseSurfacesSnapshot(json: string | null | undefined): SurfacesSnapshot | null {
  if (json === null || json === undefined) return null;
  const value: unknown = JSON.parse(json);
  if (!isPlainRecord(value)) throw new TypeError('Invalid surfaces snapshot');
  const {revision, browser, capture, virtualDisplayUnavailable, capturePending, open, available} = value;
  if (typeof revision !== 'string' || revision.length > MAX_REVISION || !/^[0-9]+$/u.test(revision) ||
      typeof capturePending !== 'boolean' || !Array.isArray(open) || !Array.isArray(available) ||
      open.length > MAX_SURFACES || available.length > MAX_SURFACES) {
    throw new TypeError('Invalid surfaces snapshot');
  }
  let parsedBrowser: SurfacesSnapshot['browser'] = null;
  if (browser !== null) {
    if (!isPlainRecord(browser) || typeof browser.sandbox !== 'boolean') throw new TypeError('Invalid browser');
    parsedBrowser = {label: plainText(browser.label, MAX_TEXT_FIELD, 'browser'), sandbox: browser.sandbox};
  }
  return {
    revision,
    browser: parsedBrowser,
    capture: parseCapture(capture),
    virtualDisplayUnavailable: nullableText(virtualDisplayUnavailable, MAX_TEXT_FIELD, 'virtual display'),
    capturePending,
    open: open.map(parseEntryValue),
    available: available.map(parseOffer),
  };
}

export function parseSurfaceFrame(value: unknown): SurfaceFrame | null {
  if (value === null || value === undefined) return null;
  if (!isPlainRecord(value)) throw new TypeError('Invalid surface frame');
  const {generation, width, height, mime, data, problem} = value;
  if (mime !== 'image/png' && mime !== 'image/jpeg' && mime !== '') throw new TypeError('Invalid surface frame');
  if (data !== null && data !== undefined && !(data instanceof Uint8Array)) throw new TypeError('Invalid surface frame');
  const picture = data instanceof Uint8Array ? data : null;
  if ((picture === null) !== (mime === '')) throw new TypeError('Invalid surface frame');
  return {
    generation: int(generation, 0, Number.MAX_SAFE_INTEGER, 'frame generation'),
    width: int(width, 0, MAX_EDGE, 'frame width'),
    height: int(height, 0, MAX_EDGE, 'frame height'),
    mime,
    data: picture,
    problem: nullableText(problem, MAX_TEXT_FIELD, 'surface problem'),
  };
}

function parseLink(value: unknown): SurfaceLink {
  if (!isPlainRecord(value)) throw new TypeError('Invalid document link');
  return {
    x: finite(value.x, -1e7, 1e7, 'document link'),
    y: finite(value.y, -1e7, 1e7, 'document link'),
    width: finite(value.width, 0, 1e7, 'document link'),
    height: finite(value.height, 0, 1e7, 'document link'),
    page: value.page === null || value.page === undefined ? null : int(value.page, 0, MAX_PAGES - 1, 'document link'),
    url: nullableText(value.url, MAX_URL, 'document link'),
  };
}

export function parseSurfaceDocument(json: string): SurfaceDocument {
  const value: unknown = JSON.parse(json);
  if (!isPlainRecord(value) || !Array.isArray(value.pages) || value.pages.length > MAX_PAGES) {
    throw new TypeError('Invalid document');
  }
  return {
    version: int(value.version, 0, 0xFFFF_FFFF, 'document version'),
    format: plainText(value.format, 16, 'document format'),
    pages: value.pages.map(page => {
      if (!isPlainRecord(page) || !Array.isArray(page.links) || page.links.length > MAX_LINKS) {
        throw new TypeError('Invalid document page');
      }
      return {
        width: finite(page.width, 0, 1e7, 'page size'),
        height: finite(page.height, 0, 1e7, 'page size'),
        links: page.links.map(parseLink),
      };
    }),
  };
}
