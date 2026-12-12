import type {SessionStartResult} from '../shared/api';
import {parseSessionId} from '../shared/sessionId';
import type {SessionLaunchChoices} from '../shared/sessionControls';

export interface SessionStartNative {
  projectSessionFolder(dataDir: string, project: string): Promise<{folder?: string | null; available: boolean}>;
  repairProjectFolder(dataDir: string, project: string, expectedFolder: string | null, folder: string): Promise<string>;
  startSession(dataDir: string, harness: string, cwd: string, choices?: string, project?: string): Promise<string>;
}

interface WorkspaceDialogs {
  authorized(): boolean;
  choose(title: string): Promise<string | null>;
  confirmRepair(options: {title: string; message: string; detail: string}): Promise<boolean>;
}

function displayPath(path: string): string {
  return path.replace(/[\p{Cc}\p{Cf}\p{Zl}\p{Zp}]/gu, ch => `\\u{${ch.codePointAt(0)!.toString(16)}}`);
}

export async function startSessionInWorkspace(
  native: SessionStartNative, dataDir: string, dialogs: WorkspaceDialogs,
  harness: string, choices?: SessionLaunchChoices, project?: string,
): Promise<SessionStartResult> {
  let cwd: string;
  if (project === undefined) {
    const folder = await dialogs.choose('Choose a working folder for this chat');
    if (folder === null) return {status: 'canceled'};
    cwd = folder;
  } else {
    const workspace = await native.projectSessionFolder(dataDir, project);
    if (!dialogs.authorized()) return {status: 'canceled'};
    const folder = workspace.folder ?? null;
    if (folder === null || !workspace.available) {
      const restore = folder
        ? `Configured folder: ${displayPath(folder)}\n\nIf you moved it, restore it and try again.`
        : 'This project has no folder yet.';
      const confirmed = await dialogs.confirmRepair({
        title: 'Project folder unavailable',
        message: `Oh My GUI can’t start a chat in “${displayPath(project)}”.`,
        detail: `${restore}\n\nChoosing a replacement updates the saved project folder. No chat will start until you try again.`,
      });
      if (!confirmed || !dialogs.authorized()) return {status: 'canceled'};
      const replacement = await dialogs.choose('Choose a replacement project folder');
      if (replacement === null || !dialogs.authorized()) return {status: 'canceled'};
      const saved = await native.repairProjectFolder(dataDir, project, folder, replacement);
      return {status: 'project-repaired', folder: saved};
    }
    cwd = folder;
  }
  if (!dialogs.authorized()) return {status: 'canceled'};
  return {status: 'started', session: parseSessionId(await native.startSession(
    dataDir, harness, cwd, choices && JSON.stringify(choices), project,
  ))};
}
