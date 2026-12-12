import {dialog, type BrowserWindow} from 'electron';
import {
  toolsRequests as requests, type AuditRow, type FormResult, type HostLimits, type HostLimitsResult, type HostPrompt, type ImportResult, type ImportScan,
  type PluginDetails, type PluginListing, type PluginOutcome, type PluginPreview, type SandboxRunDetail, type SandboxSettings,
  type SandboxSnapshot, type ToolsSnapshot,
} from '../shared/tools';
import type {DesktopHandle} from './feature-host';
import {addPlan, cancelPlan, claimPlan, prunePlans, type PendingPlan} from './toolsPlans';

export const AGY_MARKETPLACE = 'https://antigravity.google/docs/marketplace/#browse-marketplace-plugins';

export interface ToolsNative {
  toolsSnapshot(dataDir: string, project: string, harness?: string): Promise<string>;
  toolsSetEnabled(dataDir: string, project: string, tools: string, enabled: boolean): Promise<void>;
  toolsServerAction(dataDir: string, name: string, action: string): Promise<void>;
  toolsAddServer(dataDir: string, form: string, apply: boolean): Promise<string>;
  toolsImportScan(dataDir: string, project: string): Promise<string>;
  toolsImportSubmit(dataDir: string, scan: number, indices: number[]): Promise<string>;
  toolsAddHost(dataDir: string, form: string): Promise<string>;
  toolsImportSshHosts(dataDir: string): Promise<string>;
  toolsRemoveHost(dataDir: string, alias: string): Promise<void>;
  toolsSaveLimits(dataDir: string, alias: string, limits: string): Promise<string | null | undefined>;
  toolsAudit(dataDir: string, alias: string): Promise<string>;
  toolsHostPrompts(dataDir: string): Promise<string>;
  toolsAnswerHostPrompt(dataDir: string, id: string, value: string): Promise<void>;
  toolsPlugins(dataDir: string, harness: string, project: string, available: boolean): Promise<string>;
  toolsPluginDetails(dataDir: string, harness: string, project: string, plugin: string, scope?: string): Promise<string>;
  toolsPluginPreview(dataDir: string, project: string, action: string): Promise<string>;
  toolsPluginCancel(dataDir: string, id: number): Promise<void>;
  toolsPluginRun(dataDir: string, id: number): Promise<string>;
  sandboxSnapshot(dataDir: string, recheck: boolean): Promise<string>;
  sandboxSave(dataDir: string, settings: string, revision: string): Promise<void>;
  sandboxRunDetail(dataDir: string, run: number): Promise<string>;
  sandboxRunApply(dataDir: string, run: number): Promise<void>;
}

export const TOOLS_NATIVE_EXPORTS = [
  'toolsSnapshot', 'toolsSetEnabled', 'toolsServerAction', 'toolsAddServer', 'toolsImportScan', 'toolsImportSubmit',
  'toolsAddHost', 'toolsImportSshHosts', 'toolsRemoveHost', 'toolsSaveLimits', 'toolsAudit', 'toolsHostPrompts',
  'toolsAnswerHostPrompt', 'toolsPlugins',
  'toolsPluginDetails', 'toolsPluginPreview', 'toolsPluginCancel', 'toolsPluginRun', 'sandboxSnapshot', 'sandboxSave',
  'sandboxRunDetail', 'sandboxRunApply',
] as const satisfies readonly (keyof ToolsNative)[];

/** The parts of a confirmation the host shows before a command it did not plan itself runs. */
export interface Confirmation {title: string; message: string; detail: string; button: string}

/** Make renderer-supplied text safe to show in a native dialog: no bidi or line controls can disguise it. */
export function dialogText(text: string): string {
  return text.replace(/[\p{Cf}\p{Zl}\p{Zp}\p{Cc}]/gu, ' ');
}

export function serverConfirmation(name: string, command: string): Confirmation {
  return {
    title: 'Add MCP server?',
    message: `Add “${dialogText(name)}” and start it now?`,
    detail: `Oh My GUI runs this command on your computer whenever the server starts:\n\n${dialogText(command)}`,
    button: 'Add and start',
  };
}

/** Starting a registered server runs its configured command; the review names the server but never its arguments. */
export function serverStartConfirmation(name: string): Confirmation {
  return {
    title: 'Start MCP server?',
    message: `Start “${dialogText(name)}” now?`,
    detail: 'If this server is a local command, Oh My GUI runs that program now and every time the server starts. Only start servers you trust.',
    button: 'Start',
  };
}

/** Trusting or replacing an SSH host key is a permission change; the native dialog shows the real fingerprint. */
export function hostKeyConfirmation(prompt: Pick<HostPrompt, 'title' | 'body'>): Confirmation {
  return {
    title: 'Trust this SSH host key?',
    message: dialogText(prompt.title),
    detail: `${dialogText(prompt.body)}\n\nTrusting saves this key for later connections and lets remote tools reach this host. Only continue if you expected this host.`,
    button: 'Trust key',
  };
}

/** A path allowlist grants reach even on a read-only host, and every widening needs a review. */
export function limitsNeedReview(limits: HostLimits): boolean {
  return !limits.readOnly || limits.commands || limits.autoApprove || limits.allowedPaths.length > 0;
}

export function limitsConfirmation(alias: string, limits: HostLimits): Confirmation {
  const grants = [
    limits.readOnly ? 'read only' : 'read and write',
    limits.commands ? 'commands allowed' : 'no commands',
    limits.autoApprove ? 'runs without asking' : 'asks before writes and commands',
  ];
  const paths = limits.allowedPaths.length ? limits.allowedPaths.join(', ') : 'no paths allowed';
  return {
    title: 'Save host limits?',
    message: `Save these limits for “${dialogText(alias)}”?`,
    detail: `${grants.join(' · ')}\n\nAllowed paths: ${dialogText(paths)}`,
    button: 'Save limits',
  };
}

export function sandboxConfirmation(settings: SandboxSettings): Confirmation {
  const file = (path: string) => path ? dialogText(path) : 'not set';
  return {
    title: 'Review sandbox settings',
    message: 'Use these images and guest files for future sandbox sessions?',
    detail: [
      `Docker image: ${dialogText(settings.dockerImage || 'the default image')}`,
      `Docker network access: ${settings.dockerNetwork ? 'yes' : 'no'}`,
      `Firecracker kernel: ${file(settings.firecrackerKernel)}`,
      `Firecracker root filesystem: ${file(settings.firecrackerRootfs)}`,
      `QEMU disk: ${file(settings.vmDisk)}`,
      `QEMU kernel: ${file(settings.vmKernel)}`,
      'Virtual machine network access: no',
      `SSH hosts (not used by Electron): ${dialogText(settings.sshHosts.join(', ') || 'none')}`,
    ].join('\n'),
    button: 'Save settings',
  };
}

/** Applying a sandbox result mutates the original workspace, so the review names every file. */
export function sandboxApplyConfirmation(detail: SandboxRunDetail): Confirmation {
  const shown = detail.files.slice(0, 12).map(file => file.path.length > 200 ? `${file.path.slice(0, 200)}…` : file.path);
  const more = detail.filesTotal > shown.length ? ` and ${detail.filesTotal - shown.length} more` : '';
  return {
    title: 'Apply the sandbox patch?',
    message: `Apply ${detail.filesTotal} changed ${detail.filesTotal === 1 ? 'file' : 'files'} to ${dialogText(detail.workspace)}?`,
    detail: `The sandbox run “${dialogText(detail.task)}” produced this patch, and Oh My GUI applies it to the workspace that started the run.\n\n${dialogText(shown.join(', '))}${more}`,
    button: 'Apply patch',
  };
}

export function pluginConfirmation(preview: Pick<PluginPreview, 'title' | 'label' | 'operation' | 'command' | 'cwd' | 'effects' | 'warnings' | 'reload'>): Confirmation {
  const config = preview.operation === 'config';
  const change = config ? 'Oh My GUI makes this change to the native configuration:' :
    `Oh My GUI runs this command in ${dialogText(preview.cwd)}:`;
  return {
    title: `${preview.title}?`,
    message: `${dialogText(preview.title)} with ${dialogText(preview.label)}?`,
    detail: [change, preview.command, ...preview.effects, ...preview.warnings, ...(preview.reload ? [preview.reload] : [])].map(dialogText).join('\n\n'),
    button: config ? 'Apply change' : 'Run',
  };
}

function json<T>(source: string): T {
  return JSON.parse(source) as T;
}

const PLAN_TTL_MS = 5 * 60_000;

export function registerTools(handle: DesktopHandle, native: ToolsNative, dataDir: string, openExternal: (url: string) => Promise<void>): void {
  const prompting = new WeakSet<BrowserWindow>();
  // One window can show several plans at once (Configs and a docked Tools tile); each is addressed
  // by its opaque ID, so previewing or canceling one never removes another.
  const plans = new WeakMap<BrowserWindow, Map<number, PendingPlan<PluginPreview>>>();

  function surfacePlans(window: BrowserWindow): Map<number, PendingPlan<PluginPreview>> {
    let plansForWindow = plans.get(window);
    if (!plansForWindow) {
      plansForWindow = new Map();
      plans.set(window, plansForWindow);
    }
    return plansForWindow;
  }

  function dropNative(ids: readonly number[]): void {
    for (const id of ids) void native.toolsPluginCancel(dataDir, id).catch(() => {});
  }

  async function confirm(window: BrowserWindow, confirmation: Confirmation): Promise<boolean> {
    if (prompting.has(window)) throw new Error('A tools dialog is already open');
    const frame = window.webContents.mainFrame;
    prompting.add(window);
    try {
      const answer = await dialog.showMessageBox(window, {
        type: 'warning', title: confirmation.title, message: confirmation.message, detail: confirmation.detail,
        buttons: ['Cancel', confirmation.button], defaultId: 0, cancelId: 0, noLink: true,
      });
      return answer.response === 1 && !window.isDestroyed() && !window.webContents.isDestroyed() && window.webContents.mainFrame === frame;
    } finally {
      prompting.delete(window);
    }
  }

  handle(requests.toolsSnapshot, async (_window, project, harness) =>
    json<ToolsSnapshot>(await native.toolsSnapshot(dataDir, project, harness ?? undefined)));
  handle(requests.toolsSetEnabled, (_window, project, tools, enabled) =>
    native.toolsSetEnabled(dataDir, project, JSON.stringify(tools), enabled));
  handle(requests.toolsServerAction, async (window, name, action) => {
    if ((action === 'start' || action === 'restart') && !await confirm(window, serverStartConfirmation(name))) return;
    return native.toolsServerAction(dataDir, name, action);
  });
  handle(requests.toolsAddServer, async (window, form) => {
    const body = JSON.stringify(form);
    // Validate first so a field error never asks to run anything.
    const checked = json<FormResult>(await native.toolsAddServer(dataDir, body, false));
    if (checked.errors) return checked;
    if (!form.http && !await confirm(window, serverConfirmation(form.name.trim(), form.command.trim()))) return null;
    return json<FormResult>(await native.toolsAddServer(dataDir, body, true));
  });
  handle(requests.toolsImportScan, async (_window, project) => json<ImportScan>(await native.toolsImportScan(dataDir, project)));
  // Import registers servers stopped; starting one goes through the Start confirmation above.
  handle(requests.toolsImportSubmit, async (_window, scan, indices) =>
    json<ImportResult[]>(await native.toolsImportSubmit(dataDir, scan, indices)));
  handle(requests.toolsAddHost, async (_window, form) => json<FormResult>(await native.toolsAddHost(dataDir, JSON.stringify(form))));
  handle(requests.toolsImportSshHosts, async () => json<string | null>(await native.toolsImportSshHosts(dataDir)));
  handle(requests.toolsRemoveHost, (_window, alias) => native.toolsRemoveHost(dataDir, alias));
  handle(requests.toolsSaveLimits, async (window, alias, limits): Promise<HostLimitsResult> => {
    if (limitsNeedReview(limits) && !await confirm(window, limitsConfirmation(alias, limits))) return {status: 'canceled'};
    const notice = await native.toolsSaveLimits(dataDir, alias, JSON.stringify(limits));
    return {status: 'saved', notice: notice ?? null};
  });
  handle(requests.toolsAudit, async (_window, alias) => json<AuditRow[]>(await native.toolsAudit(dataDir, alias)));
  handle(requests.toolsHostPrompts, async () => json<HostPrompt[]>(await native.toolsHostPrompts(dataDir)));
  handle(requests.toolsAnswerHostPrompt, async (window, id, value) => {
    // Confirm against the host's own copy of the question, never renderer-supplied text.
    const prompts = json<HostPrompt[]>(await native.toolsHostPrompts(dataDir));
    const prompt = prompts.find(entry => entry.id === id);
    if (!prompt) throw new Error('This host question is no longer waiting');
    if (value === 'Trust' && !await confirm(window, hostKeyConfirmation(prompt))) return;
    await native.toolsAnswerHostPrompt(dataDir, String(id), value);
  });
  handle(requests.toolsPlugins, async (_window, harness, project, available) =>
    json<PluginListing>(await native.toolsPlugins(dataDir, harness, project, available)));
  handle(requests.toolsPluginDetails, async (_window, harness, project, plugin, scope) =>
    json<PluginDetails>(await native.toolsPluginDetails(dataDir, harness, project, plugin, scope ?? undefined)));
  handle(requests.toolsPluginPreview, async (window, project, action) => {
    const plansForWindow = surfacePlans(window);
    dropNative(prunePlans(plansForWindow, Date.now()));
    const preview = json<PluginPreview>(await native.toolsPluginPreview(dataDir, project, JSON.stringify(action)));
    dropNative(addPlan(plansForWindow, preview.id, preview, Date.now(), PLAN_TTL_MS));
    return preview;
  });
  handle(requests.toolsPluginCancel, async (window, id) => {
    const plansForWindow = surfacePlans(window);
    // Only this window's pending plan can be canceled; another surface's ID is ignored.
    if (!plansForWindow.has(id)) return;
    cancelPlan(plansForWindow, id, Date.now());
    await native.toolsPluginCancel(dataDir, id);
  });
  handle(requests.toolsPluginRun, async (window, id) => {
    const plansForWindow = surfacePlans(window);
    dropNative(prunePlans(plansForWindow, Date.now()));
    if (!plansForWindow.has(id)) throw new Error('Plan the plugin action again');
    const claim = await claimPlan(plansForWindow, id, Date.now(), plan => confirm(window, pluginConfirmation(plan)));
    if (claim.status === 'declined') {
      await native.toolsPluginCancel(dataDir, id).catch(() => {});
      return null;
    }
    if (claim.status === 'stale') {
      await native.toolsPluginCancel(dataDir, id).catch(() => {});
      throw new Error('Plan the plugin action again');
    }
    return json<PluginOutcome>(await native.toolsPluginRun(dataDir, id));
  });
  handle(requests.toolsOpenAgyMarketplace, () => openExternal(AGY_MARKETPLACE));
  handle(requests.sandboxSnapshot, async (_window, recheck) => json<SandboxSnapshot>(await native.sandboxSnapshot(dataDir, recheck)));
  handle(requests.sandboxSave, async (window, settings, revision) => {
    if (!await confirm(window, sandboxConfirmation(settings))) return false;
    await native.sandboxSave(dataDir, JSON.stringify(settings), revision);
    return true;
  });
  handle(requests.sandboxRunDetail, async (_window, run) => json<SandboxRunDetail>(await native.sandboxRunDetail(dataDir, run)));
  handle(requests.sandboxRunApply, async (window, run) => {
    // The native board is the authority; a run applied elsewhere has nothing left to review.
    const detail = json<SandboxRunDetail>(await native.sandboxRunDetail(dataDir, run));
    if (!detail.pending) throw new Error('This run has no patch left to apply');
    if (!await confirm(window, sandboxApplyConfirmation(detail))) return null;
    await native.sandboxRunApply(dataDir, run);
    return json<SandboxRunDetail>(await native.sandboxRunDetail(dataDir, run));
  });
}
