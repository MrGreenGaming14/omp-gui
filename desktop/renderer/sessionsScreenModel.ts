import type {SessionRow} from '../shared/api';
import {sessionTitle} from './history';

const NON_EXPORTABLE_HARNESSES = new Set(['acp', 'omp2']);

export function historyFilter<T>(key: (row: T) => string, searchable: (row: T) => string) {
  return (rows: readonly T[], query: string, pins: ReadonlySet<string> | null): T[] => {
    const terms = query.toLocaleLowerCase().match(/\S+/g);
    const matching = terms ? rows.filter(row => {
      const text = searchable(row).toLocaleLowerCase();
      return terms.every(term => text.includes(term));
    }) : rows.slice();
    if (pins?.size) matching.sort((a, b) => Number(pins.has(key(b))) - Number(pins.has(key(a))));
    return matching;
  };
}

export const filterSessions = historyFilter<SessionRow>(
  row => row.id,
  row => `${sessionTitle(row)} ${row.project ?? ''} ${row.harness ?? ''} ${row.id}`,
);

export function sessionStatusLabel(row: SessionRow, isPinned: boolean): string | null {
  if (row.waiting) return 'Needs you';
  if (row.working) return 'Running';
  if (row.done) return 'Done';
  if (isPinned) return 'Pinned';
  return null;
}

export function formatRelativeTime(timestampMs: number, nowMs: number): string {
  if (!Number.isFinite(timestampMs) || timestampMs <= 0) return 'unknown time';
  const seconds = Math.max(0, Math.floor((nowMs - timestampMs) / 1_000));
  if (seconds < 45) return 'just now';
  const minutes = Math.floor(seconds / 60);
  if (minutes < 60) return `${minutes}m ago`;
  const hours = Math.floor(minutes / 60);
  if (hours < 24) return `${hours}h ago`;
  const days = Math.floor(hours / 24);
  if (days < 30) return `${days}d ago`;
  const months = Math.floor(days / 30);
  if (months < 12) return `${months}mo ago`;
  const years = Math.floor(months / 12);
  return `${years}y ago`;
}

export function canExportNativeSession(row: SessionRow | undefined): boolean {
  return Boolean(row?.harness && !NON_EXPORTABLE_HARNESSES.has(row.harness));
}

export function formatSessionMeta(row: SessionRow, nowMs: number, isPinned: boolean): string {
  const parts = [
    row.project?.trim() || 'No project',
    row.harness ?? 'Unknown harness',
    formatRelativeTime(row.updated, nowMs),
  ];
  const status = sessionStatusLabel(row, isPinned);
  if (status) parts.push(status);
  return parts.join(' · ');
}

export function resolveExportTarget(
  rows: readonly SessionRow[],
  activeSessionId: string | null,
  selectedSessionId: string | null,
): SessionRow | undefined {
  const targetId = selectedSessionId ?? activeSessionId;
  if (!targetId) return undefined;
  return rows.find(row => row.id === targetId);
}
