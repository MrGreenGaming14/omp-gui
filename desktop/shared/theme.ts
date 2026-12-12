import {requestsFor} from './request';
// One face per distinct resolved style, indexed by interaction mask:
// selected=1, hover=2, pressed=4, focus=8, disabled=16 (alone or selected).
export interface ThemeRecipe {
  states: number[];
  faces: Record<string, string>[];
  solidBg?: string;
}

export interface ThemeSnapshot {
  schemaVersion: 1;
  revision: string;
  active: string;
  profileName: string | null;
  variant: 'light' | 'dark';
  choices: {id: string; name: string; extends?: string | null}[];
  values: Record<string, string>;
  recipes: Record<string, ThemeRecipe>;
  overrides: Record<string, string>;
  sources: Record<string, string>;
  notices: string[];
  assets: {kind: 'font' | 'image' | 'icon'; name: string; url: string; weight?: string; style?: string; stretch?: string}[];
}
export type ThemeEdit =
  | {kind: 'select' | 'delete'; id: string}
  | {kind: 'override'; key: string; value: string | null}
  | {kind: 'plain'; value: boolean}
  | {kind: 'save'; id: string; name: string; includeSizing: boolean; extend: boolean}
  | {kind: 'export'; id: string; name: string};
export interface ThemeApi {
  themeRead(dark: boolean, revision?: string): Promise<ThemeSnapshot | null>;
  themeEdit(edit: ThemeEdit): Promise<void>;
}

function parseEdit([action]: readonly unknown[]): [ThemeEdit] {
  if (!action || typeof action !== 'object' || Array.isArray(action)) throw new TypeError('Expected one theme edit');
  const e = action as Record<string, unknown>;
  const id = typeof e.id === 'string' && e.id.length <= 128 && /^[a-z0-9-]+$/.test(e.id) ? e.id : null;
  const name = typeof e.name === 'string' && e.name.trim().length > 0 && e.name.length <= 256 && !e.name.includes('\0') ? e.name : null;
  switch (e.kind) {
    case 'select': case 'delete': if (id) return [{kind: e.kind, id}]; break;
    case 'override':
      if (typeof e.key === 'string' && e.key.length <= 160 && /^[a-z][a-z0-9_]*(?:\.[a-z0-9_]+)+$/.test(e.key) &&
        (e.value === null || (typeof e.value === 'string' && e.value.length <= 4096 && !e.value.includes('\0')))) {
        return [{kind: e.kind, key: e.key, value: e.value}];
      }
      break;
    case 'plain': if (typeof e.value === 'boolean') return [{kind: e.kind, value: e.value}]; break;
    case 'export': if (id && name) return [{kind: e.kind, id, name}]; break;
    case 'save': if (id && name && typeof e.includeSizing === 'boolean' && typeof e.extend === 'boolean') {
      return [{kind: e.kind, id, name, includeSizing: e.includeSizing, extend: e.extend}];
    }
  }
  throw new TypeError('Invalid theme edit');
}

const request = requestsFor<ThemeApi>();

export const themeRequests = {
  themeRead: {channel: 'omgui:themeRead' as const, parse(args: readonly unknown[]): [boolean, string?] {
    const [dark, revision] = args;
    if (args.length < 1 || args.length > 2 || typeof dark !== 'boolean' ||
      !(revision === undefined || (typeof revision === 'string' && revision.length <= 256))) throw new TypeError('Invalid theme read');
    return revision === undefined ? [dark] : [dark, revision];
  }},
  themeEdit: request('themeEdit', 1, parseEdit),
};
