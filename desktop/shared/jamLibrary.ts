import {parseSessionId} from './sessionId';
import type {JamApi} from './jam';
import {requestsFor} from './request';

export type JamLibraryRequest =
  | {kind: 'list'}
  | {kind: 'open'; name: string}
  | {kind: 'save'; from: string; name: string; source: string}
  | {kind: 'run'; name: string; source: string};

export interface JamLibraryResult {names: string[]; source?: string}

function configName(value: unknown): string {
  if (typeof value !== 'string' || !value.trim() || value === '.' || value === '..' || /[\0/\\:\uD800-\uDFFF]/u.test(value)) {
    throw new TypeError('Invalid saved Jam name');
  }
  return value;
}

function parseLibrary(value: unknown): JamLibraryRequest {
  if (!value || typeof value !== 'object') throw new TypeError('Invalid Jam library request');
  const {kind, name, from, source} = value as Record<string, unknown>;
  if (kind === 'list') return {kind};
  if (kind === 'open') return {kind, name: configName(name)};
  if (typeof source !== 'string' || /[\0\uD800-\uDFFF]/u.test(source)) throw new TypeError('Invalid Jam source');
  if (kind === 'save') return {kind, from: configName(from), name: configName(name), source};
  if (kind === 'run') return {kind, name: configName(name), source};
  throw new TypeError('Unknown Jam library request');
}

const request = requestsFor<JamApi>();

export const jamLibraryRequest = request('jamLibrary', 2,
  ([session, action]) => [parseSessionId(session), parseLibrary(action)]);
