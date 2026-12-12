import {dialog, type BrowserWindow} from 'electron';
import {randomUUID} from 'node:crypto';
import {realpath} from 'node:fs/promises';
import {preferencesRequests as requests, type ConfiguredTools, type DocumentRow, type RoleInventory,
  type PreferencesDocument, type PreferencesProject, type PreferencesSettings} from '../shared/preferences';
import type {DesktopHandle} from './feature-host';

export interface PreferencesNative {
  preferencesDocuments(dataDir: string, project: string | null, tab: string): Promise<string>;
  preferencesReadDocument(dataDir: string, project: string | null, key: string): Promise<string>;
  preferencesEditRule(dataDir: string, project: string | null, edit: string): Promise<string>;
  preferencesModelRoles(dataDir: string): Promise<string>;
  preferencesEditModelRole(dataDir: string, edit: string): Promise<void>;
  preferencesTools(dataDir: string): Promise<string>;
  preferencesSettings(dataDir: string): Promise<string>;
  preferencesEditSetting(dataDir: string, edit: string): Promise<string>;
}

function nativeJson<T>(source: string): T {
  return JSON.parse(source) as T;
}

export function registerPreferences(handle: DesktopHandle, native: PreferencesNative, dataDir: string) {
  const projects = new WeakMap<BrowserWindow, PreferencesProject>();
  const prompting = new WeakSet<BrowserWindow>();
  function projectPath(window: BrowserWindow, token: string | null): string | null {
    if (token === null) return null;
    const project = projects.get(window);
    if (!project || project.token !== token) throw new Error('Choose the project folder again');
    return project.label;
  }
  async function prompt<T>(window: BrowserWindow, action: () => Promise<T>): Promise<T | null> {
    if (prompting.has(window)) throw new Error('A preferences dialog is already open');
    const frame = window.webContents.mainFrame;
    prompting.add(window);
    try {
      const answer = await action();
      if (window.isDestroyed() || window.webContents.isDestroyed() || window.webContents.mainFrame !== frame) return null;
      return answer;
    } finally {
      prompting.delete(window);
    }
  }

  handle(requests.preferencesChooseProject, async window => {
    const answer = await prompt(window, () => dialog.showOpenDialog(window, {
      title: 'Choose a project folder for Configs', properties: ['openDirectory'],
      defaultPath: projects.get(window)?.label,
    }));
    if (!answer || answer.canceled || !answer.filePaths[0]) return null;
    const label = await realpath(answer.filePaths[0]);
    const project = {token: randomUUID(), label};
    projects.set(window, project);
    return project;
  });
  handle(requests.preferencesDocuments, async (window, project, tab) =>
    nativeJson<DocumentRow[]>(await native.preferencesDocuments(dataDir, projectPath(window, project), tab)));
  handle(requests.preferencesReadDocument, async (window, project, key) =>
    nativeJson<PreferencesDocument>(await native.preferencesReadDocument(dataDir, projectPath(window, project), JSON.stringify(key))));
  handle(requests.preferencesEditRule, async (window, project, edit) => {
    if (edit.text === null) {
      // Validate the grant before asking and resolve it again before mutating.
      projectPath(window, project);
      const name = edit.key.name.replace(/[\p{Cf}\p{Zl}\p{Zp}]/gu, ' ');
      const answer = await prompt(window, () => dialog.showMessageBox(window, {
        type: 'warning', title: 'Delete rule?', message: `Delete “${name}”?`,
        detail: edit.key.scope === 'global'
          ? 'This removes the instruction file for all projects.'
          : 'This removes the instruction file from the selected project.',
        buttons: ['Cancel', 'Delete rule'], defaultId: 0, cancelId: 0, noLink: true,
      }));
      if (answer?.response !== 1) return null;
    }
    return nativeJson<PreferencesDocument>(await native.preferencesEditRule(dataDir, projectPath(window, project), JSON.stringify(edit)));
  });
  handle(requests.preferencesModelRoles, async () => nativeJson<RoleInventory>(await native.preferencesModelRoles(dataDir)));
  handle(requests.preferencesEditModelRole, (_window, change) => native.preferencesEditModelRole(dataDir, JSON.stringify(change)));
  handle(requests.preferencesTools, async () => nativeJson<ConfiguredTools>(await native.preferencesTools(dataDir)));
  handle(requests.preferencesSettings, async () => nativeJson<PreferencesSettings>(await native.preferencesSettings(dataDir)));
  handle(requests.preferencesEditSetting, async (window, change) => {
    if ((change.kind === 'appRules' || change.kind === 'interopHarness' || change.kind === 'interopCallerMode') &&
        change.harness === 'antigravity' && change.value) {
      const [action, message] = change.kind === 'appRules'
        ? ['Enable App rules', 'This sends app instructions to Antigravity sessions.']
        : change.kind === 'interopCallerMode'
          ? ['Use Antigravity permissions', 'With session tools enabled, Auto can grant children Full access to edit files and run commands without asking.']
          : change.injection
            ? ['Enable session tools', 'New Antigravity sessions can call app tools and delegate work to enabled targets.']
            : ['Allow delegation', 'Other sessions can start Antigravity tasks using your signed-in CLI and plan quota.'];
      const answer = await prompt(window, () => dialog.showMessageBox(window, {
        type: 'warning', title: `${action} for Antigravity?`, message,
        detail: 'Use the official, unmodified agy CLI with your own account. Antigravity terms, §6: https://antigravity.google/terms',
        buttons: ['Cancel', action], defaultId: 0, cancelId: 0, noLink: true,
      }));
      if (answer?.response !== 1) return null;
    }
    return nativeJson<PreferencesSettings>(await native.preferencesEditSetting(dataDir, JSON.stringify(change)));
  });
  return projectPath;
}
