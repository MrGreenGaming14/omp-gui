import {parseSessionId} from './sessionId';
import {requestsFor} from './request';

export interface ModelCatalog {
  models: {selector: string; name: string; provider: string}[];
  roles: {role: string; selector: string}[];
}
export type ModelField = string | number | boolean;
export interface ModelOverride {selector: string; fields: Record<string, ModelField>}
export interface CustomProvider {id: string; baseUrl: string; api: string; models: string[]}
export interface HarnessDefault {harness: string; name: string; configPath: string; model: string; effort: string; efforts: string[]}
export interface ModelSettings {
  revision: string;
  stamp: string;
  models: {selector: string; enabled: boolean}[];
  providers: {id: string; name: string; enabled: boolean}[];
  overrides: ModelOverride[];
  customProviders: CustomProvider[];
  harnesses: HarnessDefault[];
  apis: string[];
  overrideFields: {key: string; kind: 'text' | 'count' | 'flag'}[];
}
export type ModelSettingsChange =
  | {kind: 'model' | 'provider'; id: string; enabled: boolean}
  | {kind: 'override'; value: ModelOverride}
  | {kind: 'removeOverride' | 'removeCustomProvider'; id: string}
  | {kind: 'customProvider'; value: CustomProvider}
  | {kind: 'harness'; id: string; beforeModel: string; beforeEffort: string; model: string; effort: string};

export interface AgentDraft {
  name: string; description: string; model: string[]; thinking: string; tools: string[]; spawns: string[]; body: string;
}
export interface AgentRef {id: string; revision: string}
export interface AgentDefinition extends AgentRef {name: string; scope: 'user' | 'project'; enabled: boolean}
export interface AgentDefinitions {agents: AgentDefinition[]; problems: string[]}
export interface AgentChoices {tools: string[]; thinking: string[]; toolNotice: string | null}
export interface AgentTarget {session: string | null; projectToken: string | null}
export type AgentChange =
  | {kind: 'save'; base: AgentRef | null; template: AgentRef | null; replace: AgentRef | null; draft: AgentDraft}
  | {kind: 'enabled'; base: AgentRef; enabled: boolean}
  | {kind: 'delete'; base: AgentRef};

export interface ManagedRules {
  kind: 'managed'; name: string; description: string; allowed: string[]; disallowed: string[];
  notes: string; routing: {agent: string; note: string}[]; steps: string[]; blocks: {heading: string; text: string}[];
}
export type WorkflowRules = ManagedRules | {kind: 'none'} | {kind: 'external' | 'handWritten'; text: string};
export interface Workflow {role: string; models: string[]; rules: WorkflowRules}
export interface Workflows {workflows: Workflow[]; revision: string}
export type WorkflowChange = {kind: 'save'; previousRole: string | null; workflow: Workflow} | {kind: 'delete'; role: string};

export interface DomainScreensApi {
  modelsCatalog(): Promise<ModelCatalog>;
  modelsSettings(): Promise<ModelSettings>;
  modelsSettingsStamp(): Promise<string>;
  modelsEdit(revision: string, change: ModelSettingsChange): Promise<ModelSettings | null>;
  agentDefinitions(target: AgentTarget): Promise<AgentDefinitions>;
  agentDefinitionDraft(target: AgentTarget, agent: AgentRef): Promise<AgentDraft>;
  agentDefinitionChoices(target: AgentTarget): Promise<AgentChoices>;
  agentDefinitionEdit(target: AgentTarget, change: AgentChange): Promise<{listing: AgentDefinitions; selected: string | null; draft: AgentDraft | null} | null>;
  workflowAgents(session: string | null, stamp: string | null): Promise<{stamp: string | null; agents: Pick<AgentDefinition, 'name' | 'enabled'>[]} | null>;
  workflowDefinitions(revision: string | null): Promise<Workflows | null>;
  workflowEdit(revision: string, change: WorkflowChange): Promise<Workflows | null>;
}

const utf8 = new TextEncoder();
function invalid(): never { throw new TypeError('Invalid model, agent, or workflow request'); }
function record(value: unknown, ...keys: string[]): Record<string, unknown> {
  if (value === null || typeof value !== 'object' || ![Object.prototype, null].includes(Object.getPrototypeOf(value))) return invalid();
  if (keys.length && (Reflect.ownKeys(value).length !== keys.length || keys.some(key => !Object.hasOwn(value, key)))) return invalid();
  return value as Record<string, unknown>;
}
function text(value: unknown, max = 1024): string {
  return typeof value === 'string' && !value.includes('\0') && utf8.encode(value).length <= max ? value : invalid();
}
function flag(value: unknown): boolean { return typeof value === 'boolean' ? value : invalid(); }
function digest(value: unknown): string {
  return typeof value === 'string' && /^[a-f0-9]{64}$/.test(value) ? value : invalid();
}
function array<T>(value: unknown, parse: (item: unknown) => T): T[] {
  return Array.isArray(value) && value.length <= 128 ? Array.from(value, parse) : invalid();
}
function list(value: unknown, max = 1024): string[] { return array(value, item => text(item, max)); }
function nullable<T>(value: unknown, parse: (item: unknown) => T): T | null { return value === null ? null : parse(value); }
function ref(value: unknown): AgentRef {
  const {id, revision} = record(value, 'id', 'revision');
  return {id: digest(id), revision: digest(revision)};
}
function target(value: unknown): AgentTarget {
  const {session, projectToken} = record(value, 'session', 'projectToken');
  if (projectToken !== null && (session !== null || typeof projectToken !== 'string' || !/^[0-9a-f-]{36}$/.test(projectToken))) return invalid();
  return {session: session === null ? null : parseSessionId(session), projectToken};
}
function modelChange(value: unknown): ModelSettingsChange {
  const {kind} = record(value);
  switch (kind) {
    case 'model': case 'provider': {
      const {id, enabled} = record(value, 'kind', 'id', 'enabled');
      return {kind, id: text(id), enabled: flag(enabled)};
    }
    case 'removeOverride': case 'removeCustomProvider': return {kind, id: text(record(value, 'kind', 'id').id)};
    case 'override': {
      const {selector, fields} = record(record(value, 'kind', 'value').value, 'selector', 'fields');
      const entries = Object.entries(record(fields));
      if (entries.length > 8) return invalid();
      return {kind, value: {selector: text(selector), fields: Object.fromEntries(entries.map(([key, field]) => {
        if (!/^[A-Za-z]{1,40}$/.test(key)) return invalid();
        return [key, typeof field === 'boolean' || typeof field === 'number' && Number.isSafeInteger(field) ? field : text(field)];
      }))}};
    }
    case 'customProvider': {
      const {id, baseUrl, api, models} = record(record(value, 'kind', 'value').value, 'id', 'baseUrl', 'api', 'models');
      return {kind, value: {id: text(id, 128), baseUrl: text(baseUrl, 2048), api: text(api, 64), models: list(models)}};
    }
    case 'harness': {
      const {id, beforeModel, beforeEffort, model, effort} = record(value, 'kind', 'id', 'beforeModel', 'beforeEffort', 'model', 'effort');
      return {kind, id: text(id, 64), beforeModel: text(beforeModel), beforeEffort: text(beforeEffort, 64), model: text(model), effort: text(effort, 64)};
    }
    default: return invalid();
  }
}
function agentChange(value: unknown): AgentChange {
  const {kind} = record(value);
  switch (kind) {
    case 'save': {
      const {base, template, replace, draft} = record(value, 'kind', 'base', 'template', 'replace', 'draft');
      const {name, description, model, thinking, tools, spawns, body} = record(draft, 'name', 'description', 'model', 'thinking', 'tools', 'spawns', 'body');
      if (base !== null && template !== null) return invalid();
      return {kind, base: nullable(base, ref), template: nullable(template, ref), replace: nullable(replace, ref),
        draft: {name: text(name, 64), description: text(description, 4096), model: list(model), thinking: text(thinking, 64), tools: list(tools), spawns: list(spawns), body: text(body, 256 * 1024)}};
    }
    case 'enabled': {
      const {base, enabled} = record(value, 'kind', 'base', 'enabled');
      return {kind, base: ref(base), enabled: flag(enabled)};
    }
    case 'delete': return {kind, base: ref(record(value, 'kind', 'base').base)};
    default: return invalid();
  }
}
function workflowChange(value: unknown): WorkflowChange {
  const {kind} = record(value);
  if (kind === 'delete') return {kind, role: text(record(value, 'kind', 'role').role, 128)};
  if (kind !== 'save') return invalid();
  const {previousRole, workflow} = record(value, 'kind', 'previousRole', 'workflow');
  const {role, models, rules} = record(workflow, 'role', 'models', 'rules');
  const ruleKind = record(rules).kind;
  let parsed: WorkflowRules;
  if (ruleKind === 'managed') {
    const {name, description, allowed, disallowed, notes, routing, steps, blocks} = record(rules, 'kind', 'name', 'description', 'allowed', 'disallowed', 'notes', 'routing', 'steps', 'blocks');
    parsed = {kind: ruleKind, name: text(name), description: text(description, 4096), allowed: list(allowed), disallowed: list(disallowed),
      notes: text(notes, 256 * 1024), steps: list(steps, 4096), routing: array(routing, row => {
        const {agent, note} = record(row, 'agent', 'note');
        return {agent: text(agent), note: text(note, 4096)};
      }), blocks: array(blocks, row => {
        const {heading, text: markdown} = record(row, 'heading', 'text');
        return {heading: text(heading), text: text(markdown, 256 * 1024)};
      })};
  } else if (ruleKind === 'external' || ruleKind === 'handWritten') {
    parsed = {kind: ruleKind, text: text(record(rules, 'kind', 'text').text, 256 * 1024)};
  } else if (ruleKind === 'none') {
    record(rules, 'kind');
    parsed = {kind: ruleKind};
  } else return invalid();
  if (utf8.encode(JSON.stringify(parsed)).length > 512 * 1024) return invalid();
  return {kind, previousRole: nullable(previousRole, role => text(role, 128)), workflow: {role: text(role, 128), models: list(models), rules: parsed}};
}

const request = requestsFor<DomainScreensApi>();

export const domainScreensRequests = {
  modelsCatalog: request('modelsCatalog', 0, (): [] => []),
  modelsSettings: request('modelsSettings', 0, (): [] => []),
  modelsSettingsStamp: request('modelsSettingsStamp', 0, (): [] => []),
  modelsEdit: request('modelsEdit', 2, ([revision, change]): [string, ModelSettingsChange] => [digest(revision), modelChange(change)]),
  agentDefinitions: request('agentDefinitions', 1, ([value]): [AgentTarget] => [target(value)]),
  agentDefinitionDraft: request('agentDefinitionDraft', 2, ([value, agent]): [AgentTarget, AgentRef] => [target(value), ref(agent)]),
  agentDefinitionChoices: request('agentDefinitionChoices', 1, ([value]): [AgentTarget] => [target(value)]),
  agentDefinitionEdit: request('agentDefinitionEdit', 2, ([value, change]): [AgentTarget, AgentChange] => [target(value), agentChange(change)]),
  workflowAgents: request('workflowAgents', 2, ([session, stamp]): [string | null, string | null] =>
    [nullable(session, parseSessionId), nullable(stamp, digest)]),
  workflowDefinitions: request('workflowDefinitions', 1, ([revision]): [string | null] => [nullable(revision, digest)]),
  workflowEdit: request('workflowEdit', 2, ([revision, change]): [string, WorkflowChange] => [digest(revision), workflowChange(change)]),
};
