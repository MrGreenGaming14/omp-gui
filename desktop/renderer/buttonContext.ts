import type {ProfileButtonContext} from '../shared/profiles';
import type {LayoutState, Pane, Tree} from '../shared/layout';

export interface ButtonContextInput {
  session: string | null;
  busy: boolean;
  project: string | null;
  profile: string;
  theme: string;
  layout: LayoutState | undefined;
  draft: string;
}

function collectActive(node: Tree, ids: string[]): void {
  if (node.type === 'pane') {
    if (!ids.includes(node.active)) ids.push(node.active);
    return;
  }
  collectActive(node.first, ids);
  collectActive(node.second, ids);
}

function findPane(node: Tree, id: string): Pane | undefined {
  if (node.type === 'pane') return node.id === id ? node : undefined;
  return findPane(node.first, id) ?? findPane(node.second, id);
}

/** The active tab of every visible pane, without duplicates. */
export function shownTileIds(layout: LayoutState | undefined): string[] {
  if (!layout) return [];
  if (layout.maximized !== null) {
    const pane = findPane(layout.root, layout.maximized);
    return pane ? [pane.active] : [];
  }
  const ids: string[] = [];
  collectActive(layout.root, ids);
  return ids;
}

/**
 * Electron does not expose the session folder to this renderer, so `cwd` stays empty;
 * the native plan supplies the trusted shell folder and never authorizes from this value.
 */
export function buildButtonContext(input: ButtonContextInput): ProfileButtonContext {
  return {
    session: input.session,
    busy: input.busy,
    project: input.project,
    cwd: '',
    profile: input.profile,
    theme: input.theme,
    tiles: shownTileIds(input.layout),
    draft: input.draft,
  };
}
