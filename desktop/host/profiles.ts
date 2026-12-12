import type {
  BrowserWindow, MessageBoxOptions, MessageBoxReturnValue, OpenDialogOptions, OpenDialogReturnValue,
  SaveDialogOptions, SaveDialogReturnValue, WebFrameMain,
} from 'electron';
import {
  importedPolicyViolation,
  isShellStep,
  parsePreparedButton,
  parseProfileCreateResult,
  parseProfileExportResult,
  parseProfileImportResult,
  parseProfilesSnapshot,
  profilesRequests,
  type PreparedButton,
} from '../shared/profiles';
import type {DesktopHandle} from './feature-host';

/** The Electron file dialogs, injected so the host handlers can be tested without Electron. */
export interface ProfileDialogs {
  showSaveDialog(window: BrowserWindow, options: SaveDialogOptions): Promise<SaveDialogReturnValue>;
  showOpenDialog(window: BrowserWindow, options: OpenDialogOptions): Promise<OpenDialogReturnValue>;
  showMessageBox(window: BrowserWindow, options: MessageBoxOptions): Promise<MessageBoxReturnValue>;
}

export interface ProfilesNative {
  profilesSnapshot(dataDir: string): Promise<string>;
  profilesSwitch(dataDir: string, slug: string): Promise<string>;
  profilesCreate(dataDir: string, inputJson: string): Promise<string>;
  profilesRename(dataDir: string, slug: string, name: string): Promise<string>;
  profilesDelete(dataDir: string, slug: string): Promise<string>;
  profilesSaveLayout(dataDir: string, layoutJson: string): Promise<string>;
  profilesExport(dataDir: string, slug: string, destPath: string): Promise<string>;
  profilesImport(dataDir: string, srcPath: string): Promise<string>;
  profilesActiveFolder(dataDir: string): Promise<string>;
  profilesSaveButton(dataDir: string, inputJson: string): Promise<string>;
  profilesDeleteButton(dataDir: string, id: string): Promise<string>;
  profilesSaveBar(dataDir: string, inputJson: string): Promise<string>;
  profilesPrepareButton(dataDir: string, slug: string, id: string, contextJson: string): Promise<string>;
  profilesRunButtonShell(dataDir: string, planId: string, index: number): Promise<string | null | undefined>;
  profilesFinishButton(dataDir: string, planId: string): Promise<void>;
}

/** Options for the short-lived, per-window button run leases. */
export interface ButtonPlanOptions {
  now?: () => number;
  ttlMs?: number;
  capacity?: number;
}

const PLAN_TTL_MS = 300_000;
/** Longest shell step the confirmation can show whole; longer steps are refused, never truncated. */
const MAX_SHOWN_COMMAND_CHARS = 2000;
const MAX_SHOWN_COMMAND_LINES = 20;

/**
 * The confirmation is the authority for a shell step, so it must show exactly what runs.
 * Control and invisible formatting characters (bidi overrides, zero-width spaces) are shown
 * as escapes; a step too long to show whole is refused.
 */
export function shownShellCommand(command: string): string | null {
  if (command.length > MAX_SHOWN_COMMAND_CHARS || command.split('\n').length > MAX_SHOWN_COMMAND_LINES) return null;
  return command.replace(/[^\P{C}\n]|[\p{Zl}\p{Zp}]/gu,
    char => `\\u{${char.codePointAt(0)!.toString(16).toUpperCase()}}`);
}

const MAX_PLANS_PER_WINDOW = 8;

interface ButtonPlan {
  windowId: number;
  /** The exact main frame that prepared this plan. */
  frame: WebFrameMain;
  /** The renderer URL at prepare time; a navigation invalidates the plan. */
  url: string;
  created: number;
  /** Retain the compiler's exact plan. Shell indexes refer to this list, not a
   * filtered or renderer-supplied list; the native side owns the working folder. */
  prepared: PreparedButton;
  /** Shell action indexes already run or reserved for a point-of-use approval. */
  used: Set<number>;
}

/** A controller the host uses to attach real once-per-window cleanup hooks. */
export interface ProfilesController {
  watchWindow(window: BrowserWindow): void;
}

export function registerProfiles(
  handle: DesktopHandle,
  native: ProfilesNative,
  dataDir: string,
  openPath: (folder: string) => Promise<string>,
  dialogs: ProfileDialogs,
  isShuttingDown: () => boolean,
  plans: ButtonPlanOptions = {},
): ProfilesController {
  let dialogOpen = false;
  const now = plans.now ?? Date.now;
  const ttlMs = plans.ttlMs ?? PLAN_TTL_MS;
  const capacity = plans.capacity ?? MAX_PLANS_PER_WINDOW;
  const leases = new Map<string, ButtonPlan>();
  const watched = new WeakSet<BrowserWindow>();

  /** Frees a plan locally and best-effort on the native side; the native TTL is a second fence. */
  function release(planId: string): void {
    leases.delete(planId);
    void native.profilesFinishButton(dataDir, planId).catch(() => {});
  }

  function sweepExpired(): void {
    const at = now();
    for (const [planId, lease] of leases) {
      if (at - lease.created >= ttlMs) release(planId);
    }
  }

  function releaseWindow(windowId: number): void {
    for (const [planId, lease] of leases) {
      if (lease.windowId === windowId) release(planId);
    }
  }

  function watchWindow(window: BrowserWindow): void {
    if (watched.has(window)) return;
    watched.add(window);
    const windowId = window.webContents.id;
    window.once('closed', () => releaseWindow(windowId));
    window.webContents.once('render-process-gone', () => releaseWindow(windowId));
    window.webContents.on('did-start-navigation', details => {
      if (details.isMainFrame) releaseWindow(windowId);
    });
  }

  function waiting(windowId: number): number {
    let count = 0;
    for (const lease of leases.values()) {
      if (lease.windowId === windowId) count++;
    }
    return count;
  }

  function leaseFor(window: BrowserWindow, planId: string): ButtonPlan {
    const lease = leases.get(planId);
    if (!lease || lease.windowId !== window.webContents.id) throw new Error('Unknown button run');
    if (now() - lease.created >= ttlMs) {
      release(planId);
      throw new Error('The button run expired. Run the button again.');
    }
    if (!windowReady(window, lease.frame) || lease.frame.url !== lease.url) {
      release(planId);
      throw new Error('The button run no longer belongs to this window.');
    }
    if (lease.prepared.origin === 'imported') {
      for (const action of lease.prepared.actions) {
        const violation = importedPolicyViolation(action);
        if (violation) {
          release(planId);
          throw new Error(violation);
        }
      }
    }
    return lease;
  }

  function windowReady(window: BrowserWindow, frame: unknown): boolean {
    return !isShuttingDown() && !window.isDestroyed() && !window.webContents.isDestroyed() &&
      window.webContents.mainFrame === frame;
  }

  handle(profilesRequests.profilesSnapshot, async () =>
    parseProfilesSnapshot(JSON.parse(await native.profilesSnapshot(dataDir))));
  handle(profilesRequests.profilesSwitch, async (_window, slug) =>
    parseProfilesSnapshot(JSON.parse(await native.profilesSwitch(dataDir, slug))));
  handle(profilesRequests.profilesCreate, async (_window, input) =>
    parseProfileCreateResult(JSON.parse(await native.profilesCreate(dataDir, JSON.stringify(input)))));
  handle(profilesRequests.profilesRename, async (_window, slug, name) =>
    parseProfilesSnapshot(JSON.parse(await native.profilesRename(dataDir, slug, name))));
  handle(profilesRequests.profilesDelete, async (_window, slug) =>
    parseProfilesSnapshot(JSON.parse(await native.profilesDelete(dataDir, slug))));
  handle(profilesRequests.profilesSaveLayout, async (_window, layout) =>
    parseProfilesSnapshot(JSON.parse(await native.profilesSaveLayout(dataDir, JSON.stringify(layout)))));
  handle(profilesRequests.profilesSaveButton, async (_window, input) =>
    parseProfilesSnapshot(JSON.parse(await native.profilesSaveButton(dataDir, JSON.stringify(input)))));
  handle(profilesRequests.profilesDeleteButton, async (_window, id) =>
    parseProfilesSnapshot(JSON.parse(await native.profilesDeleteButton(dataDir, id))));
  handle(profilesRequests.profilesSaveBar, async (_window, input) =>
    parseProfilesSnapshot(JSON.parse(await native.profilesSaveBar(dataDir, JSON.stringify(input)))));

  handle(profilesRequests.profilesPrepareButton, async (window, slug, id, context) => {
    sweepExpired();
    const frame = window.webContents.mainFrame;
    const url = frame.url;
    const windowId = window.webContents.id;
    if (waiting(windowId) >= capacity) {
      throw new Error('Too many button runs are waiting. Finish or cancel one before starting another.');
    }
    const prepared = parsePreparedButton(
      JSON.parse(await native.profilesPrepareButton(dataDir, slug, id, JSON.stringify(context))),
    );
    if (prepared.shellCwd === null && prepared.actions.some(isShellStep)) {
      release(prepared.id);
      throw new Error('The button run did not provide a safe shell folder.');
    }
    if (waiting(windowId) >= capacity) {
      release(prepared.id);
      throw new Error('Too many button runs are waiting. Finish or cancel one before starting another.');
    }
    if (!windowReady(window, frame) || frame.url !== url) {
      release(prepared.id);
      throw new Error('The window changed while the button was prepared.');
    }
    if (leases.has(prepared.id)) release(prepared.id);
    leases.set(prepared.id, {
      windowId,
      frame,
      url,
      created: now(),
      prepared,
      used: new Set(),
    });
    return prepared;
  });

  handle(profilesRequests.profilesConfirmButton, async (window, planId) =>
    leaseFor(window, planId).prepared);

  handle(profilesRequests.profilesRunButtonShell, async (window, planId, index) => {
    const lease = leaseFor(window, planId);
    const action = lease.prepared.actions[index];
    if (!action || !isShellStep(action)) throw new Error('That step is not a shell command in this button run.');
    if (lease.used.has(index)) throw new Error('That shell step already ran or is waiting for approval.');
    const shown = shownShellCommand(action.value);
    if (shown === null) {
      release(planId);
      throw new Error('That shell step is too long to confirm. Shorten the command or move it into a script file.');
    }
    // Reserve before awaiting the dialog so a concurrent call cannot approve the same command.
    lease.used.add(index);

    const options: MessageBoxOptions = {
      type: 'warning',
      buttons: ['Run once', 'Cancel'],
      defaultId: 1,
      cancelId: 1,
      noLink: true,
      message: 'Run this shell command?',
      detail: `${shown}\n\nWorking folder: ${lease.prepared.shellCwd ?? ''}\n\nThis runs outside Oh My GUI.`,
    };
    let response: number;
    try {
      ({response} = await dialogs.showMessageBox(window, options));
    } catch (error) {
      release(planId);
      throw new Error(`The shell step was not approved: ${error instanceof Error ? error.message : String(error)}`);
    }

    // The dialog may have outlived the renderer, navigation, the lease, or its TTL.
    if (leases.get(planId) !== lease) {
      throw new Error('The button run ended while its shell step waited for approval.');
    }
    if (!windowReady(window, lease.frame) || lease.frame.url !== lease.url) {
      release(planId);
      throw new Error('The button run changed while its shell step waited for approval.');
    }
    if (now() - lease.created >= ttlMs) {
      release(planId);
      throw new Error('The button run expired while its shell step waited for approval. Run the button again.');
    }
    if (response !== 0) {
      // Declining frees the native plan, so later steps in this run cannot have effects.
      release(planId);
      throw new Error('The shell step was canceled.');
    }
    return (await native.profilesRunButtonShell(dataDir, planId, index)) ?? null;
  });

  handle(profilesRequests.profilesFinishButton, async (window, planId) => {
    const lease = leases.get(planId);
    if (!lease || lease.windowId !== window.webContents.id) return;
    if (!windowReady(window, lease.frame) || lease.frame.url !== lease.url) {
      release(planId);
      return;
    }
    leases.delete(planId);
    await native.profilesFinishButton(dataDir, planId).catch(() => {});
  });

  handle(profilesRequests.profilesOpenFolder, async () => {
    const folder = await native.profilesActiveFolder(dataDir);
    const failure = await openPath(folder);
    if (failure) throw new Error(`Could not open the profile folder: ${failure}`);
  });

  handle(profilesRequests.profilesExport, async (window, slug) => {
    if (dialogOpen) throw new Error('A profile file dialog is already open');
    dialogOpen = true;
    try {
      const frame = window.webContents.mainFrame;
      const {canceled, filePath} = await dialogs.showSaveDialog(window, {
        title: 'Export profile',
        defaultPath: `${slug}.omgui-profile`,
        filters: [
          {name: 'OMGUI Profile archives', extensions: ['omgui-profile']},
          {name: 'All files', extensions: ['*']},
        ],
      });
      if (canceled || !filePath || !windowReady(window, frame)) return null;
      return parseProfileExportResult(JSON.parse(await native.profilesExport(dataDir, slug, filePath)));
    } finally {
      dialogOpen = false;
    }
  });

  handle(profilesRequests.profilesImport, async (window) => {
    if (dialogOpen) throw new Error('A profile file dialog is already open');
    dialogOpen = true;
    try {
      const frame = window.webContents.mainFrame;
      const {canceled, filePaths: [filePath]} = await dialogs.showOpenDialog(window, {
        title: 'Import profile',
        properties: ['openFile'],
        filters: [
          {name: 'OMGUI Profile archives', extensions: ['omgui-profile']},
          {name: 'All files', extensions: ['*']},
        ],
      });
      if (canceled || !filePath || !windowReady(window, frame)) return null;
      return parseProfileImportResult(JSON.parse(await native.profilesImport(dataDir, filePath)));
    } finally {
      dialogOpen = false;
    }
  });

  return {watchWindow};
}
