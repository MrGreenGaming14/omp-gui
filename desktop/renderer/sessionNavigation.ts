import type {SessionSections} from './history';
import type {WorkspaceShortcutId} from './keymap';

export type NavigationCommand = Extract<WorkspaceShortcutId, `session.${string}` | `project.${string}`>;

function* visibleSessions({pinned, projects, recent}: SessionSections) {
  yield* pinned;
  for (const {open, rows} of projects) if (open) yield* rows;
  yield* recent;
}

/** Follow sidebar order without flattening the full history for every step. */
export function sessionDestination(
  sections: SessionSections, selection: string | null, command: NavigationCommand, project?: string | null,
): string | null | undefined {
  if (command === 'session.new') return null;
  if (command === 'project.next' || command === 'project.previous') {
    return stepProjectSession(sections, selection, command === 'project.next', project);
  }
  let first: string | undefined;
  let last: string | undefined;
  for (const {id} of visibleSessions(sections)) {
    first ??= id;
    if (command === 'session.first') break;
    if (command === 'session.next' && last === selection) return id;
    if (command === 'session.previous' && id === selection && last !== undefined) return last;
    last = id;
  }
  // Wrap from the first/last row or when the current session is hidden.
  const target = command === 'session.previous' ? last : first;
  return target !== selection ? target : undefined;
}

/** Returns the first session ID of the next or previous non-empty sidebar project group. */
export function stepProjectSession(
  {projects}: SessionSections,
  selection: string | null,
  forward: boolean,
  project?: string | null,
): string | undefined {
  const count = projects.length;
  if (!count) return undefined;
  const current = projects.findIndex(entry => project === undefined ? entry.active : entry.project === project);
  const step = forward ? 1 : -1;
  const start = current >= 0 ? current : forward ? -1 : 0;
  for (let offset = 1; offset <= count; offset++) {
    const index = ((start + offset * step) % count + count) % count;
    const first = projects[index].rows[0]?.id;
    if (first !== undefined) return first !== selection ? first : undefined;
  }
  return undefined;
}
