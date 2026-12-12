import {hostPathError} from '../shared/tools';
import type {
  Availability, Capability, PeerRow, PluginAction, PluginActionKind, PluginDetails, PluginHarness, PluginRow, ProviderStatus,
  RemoteHostRow, SandboxRun, ServerRow, ToolGroup, ToolRow,
} from '../shared/tools';

export type ToolsSection = 'builtin' | 'plugins' | 'servers' | 'hosts' | 'peers';
export type Tone = 'ok' | 'muted' | 'warn' | 'danger';

/** Tool lists longer than this collapse to their first PREVIEW rows until "Show all". */
export const COLLAPSE_AT = 8;
export const PREVIEW = 6;
/** Rows one expanded plugin catalog shows before offering more. */
export const CATALOG_PAGE = 50;
export const OTHER_CATALOG = 'Other';
export const NO_OMP_MARKETPLACES = 'No omp plugin marketplaces are configured.';

export function hit(query: string, ...texts: (string | null | undefined)[]): boolean {
  const needle = query.trim().toLowerCase();
  return !needle || texts.some(text => text?.toLowerCase().includes(needle));
}

export function shownGroups(groups: ToolGroup[], query: string): ToolGroup[] {
  const filtering = Boolean(query.trim());
  return groups
    .map(group => ({...group, tools: group.tools.filter(tool => hit(query, tool.name, tool.description))}))
    .filter(group => !filtering || group.tools.length > 0);
}

/** A server whose name matches shows every tool; otherwise only the tools that match. */
export function shownServers(servers: ServerRow[], query: string): {server: ServerRow; tools: ToolRow[]}[] {
  return servers.flatMap(server => {
    const all = hit(query, server.name);
    const tools = all ? server.tools : server.tools.filter(tool => hit(query, tool.name, tool.description));
    return all || tools.length ? [{server, tools}] : [];
  });
}

export function serverToolState(server: ServerRow): 'on' | 'off' | 'mixed' {
  const enabled = server.tools.filter(tool => tool.enabled).length;
  return enabled === server.tools.length ? 'on' : enabled === 0 ? 'off' : 'mixed';
}

export function serverStatus(server: ServerRow): {label: string; tone: Tone} {
  switch (server.status) {
    case 'running': return {label: 'running', tone: 'ok'};
    case 'starting': return {label: 'starting', tone: 'muted'};
    case 'stopped': return {label: 'stopped', tone: 'muted'};
    case 'error': return {label: `error: ${server.error ?? 'unknown'}`, tone: 'danger'};
  }
}

export function availabilityTone(availability: Availability): Tone {
  return availability === 'ready' ? 'ok' : availability === 'notConfigured' ? 'muted' : 'danger';
}

export function availabilityLabel(availability: Availability | undefined): string {
  return availability === 'ready' ? 'Ready' : availability === 'notConfigured' ? 'Not configured'
    : availability === 'unavailable' ? 'Unavailable' : 'Checking…';
}

export function hostTarget(host: RemoteHostRow): string {
  return `${host.user ? `${host.user}@` : ''}${host.host}${host.port ? `:${host.port}` : ''}${host.proxyJump ? ` via ${host.proxyJump}` : ''}`;
}

export function hostSummary(host: RemoteHostRow): string {
  const flags = [
    host.readOnly ? 'read only' : 'read write',
    host.commands ? 'commands allowed' : 'no commands',
    host.autoApprove ? 'runs without asking' : 'asks first',
  ];
  return `${flags.join(' · ')} · ${host.allowedPaths.length ? host.allowedPaths.join(', ') : 'no paths'}`;
}

export function addAllowedPath(paths: readonly string[], input: string): {paths: string[]} | {error: string} {
  const path = input.trim();
  if (!path) return {error: 'required'};
  const error = hostPathError(paths, path);
  if (error) return {error};
  return {paths: [...paths, path]};
}

export interface PeerMatrixRow {label: string; allowed: boolean[]}

/** Rows of the tools each shown peer's grant allows; a picked peer hides tools it can't use. */
export function peerMatrix(peers: PeerRow[], builtin: string[], servers: {server: ServerRow; tools: ToolRow[]}[], filter: string | null): {peers: PeerRow[]; rows: PeerMatrixRow[]} {
  const shown = peers.filter(peer => filter === null || peer.key === filter);
  const tools: [string, string][] = [
    ...builtin.map((name): [string, string] => ['', name]),
    ...servers.flatMap(({server, tools}) => tools.map((tool): [string, string] => [server.name, tool.name])),
  ];
  const rows = tools.flatMap(([server, tool]) => {
    const allowed = shown.map(peer => server ? peer.tools.some(([s, t]) => s === server && t === tool) : peer.builtin);
    if (filter !== null && !allowed.includes(true)) return [];
    return [{label: server ? `${server} / ${tool}` : tool, allowed}];
  });
  return {peers: shown, rows};
}

export function utc(atMs: number): string {
  return `${new Date(atMs).toISOString().slice(0, 19).replace('T', ' ')} UTC`;
}

// ---- Plugins ----

export type StateFilter = 'any' | 'installed' | 'configured' | 'missing';
export interface PluginFilters {harness: PluginHarness | null; state: StateFilter; catalog: string | null; component: string | null}
export const NO_FILTERS: PluginFilters = {harness: null, state: 'any', catalog: null, component: null};
export const COMPONENT_KINDS: [string, string][] = [
  ['skill', 'Skills'], ['command', 'Commands'], ['agent', 'Agents'], ['rule', 'Rules'], ['mcpServer', 'MCP servers'],
  ['hook', 'Hooks'], ['lsp', 'LSP servers'], ['extension', 'Extensions'],
];

export interface CatalogGroup {name: string; rows: PluginRow[]}

export function groupCatalogs(rows: PluginRow[]): CatalogGroup[] {
  const groups = new Map<string, PluginRow[]>();
  for (const row of rows) {
    const name = row.catalog ?? OTHER_CATALOG;
    const group = groups.get(name);
    if (group) group.push(row);
    else groups.set(name, [row]);
  }
  return [...groups].sort(([a], [b]) => a.localeCompare(b))
    .map(([name, rows]) => ({name, rows: rows.sort((a, b) => a.name.localeCompare(b.name) || a.id.localeCompare(b.id))}));
}

/** Whether a row was inspected and its bundle lists a component of the kind; undefined when unknown. */
export function hasComponent(details: PluginDetails | null | undefined, kind: string): boolean | undefined {
  return details?.components?.some(component => component.kind === kind);
}

function pluginMatch(row: PluginRow, filters: PluginFilters, query: string, details?: PluginDetails): boolean | undefined {
  if (filters.state === 'installed' && (row.installed === 'no' || row.installed === 'configured')) return false;
  if (filters.state === 'configured' && row.installed !== 'configured') return false;
  if (filters.state === 'missing' && row.installed !== 'no') return false;
  if (filters.catalog !== null && row.catalog !== filters.catalog) return false;
  if (!hit(query, row.name, row.id, row.publisher, row.description, row.catalog)) return false;
  return filters.component === null || hasComponent(row.details ?? details, filters.component);
}

/** Only rows matching the rest of the search can be missing a component inspection. */
export function shownPlugins(
  harness: PluginHarness, installed: PluginRow[], available: PluginRow[], filters: PluginFilters, query: string,
  details: Record<string, {value?: PluginDetails}>,
) {
  let uninspected = 0;
  function matches(row: PluginRow) {
    const inspected = filters.component && !row.details ? details[detailKey(harness, row)]?.value : undefined;
    const match = pluginMatch(row, filters, query, inspected);
    if (match === undefined) uninspected++;
    return match;
  }
  const filtering = filtersRows(filters, query);
  const rows = filtering ? installed.filter(matches) : installed;
  const groups = groupCatalogs(filtering ? available.filter(matches) : available);
  return {rows, groups, uninspected};
}

function filtersRows(filters: PluginFilters, query: string): boolean {
  return Boolean(query.trim()) || filters.state !== 'any' || filters.catalog !== null || filters.component !== null;
}

export function narrowing(filters: PluginFilters, query: string): boolean {
  return filters.harness !== null || filtersRows(filters, query);
}

export function installedLabel(row: PluginRow): string {
  switch (row.installed) {
    case 'no': return 'not installed';
    case 'configured': return 'configured; load not verified';
    case 'enabled': return 'installed, enabled';
    case 'disabled': return 'installed, disabled';
    case 'installed': return 'installed';
  }
}

export function pluginFacts(row: PluginRow): string {
  const metadata = ([['catalog', row.catalog], ['version', row.version], ['scope', row.scope]] as const)
    .filter(([, value]) => value).map(([key, value]) => `${key} ${value}`);
  if (row.installed !== 'no') metadata.unshift(installedLabel(row));
  return metadata.join(' · ');
}

/** Codex and Antigravity act user-wide; the others ask where an Install goes. */
export function scoped(harness: PluginHarness): boolean {
  return harness !== 'codex' && harness !== 'antigravity';
}

/** The action a native capability plans; an Install on a scoped harness leaves its scope to the chooser. */
export function actionFor(harness: PluginHarness, row: PluginRow, kind: PluginActionKind): PluginAction {
  const scope = !scoped(harness) ? 'user' : kind === 'install' ? null : row.scope;
  return {harness, kind, target: row.id, scope};
}

/** Whether a native capability opens the scope chooser rather than a preview. */
export function choosesScope(capability: Capability, action: PluginAction): boolean {
  return capability.kind === 'install' && action.scope === null;
}

export function detailKey(harness: PluginHarness, row: Pick<PluginRow, 'id' | 'scope'>): string {
  return JSON.stringify([harness, row.id, row.scope]);
}

// ---- Sandbox ----

export function sandboxEmptyText(statuses: ProviderStatus[] | null): string {
  if (!statuses) return 'Checking which sandboxes this machine can run…';
  const ready = statuses.filter(status => status.availability === 'ready').map(status => status.label);
  return ready.length
    ? `No sandbox_task runs yet. Start a local omp session with Full access and a version that supports restricted workers. Ready here: ${ready.join(', ')}.`
    : "No sandbox provider can run on this machine, so sessions don't get sandbox_task. The settings say what each one needs.";
}

/** A run's state and size as its list row shows them. */
export function sandboxRunSummary(run: SandboxRun): string {
  if (run.state === 'running') return 'Running…';
  if (run.state === 'failed') return run.error ? `Failed: ${run.error}` : 'Failed';
  if (!run.isolated) return 'Done in the workspace';
  if (run.files === 0) return 'Done, no changes';
  const counts = `${run.files} ${run.files === 1 ? 'file' : 'files'} +${run.added} −${run.removed}`;
  return run.applied ? `${counts} · applied` : run.pending ? `${counts} · patch` : counts;
}

export function parseSshHosts(text: string): string[] {
  return text.split(/[,\s]+/u).filter(Boolean);
}
