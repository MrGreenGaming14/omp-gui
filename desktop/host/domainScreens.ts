import type {BrowserWindow, MessageBoxOptions, MessageBoxReturnValue} from 'electron';
import {domainScreensRequests as requests, type AgentTarget} from '../shared/domainScreens';
import type {DesktopHandle} from './feature-host';

export interface DomainScreensNative {
  sessionProjectRoot(dataDir: string, session: string, protectData?: boolean): Promise<string>;
  modelsCatalog(dataDir: string): Promise<string>;
  modelsSettings(dataDir: string): Promise<string>;
  modelsSettingsStamp(dataDir: string): Promise<string>;
  modelsEdit(dataDir: string, revision: string, change: string): Promise<string>;
  agentDefinitions(dataDir: string, project: string | null): Promise<string>;
  agentDefinitionDraft(dataDir: string, project: string | null, agent: string): Promise<string>;
  agentDefinitionChoices(dataDir: string, project: string | null): Promise<string>;
  agentDefinitionEdit(dataDir: string, project: string | null, change: string): Promise<string>;
  workflowAgents(dataDir: string, project: string | null, stamp: string | null): Promise<string>;
  workflowDefinitions(dataDir: string, revision: string | null): Promise<string>;
  workflowEdit(dataDir: string, revision: string, change: string): Promise<string>;
}

export function registerDomainScreens(handle: DesktopHandle, native: DomainScreensNative, dataDir: string,
  preferencesProject: (window: BrowserWindow, token: string | null) => string | null,
  showConfirmation: (window: BrowserWindow, options: MessageBoxOptions) => Promise<MessageBoxReturnValue>,
) {
  const prompting = new WeakSet<BrowserWindow>();
  async function confirm(window: BrowserWindow, title: string, detail: string, label: string) {
    if (prompting.has(window)) throw new Error('A confirmation is already open');
    prompting.add(window);
    const frame = window.webContents.mainFrame;
    try {
      const answer = await showConfirmation(window, {type: 'warning', title, message: title, detail,
        buttons: ['Cancel', label], cancelId: 0, defaultId: 0, noLink: true});
      return answer.response === 1 && !window.isDestroyed() && !window.webContents.isDestroyed() && window.webContents.mainFrame === frame;
    } finally {
      prompting.delete(window);
    }
  }
  async function project(window: BrowserWindow, target: AgentTarget) {
    if (target.projectToken !== null) return preferencesProject(window, target.projectToken);
    // Sessions without a registered local folder still have access to user agents.
    return target.session === null ? null : native.sessionProjectRoot(dataDir, target.session, true).catch(() => null);
  }

  handle(requests.modelsCatalog, async () => JSON.parse(await native.modelsCatalog(dataDir)));
  handle(requests.modelsSettings, async () => JSON.parse(await native.modelsSettings(dataDir)));
  handle(requests.modelsSettingsStamp, () => native.modelsSettingsStamp(dataDir));
  handle(requests.modelsEdit, async (window, revision, change) => {
    if (change.kind === 'removeCustomProvider' && !await confirm(window, 'Remove this custom provider?',
      'This removes its configuration, including any credentials stored with that provider.', 'Remove provider')) return null;
    return JSON.parse(await native.modelsEdit(dataDir, revision, JSON.stringify(change)));
  });
  handle(requests.agentDefinitions, async (window, target) => JSON.parse(await native.agentDefinitions(dataDir, await project(window, target))));
  handle(requests.agentDefinitionDraft, async (window, target, agent) =>
    JSON.parse(await native.agentDefinitionDraft(dataDir, await project(window, target), JSON.stringify(agent))));
  handle(requests.agentDefinitionChoices, async (window, target) => JSON.parse(await native.agentDefinitionChoices(dataDir, await project(window, target))));
  handle(requests.agentDefinitionEdit, async (window, target, change) => {
    const folder = await project(window, target);
    const deleting = change.kind === 'delete';
    if (deleting || change.kind === 'save' && change.replace) {
      if (!await confirm(window, deleting ? 'Delete this agent definition?' : 'Replace the existing agent definition?',
        'This affects new omp sessions. Sessions that are already running keep their loaded definitions.', deleting ? 'Delete agent' : 'Replace agent')) return null;
      if (folder !== await project(window, target)) throw new Error('The project folder changed. Reload the agent definitions first.');
    }
    return JSON.parse(await native.agentDefinitionEdit(dataDir, folder, JSON.stringify(change)));
  });
  handle(requests.workflowAgents, async (window, session, stamp) =>
    JSON.parse(await native.workflowAgents(dataDir, await project(window, {session, projectToken: null}), stamp)));
  handle(requests.workflowDefinitions, async (_, revision) => JSON.parse(await native.workflowDefinitions(dataDir, revision)));
  handle(requests.workflowEdit, async (window, revision, change) => {
    if (change.kind === 'delete' && !await confirm(window, 'Delete this workflow?',
      `The model role and matching RULES.md section for “${change.role}” will be removed.`, 'Delete workflow')) return null;
    return JSON.parse(await native.workflowEdit(dataDir, revision, JSON.stringify(change)));
  });
}
