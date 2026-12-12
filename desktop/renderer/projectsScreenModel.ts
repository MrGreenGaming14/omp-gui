import type {
  PinnedProjectFile,
  ProjectOverview,
  ProjectSessionItem,
  ProjectSettingsEdit,
  ProjectSummary,
} from '../shared/projects';
import {formatRelativeTime, historyFilter} from './sessionsScreenModel';

export function sessionCountLabel(count: number): string {
  return count === 1 ? '1 session' : `${count} sessions`;
}

export const filterProjects = historyFilter<ProjectSummary>(
  project => project.name,
  project => `${project.name} ${project.cwd ?? ''}`,
);

export function formatProjectSummaryMeta(project: ProjectSummary, nowMs: number): string {
  const parts = [
    project.cwd ?? 'No folder',
    sessionCountLabel(project.sessions),
  ];
  if (project.lastActive > 0) {
    parts.push(formatRelativeTime(project.lastActive, nowMs));
  }
  return parts.join(' · ');
}

export function digestStatusText(session: ProjectSessionItem): {text: string; tone: 'muted' | 'warn'} {
  if (session.excluded) return {text: 'not in context', tone: 'muted'};
  switch (session.digestState) {
    case 'fresh':
      return {
        text: session.digestModel ? `digest by ${session.digestModel}` : 'digest up to date',
        tone: 'muted',
      };
    case 'stale':
      return {text: 'digest out of date', tone: 'warn'};
    case 'missing':
      return {text: 'no digest yet', tone: 'muted'};
  }
}

export function formatProjectSessionMeta(session: ProjectSessionItem, nowMs: number, status = digestStatusText(session)): string {
  const turns = session.turns === 1 ? '1 turn' : `${session.turns} turns`;
  const parts = [
    ...(session.harness ? [session.harness] : []),
    turns,
    formatRelativeTime(session.lastActive, nowMs),
    status.text,
  ];
  return parts.join(' · ');
}

export function deleteProjectDescription(sessionCount: number | null): string {
  const removed = 'Its instructions, notes and pins are removed.';
  if (!sessionCount) return removed;
  const kept = sessionCount === 1 ? 'session is' : `${sessionCount} sessions are`;
  return `${removed} Its ${kept} kept, in no project.`;
}

export type ProjectEditor = {overview: ProjectOverview; draft: ProjectSettingsEdit};

export function projectEditor(overview: ProjectOverview, current?: ProjectEditor): ProjectEditor {
  const {revision, instructions, pinned, digestModel} = overview;
  const draft = current && isProjectSettingsDirty(current.overview, current.draft) && isProjectSettingsDirty(overview, current.draft)
    ? current.draft
    : {revision, instructions, pinned, digestModel};
  return {overview, draft};
}

function samePins(a: readonly PinnedProjectFile[], b: readonly PinnedProjectFile[]): boolean {
  return a.length === b.length && a.every((item, index) =>
    item.path === b[index].path && (item.note ?? '') === (b[index].note ?? ''));
}

export function isProjectSettingsDirty(overview: ProjectOverview, draft: ProjectSettingsEdit): boolean {
  const draftModel = draft.digestModel?.trim() || null;
  const savedModel = overview.digestModel?.trim() || null;
  return overview.instructions !== draft.instructions.trimEnd() ||
    !samePins(overview.pinned, draft.pinned) ||
    savedModel !== draftModel;
}

export function addPinnedFile(
  pinned: readonly PinnedProjectFile[],
  rawPath: string,
  rawNote: string,
): {pinned: PinnedProjectFile[]; added: boolean} {
  const path = rawPath.trim();
  const note = rawNote.trim();
  if (!path || pinned.some(item => item.path === path)) {
    return {pinned: pinned.slice(), added: false};
  }
  const entry: PinnedProjectFile = note ? {path, note} : {path};
  return {pinned: [...pinned, entry], added: true};
}

export function removePinnedFile(pinned: readonly PinnedProjectFile[], index: number): PinnedProjectFile[] {
  if (index < 0 || index >= pinned.length) return pinned.slice();
  return pinned.filter((_, i) => i !== index);
}

export function canCreateProject(
  name: string,
  folder: string,
  token: string | null,
  pending: boolean,
): boolean {
  return !pending && name.trim().length > 0 && folder.trim().length > 0 && token !== null;
}
