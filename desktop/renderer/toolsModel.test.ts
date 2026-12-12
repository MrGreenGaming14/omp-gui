import assert from 'node:assert/strict';
import {test} from 'node:test';
import type {PeerRow, PluginDetails, PluginRow, ProviderStatus, RemoteHostRow, ServerRow, ToolRow} from '../shared/tools';
import {
  addAllowedPath, actionFor, availabilityLabel, choosesScope, groupCatalogs, hasComponent, hostSummary, installedLabel,
  detailKey, parseSshHosts, peerMatrix, shownPlugins, sandboxEmptyText, serverStatus, serverToolState, shownServers, NO_FILTERS,
} from './toolsModel';

function tool(name: string, enabled = true): ToolRow {
  return {name, description: `${name} does things`, enabled, details: []};
}

function server(name: string, tools: ToolRow[], overrides: Partial<ServerRow> = {}): ServerRow {
  return {name, transport: name, status: 'running', error: null, hosted: false, surface: false, note: null, tools, ...overrides};
}

function extension(kind: string, name = 'one'): {kind: string; label: string; name: string} {
  return {kind, label: kind, name};
}

function row(id: string, overrides: Partial<PluginRow> = {}): PluginRow {
  return {
    id, name: id, catalog: null, version: null, scope: null, description: null, publisher: null, homepage: null,
    source: null, installed: 'no', details: null, capabilities: [], ...overrides,
  };
}

function details(components: PluginDetails['components']): PluginDetails {
  return {components, componentsError: null, facts: [], warnings: []};
}

test('a server name match shows every tool while a tool match shows only that tool', () => {
  const tools = [tool('read'), tool('write'), tool('bash')];
  const rows = [server('files', tools), server('shell', [tool('bash')])];
  assert.deepEqual(shownServers(rows, 'files').map(({server, tools}) => [server.name, tools.length]), [['files', 3]]);
  assert.deepEqual(shownServers(rows, 'write').map(({server, tools}) => [server.name, tools.map(item => item.name)]), [['files', ['write']]]);
  assert.deepEqual(shownServers(rows, 'nothing'), []);
});

test('server tool state reports whether all, none or some tools are on', () => {
  assert.equal(serverToolState(server('all', [tool('a'), tool('b')])), 'on');
  assert.equal(serverToolState(server('none', [tool('a', false), tool('b', false)])), 'off');
  assert.equal(serverToolState(server('mixed', [tool('a'), tool('b', false)])), 'mixed');
  assert.equal(serverToolState(server('empty', [])), 'on');
});

test('an error server shows its message and only a running server is ok', () => {
  assert.deepEqual(serverStatus(server('down', [], {status: 'error', error: 'spawn failed'})), {label: 'error: spawn failed', tone: 'danger'});
  assert.deepEqual(serverStatus(server('up', [], {status: 'running'})), {label: 'running', tone: 'ok'});
  assert.deepEqual(serverStatus(server('off', [], {status: 'stopped'})), {label: 'stopped', tone: 'muted'});
  assert.equal(availabilityLabel(undefined), 'Checking…');
});

test('allowed paths must be absolute, have no parent segments and appear once', () => {
  assert.deepEqual(addAllowedPath(['/srv'], ' /work/..cache '), {paths: ['/srv', '/work/..cache']});
  assert.deepEqual(addAllowedPath(['/srv'], '/srv'), {error: 'path is already allowed'});
  for (const path of ['srv', '~/project', '/srv/..', '/srv/../other']) {
    assert.deepEqual(addAllowedPath([], path), {error: 'Use an absolute path without “..” segments.'});
  }
  assert.deepEqual(addAllowedPath([], '  '), {error: 'required'});
});

test('a peer grant covers only the tools it lists, and filtered peers hide tools none of them may use', () => {
  const peers: PeerRow[] = [
    {key: 'a', name: 'Alpha', builtin: true, tools: [['files', 'read'], ['shell', 'bash']]},
    {key: 'b', name: 'Beta', builtin: false, tools: [['files', 'read']]},
  ];
  const servers = [{server: server('files', [tool('read'), tool('write')]), tools: [tool('read'), tool('write')]}];
  const matrix = peerMatrix(peers, ['task'], servers, null);
  assert.deepEqual(matrix.rows, [
    {label: 'task', allowed: [true, false]},
    {label: 'files / read', allowed: [true, true]},
    {label: 'files / write', allowed: [false, false]},
  ]);
  const narrowed = peerMatrix(peers, ['task'], servers, 'b');
  assert.deepEqual(narrowed.peers.map(peer => peer.key), ['b']);
  assert.deepEqual(narrowed.rows, [{label: 'files / read', allowed: [true]}]);
});

test('catalogs group unnamed plugins under Other and sort names and rows', () => {
  const groups = groupCatalogs([row('z', {name: 'Zeta', catalog: 'main'}), row('b'), row('a', {name: 'Alpha', catalog: 'main'}), row('0')]);
  assert.deepEqual(groups.map(group => [group.name, group.rows.map(plugin => plugin.id)]), [['main', ['a', 'z']], ['Other', ['0', 'b']]]);
});

test('plugin filters use row metadata, inspected components and the shared search', () => {
  const inspected = details([extension('skill'), extension('hook')]);
  const plugin = row('formatter', {
    name: 'Formatter', publisher: 'Acme', description: 'Formats code', catalog: 'main', installed: 'enabled', details: inspected,
  });
  const missing = row('linter', {name: 'Linter', catalog: 'main', installed: 'no'});
  const search = (filters = NO_FILTERS, query = '') => shownPlugins('omp', [plugin], [missing], filters, query, {});
  assert.deepEqual(search().rows, [plugin]);
  assert.deepEqual(search({...NO_FILTERS, state: 'missing'}).rows, []);
  assert.deepEqual(search({...NO_FILTERS, state: 'installed'}).groups, []);
  assert.deepEqual(search({...NO_FILTERS, catalog: 'other'}).rows, []);
  assert.deepEqual(search({...NO_FILTERS, component: 'skill'}).rows, [plugin]);
  assert.deepEqual(search({...NO_FILTERS, component: 'lsp'}).rows, []);
  assert.deepEqual(search(NO_FILTERS, 'acme').rows, [plugin]);
  assert.deepEqual(search(NO_FILTERS, 'unrelated').rows, []);
  // A row read from an unfiltered listing answers the component filter from details loaded later.
  const uninspected = {...plugin, details: null};
  const skills = {...NO_FILTERS, component: 'skill'};
  const read = {[detailKey('omp', plugin)]: {value: inspected}};
  assert.deepEqual(shownPlugins('omp', [uninspected], [], skills, '', read).rows, [uninspected]);
  assert.deepEqual(shownPlugins('omp', [uninspected], [], skills, '', {}).rows, []);
  assert.equal(hasComponent(undefined, 'skill'), undefined);
  assert.equal(hasComponent(details([extension('skill')]), 'skill'), true);
  assert.equal(installedLabel({...plugin, installed: 'disabled'}), 'installed, disabled');
});

test('component totals only count uninspected matches and distinguish scopes before paging', () => {
  const local = row('tools', {scope: 'project'});
  const global = row('tools', {scope: 'user'});
  const inspected = {[detailKey('omp', local)]: {value: details([extension('skill')])}};
  const skills = {...NO_FILTERS, component: 'skill'};
  const other = row('other');
  const rule = row('tools-rules', {details: details([extension('rule')])});
  const result = shownPlugins('omp', [global, other], [local, rule, other], skills, 'tools', inspected);
  assert.deepEqual(result, {rows: [], groups: [{name: 'Other', rows: [local]}], uninspected: 1});
  assert.deepEqual(shownPlugins('claude', [local], [], skills, '', inspected), {rows: [], groups: [], uninspected: 1});
});

test('a configured OpenCode package is discoverable without claiming it was loaded', () => {
  const configured = row('@sample/plugin@1.0.0', {installed: 'configured', scope: 'project', catalog: 'npm'});
  assert.match(installedLabel(configured), /load not verified/);
  assert.deepEqual(shownPlugins('opencode', [configured], [], {...NO_FILTERS, state: 'configured'}, '@sample/plugin', {}).rows, [configured]);
  for (const state of ['installed', 'missing'] as const) {
    assert.deepEqual(shownPlugins('opencode', [configured], [], {...NO_FILTERS, state}, '', {}).rows, []);
  }
});

test('actions pick the scope their harness supports before anything is previewed', () => {
  const plugin = row('one', {scope: 'project'});
  assert.deepEqual(actionFor('codex', plugin, 'install'), {harness: 'codex', kind: 'install', target: 'one', scope: 'user'});
  assert.deepEqual(actionFor('antigravity', plugin, 'remove'), {harness: 'antigravity', kind: 'remove', target: 'one', scope: 'user'});
  assert.deepEqual(actionFor('claude', plugin, 'install'), {harness: 'claude', kind: 'install', target: 'one', scope: null});
  assert.deepEqual(actionFor('claude', plugin, 'disable'), {harness: 'claude', kind: 'disable', target: 'one', scope: 'project'});
  assert.equal(choosesScope({kind: 'install', label: 'Install', mode: 'native', text: null}, actionFor('claude', plugin, 'install')), true);
  assert.equal(choosesScope({kind: 'install', label: 'Install', mode: 'native', text: null}, actionFor('codex', plugin, 'install')), false);
  assert.equal(choosesScope({kind: 'update', label: 'Update', mode: 'native', text: null}, actionFor('claude', plugin, 'update')), false);
});

test('sandbox copy names the providers that are ready and admits when none can run', () => {
  const ready = (label: string, availability: ProviderStatus['availability']): ProviderStatus => ({kind: label, label, availability, detail: ''});
  assert.match(sandboxEmptyText(null), /Checking/);
  assert.match(sandboxEmptyText([ready('Docker', 'ready'), ready('SSH host', 'notConfigured')]), /Ready here: Docker\./);
  assert.match(sandboxEmptyText([ready('Docker', 'unavailable')]), /No sandbox provider can run on this machine/);
});

test('remote host summaries state the limits a grant follows', () => {
  const host: RemoteHostRow = {
    alias: 'build', host: 'build.internal', user: 'dev', port: 2222, proxyJump: 'bastion', allowedPaths: ['/srv'],
    readOnly: true, commands: false, autoApprove: false,
  };
  assert.equal(hostSummary(host), 'read only · no commands · asks first · /srv');
  assert.deepEqual(parseSshHosts(' build, ci\nweb '), ['build', 'ci', 'web']);
});
