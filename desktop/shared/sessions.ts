import {parseSessionId} from './sessionId';
import {requestsFor} from './request';

export type SessionExportFormat = 'native' | 'xml';
export type SessionExportExtension = 'jsonl' | 'json' | 'xml';

export interface SessionImportResult {
  id: string;
}

export interface SessionExportResult {
  path: string;
}

export interface SessionsApi {
  importSession(): Promise<SessionImportResult | null>;
  exportSession(id: string, format: SessionExportFormat): Promise<SessionExportResult | null>;
}

const request = requestsFor<SessionsApi>();

export function parseSessionExportFormat(value: unknown): SessionExportFormat {
  if (value !== 'native' && value !== 'xml') {
    throw new TypeError('Invalid session export format');
  }
  return value;
}

export function parseSessionExportExtension(value: unknown): SessionExportExtension {
  if (value !== 'jsonl' && value !== 'json' && value !== 'xml') {
    throw new TypeError('Invalid session export extension');
  }
  return value;
}

export function parseSessionImportResult(value: unknown): SessionImportResult {
  if (value === null || typeof value !== 'object' || Array.isArray(value)) {
    throw new TypeError('Invalid session import result');
  }
  const {id} = value as Record<string, unknown>;
  return {id: parseSessionId(id)};
}

export const sessionsRequests = {
  importSession: request('importSession', 0, (): [] => []),
  exportSession: request('exportSession', 2, ([id, format]): [string, SessionExportFormat] => [
    parseSessionId(id),
    parseSessionExportFormat(format),
  ]),
};
