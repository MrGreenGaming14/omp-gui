import assert from 'node:assert/strict';
import {execFile} from 'node:child_process';
import {chmod, mkdir, mkdtemp, readFile, realpath, rename, rm, symlink, utimes, writeFile} from 'node:fs/promises';
import {createRequire} from 'node:module';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {test} from 'node:test';
import {promisify} from 'node:util';

const native = createRequire(import.meta.url)('./omgui_app.node');
const unsupported = {skip: process.platform === 'win32'};

async function fixture(t, {failDiscovery = false} = {}) {
  const dir = await realpath(await mkdtemp(join(tmpdir(), 'omgui-domain-screens-')));
  const data = join(dir, 'data');
  const omp = join(dir, 'omp');
  const agentDir = join(dir, 'agent');
  t.after(async () => {
    await native.shutdown(data);
    await rm(dir, {recursive: true, force: true});
  });
  await mkdir(data);
  await mkdir(join(agentDir, 'agents'), {recursive: true});
  await writeFile(join(data, 'config.toml'), `version = 1\n[harness.executables]\nomp = ${JSON.stringify(omp)}\n`);
  await writeFile(join(agentDir, 'config.yml'), 'modelRoles:\n  default: test/small\n  RESEARCH: test/small\n');
  await writeFile(omp, `#!${process.execPath}
const {createInterface} = require('node:readline');
const [first, second] = process.argv.slice(2);
if (first === 'config' && second === 'path') { console.log(${JSON.stringify(agentDir)}); process.exit(0); }
if (first === 'config' && second === 'list') {
  console.log(require('node:fs').readFileSync(${JSON.stringify(join(dir, 'accepted.json'))}, 'utf8'));
  process.exit(0);
}
if (first === 'models' && second === 'ls') { console.log('[]'); process.exit(0); }
const emit = value => console.log(JSON.stringify(value));
emit({type: 'ready', protocolVersion: 1, supportedProtocolVersions: [1, 2], maxFrameBytes: 1048576});
const model = {provider: 'test', id: 'small', name: 'Example small'};
const answers = {
  negotiate_protocol: {protocolVersion: 2},
  get_available_models: {models: [model]},
  get_login_providers: {providers: [{id: 'test', name: 'Example Provider', available: true, authenticated: true}]},
  get_model_picker: {rows: [{...model, thinking: ['low', 'high']}]},
  get_state: {sessionId: 'fixture', sessionFile: '/tmp/fixture.jsonl', model, isStreaming: false, dumpTools: []},
};
if (${failDiscovery}) delete answers.get_available_models;
createInterface({input: process.stdin}).on('line', line => {
  const {id, type} = JSON.parse(line);
  require('node:fs').appendFileSync(${JSON.stringify(join(dir, 'requests'))}, type + '\\n');
  emit({type: 'response', id, command: type, success: Object.hasOwn(answers, type), data: answers[type]});
});
`, {mode: 0o755});
  return {data, dir, agentDir};
}

test('catalog resolves roles and model overrides or new endpoints preserve provider credentials', unsupported, async t => {
  const {data, agentDir} = await fixture(t);
  const path = join(agentDir, 'models.yml');
  await writeFile(path, 'providers:\n  test:\n    apiKey: fixture-private-value\n    auth: oauth\n');
  const catalog = JSON.parse(await native.modelsCatalog(data));
  assert.deepEqual(catalog.models.find(row => row.selector === 'test/small'), {
    selector: 'test/small', name: 'Example small', provider: 'Example Provider',
  });
  assert.equal(catalog.roles.find(row => row.role === 'RESEARCH')?.selector, 'test/small');
  const before = await native.modelsSettings(data);
  assert.doesNotMatch(before, /fixture-private-value/);
  const saved = JSON.parse(await native.modelsEdit(data, JSON.parse(before).revision, JSON.stringify({
    kind: 'override', value: {selector: 'test/small', fields: {contextWindow: 32768, reasoning: false}},
  })));
  assert.deepEqual(saved.overrides.find(row => row.selector === 'test/small')?.fields, {contextWindow: 32768, reasoning: false});
  assert.match(await readFile(path, 'utf8'), /apiKey: fixture-private-value/);
  const provider = JSON.parse(await native.modelsEdit(data, saved.revision, JSON.stringify({
    kind: 'customProvider', value: {id: 'test', baseUrl: 'https://example.com', api: '', models: []},
  })));
  assert.equal(provider.customProviders.find(row => row.id === 'test')?.baseUrl, 'https://example.com');
  assert.match(await readFile(path, 'utf8'), /apiKey: fixture-private-value/);
  assert.match(await readFile(path, 'utf8'), /auth: oauth/);
});

test('Remove provider requires the displayed files even when the polling stamp matches', unsupported, async t => {
  const {data, agentDir} = await fixture(t);
  const other = await fixture(t);
  const models = dir => join(dir, 'models.yml');
  const provider = endpoint => `providers:\n  test:\n    baseUrl: https://${endpoint}.example.org\n    future: keep\n`;
  const put = async (dir, endpoint) => {
    await writeFile(models(dir), provider(endpoint));
    for (const name of ['config.yml', 'models.yml']) await utimes(join(dir, name), 1700000000, 1700000000);
  };
  const read = async () => JSON.parse(await native.modelsSettings(data));
  const remove = revision => native.modelsEdit(data, revision, JSON.stringify({kind: 'removeCustomProvider', id: 'test'}));
  await put(agentDir, 'a');
  const before = await read();
  await put(agentDir, 'b');
  assert.equal(await native.modelsSettingsStamp(data), before.stamp);
  await assert.rejects(remove(before.revision), /Changed on disk/);
  assert.equal(await readFile(models(agentDir), 'utf8'), provider('b'));

  await put(agentDir, 'a');
  await writeFile(join(data, 'config.toml'), await readFile(join(other.data, 'config.toml')));
  for (const endpoint of ['a', 'b']) {
    await put(other.agentDir, endpoint);
    assert.equal(await native.modelsSettingsStamp(data), before.stamp);
    await assert.rejects(remove(before.revision), /Changed on disk/);
    assert.equal(await readFile(models(other.agentDir), 'utf8'), provider(endpoint));
  }
  const fresh = await read();
  assert.equal(fresh.customProviders[0].baseUrl, 'https://b.example.org');
  const [saved] = await Promise.all([remove(fresh.revision), assert.rejects(remove(before.revision), /Changed on disk/)]);
  assert.deepEqual(JSON.parse(saved).customProviders, []);
  assert.doesNotMatch(await readFile(models(other.agentDir), 'utf8'), /test/);
  assert.equal(await readFile(models(agentDir), 'utf8'), provider('a'));
  assert.equal((await read()).revision, JSON.parse(saved).revision);
});

test('Models checks documents before discovery and only loads available models once through readback', unsupported, async t => {
  const {data, agentDir, dir} = await fixture(t);
  const config = join(agentDir, 'config.yml');
  const models = join(agentDir, 'models.yml');
  const requests = join(dir, 'requests');
  const roles = 'modelRoles:\n  default: test/small\n  smol: "@default"\nretry:\n  fallbackChains:\n    default: [test/other]\n';
  const original = 'providers:\n  test:\n    baseUrl: https://example.org\n';
  await writeFile(config, roles);
  await writeFile(models, original);
  const read = async () => JSON.parse(await native.modelsSettings(data));
  const {revision} = await read();
  assert.doesNotMatch(await readFile(requests, 'utf8'), /get_model_picker/);
  await writeFile(requests, '');
  const remove = () => native.modelsEdit(data, revision, JSON.stringify({kind: 'removeCustomProvider', id: 'test'}));
  for (const selector of ['test/small', 'test/other']) {
    await writeFile(config, roles.replace(selector, 'has space'));
    await assert.rejects(remove(), /Read model settings: invalid value for selector: `has space`/);
  }
  await writeFile(config, roles + '# changed\n');
  await assert.rejects(remove(), /Changed on disk/);
  assert.equal(await readFile(models, 'utf8'), original);
  assert.equal(await readFile(requests, 'utf8'), '');
  await writeFile(config, roles);
  const results = await Promise.allSettled([remove(), remove()]);
  assert.match(results.find(r => r.status === 'rejected').reason.message, /Changed on disk/);
  const saved = JSON.parse(results.find(r => r.status === 'fulfilled').value);
  assert.deepEqual(saved.customProviders, []);
  assert.equal(await readFile(config, 'utf8'), roles);
  assert.equal(await readFile(requests, 'utf8'), 'get_available_models\n');
  assert.deepEqual(saved, await read());
  await assert.rejects(native.modelsEdit(data, saved.revision, JSON.stringify({
    kind: 'model', id: 'test/small', enabled: false,
  })), /at least one model must stay enabled/);
});

test('Preferences edits roles and fallbacks even when Models discovery is unavailable', unsupported, async t => {
  const {data, dir, agentDir} = await fixture(t, {failDiscovery: true});
  const path = join(agentDir, 'config.yml');
  const before = {candidates: ['test/small'], fallbacks: ['test/other']};
  const after = {candidates: ['test/large:low'], fallbacks: ['test/other', 'test/small']};
  const read = async () => JSON.parse(await native.preferencesModelRoles(data));
  const row = inventory => inventory.roles.find(row => row.role === 'default');
  await writeFile(path, 'modelRoles:\n  default: test/small\nretry:\n  fallbackChains:\n    default: [test/other]\n');
  await writeFile(join(dir, 'accepted.json'), JSON.stringify({
    modelRoles: {value: {default: 'test/large:low'}}, 'retry.fallbackChains': {value: {default: after.fallbacks}},
  }));
  const initial = await read();
  const edit = value => native.preferencesEditModelRole(data, JSON.stringify({target: initial.target, role: 'default', before, after: value}));
  assert.deepEqual(row(initial), {role: 'default', ...before});
  await assert.rejects(edit({...after, candidates: ['has space']}), /Validate model selector/);
  await edit(after);
  assert.deepEqual(row(await read()), {role: 'default', ...after});
  const saved = await readFile(path, 'utf8');
  const {revision, models} = JSON.parse(await native.modelsSettings(data));
  assert.deepEqual(models, []);
  const input = {kind: 'customProvider', value: {id: 'local', baseUrl: 'https://example.org', api: '', models: []}};
  const receipt = JSON.parse(await native.modelsEdit(data, revision, JSON.stringify(input)));
  assert.equal(receipt.customProviders[0].id, 'local');
  assert.deepEqual(receipt.models, []);
  assert.equal(await readFile(path, 'utf8'), saved);
  assert.deepEqual(row(await read()), {role: 'default', ...after});
});

test('a malformed retry policy blocks only its own role and never supplies an empty Save baseline', unsupported, async t => {
  const {data, dir, agentDir} = await fixture(t);
  const config = join(agentDir, 'config.yml');
  const read = async () => JSON.parse(await native.preferencesModelRoles(data));
  const primary = 'modelRoles:\n  default: test/small\n';
  await writeFile(config, primary);
  const {target, roles: builtins} = await read();
  const policies = 'retry:\n  fallbackChains:\n    RESEARCH: ["has space"]\n    legacy.v1: "has space"\n    OTHER: [test/b, test/a]\n';
  await writeFile(config, primary + policies);
  const {roles: rows} = await read();
  assert.deepEqual(rows.filter(row => builtins.some(b => b.role === row.role)), builtins);
  assert.deepEqual(rows.find(row => row.role === 'OTHER'), {role: 'OTHER', candidates: [], fallbacks: ['test/b', 'test/a']});
  for (const role of ['RESEARCH', 'legacy.v1']) {
    const row = rows.find(row => row.role === role);
    assert.match(row.error, /Read model fallback chain: invalid value for selector: `has space`/);
    assert.deepEqual(row, {role, error: row.error});
  }
  const after = {candidates: ['test/large'], fallbacks: []};
  const edit = (role, candidates) => native.preferencesEditModelRole(data, JSON.stringify({target, role, before: {candidates, fallbacks: []}, after}));
  await assert.rejects(edit('RESEARCH', []), /Read model fallback chain/);
  assert.equal(await readFile(config, 'utf8'), primary + policies);
  await writeFile(join(dir, 'accepted.json'), JSON.stringify({modelRoles: {value: {default: 'test/large'}}}));
  await edit('default', ['test/small']);
  assert.equal(await readFile(config, 'utf8'), primary.replace('test/small', 'test/large') + policies);
  await writeFile(config, 'modelRoles: [');
  await assert.rejects(read(), /Read omp config/);
});

test('only a complete retry at the original config target can be replaced', unsupported, async t => {
  const {data, dir, agentDir} = await fixture(t);
  const other = await fixture(t);
  const file = join(agentDir, 'config.yml');
  const second = join(other.agentDir, 'config.yml');
  const role = 'RESEARCH';
  const before = {candidates: [], fallbacks: ['test/a']};
  const after = {...before, fallbacks: ['test/b']};
  const policy = chain => `modelRoles:\n  default: test/small\nretry:\n  fallbackChains:\n    RESEARCH: ${chain}\n`;
  const original = policy('[test/a]');
  const read = async () => JSON.parse(await native.preferencesModelRoles(data));
  const edit = target => native.preferencesEditModelRole(data, JSON.stringify({target, role, before, after}));
  const accepted = JSON.stringify({'retry.fallbackChains': {value: {RESEARCH: after.fallbacks}}});
  await writeFile(join(dir, 'accepted.json'), accepted);
  await writeFile(join(other.dir, 'accepted.json'), accepted);
  await writeFile(file, original);
  const {target} = await read();
  for (const chain of ['[test/a, 7]', '[false, test/a]', '7', 'null']) {
    await writeFile(file, policy(chain));
    const {roles} = await read();
    assert.match(roles.find(row => row.role === role).error, /Read model fallback chain/);
    assert.deepEqual(roles.find(row => row.role === 'default').candidates, ['test/small']);
    await assert.rejects(edit(target), /Read model fallback chain/);
    assert.equal(await readFile(file, 'utf8'), policy(chain));
  }
  const malformed = original.replace('default: test/small', 'default: test/small\n  RESEARCH: [test/extra]');
  await writeFile(file, malformed);
  await assert.rejects(edit(target), /Read model role/);
  assert.equal(await readFile(file, 'utf8'), malformed);
  await writeFile(file, policy('[test/a, test/c]'));
  await assert.rejects(edit(target), /changed on disk/);
  assert.equal(await readFile(file, 'utf8'), policy('[test/a, test/c]'));
  await writeFile(file, original);
  await writeFile(second, original);
  await writeFile(join(data, 'config.toml'), await readFile(join(other.data, 'config.toml')));
  const fresh = await read();
  assert.notEqual(fresh.target, target);
  assert.deepEqual(fresh.roles.find(row => row.role === role), {role, ...before});
  await assert.rejects(edit(target), /changed on disk/);
  for (const path of [file, second]) assert.equal(await readFile(path, 'utf8'), original);
  await writeFile(second, original.replace('test/small', 'test/other'));
  await edit(fresh.target);
  const saved = await read();
  assert.deepEqual(saved.roles.find(row => row.role === role), {role, ...after});
  assert.deepEqual(saved.roles.find(row => row.role === 'default').candidates, ['test/other']);
});

test('Preferences retains the editable fallback after clearing a primary or deleting its workflow', unsupported, async t => {
  const {data, dir, agentDir} = await fixture(t);
  const config = join(agentDir, 'config.yml');
  const role = 'RESEARCH';
  const assigned = {candidates: ['test/small'], fallbacks: ['test/other']};
  const retryOnly = {...assigned, candidates: []};
  const read = async () => JSON.parse(await native.preferencesModelRoles(data)).roles.filter(row => row.role === role);
  const {target} = JSON.parse(await native.preferencesModelRoles(data));
  const edit = (before, after) => native.preferencesEditModelRole(data, JSON.stringify({target, role, before, after}));
  const accept = overrides => writeFile(join(dir, 'accepted.json'), JSON.stringify({
    modelRoles: {value: {default: 'test/small', ...overrides}},
  }));
  await writeFile(config, await readFile(config, 'utf8') + 'retry:\n  fallbackChains:\n    RESEARCH: [test/other]\n');
  await accept({});
  await edit(assigned, retryOnly);
  assert.deepEqual(await read(), [{role, ...retryOnly}]);
  await accept({RESEARCH: 'test/small'});
  await edit(retryOnly, assigned);
  assert.deepEqual(await read(), [{role, ...assigned}]);

  const {revision} = JSON.parse(await native.workflowDefinitions(data, null));
  await accept({});
  await native.workflowEdit(data, revision, JSON.stringify({kind: 'delete', role}));
  const {workflows} = JSON.parse(await native.workflowDefinitions(data, null));
  assert.deepEqual(workflows.map(row => row.role), ['default']);
  assert.deepEqual(await read(), [{role, ...retryOnly}]);
  const changed = (await readFile(config, 'utf8')).replace('test/other', 'test/new');
  await writeFile(config, changed);
  await assert.rejects(edit(retryOnly, assigned), /model role changed on disk/);
  assert.equal(await readFile(config, 'utf8'), changed);
});

test('editing a disabled project agent preserves its unknown front matter and rejects stale edits', unsupported, async t => {
  const {data, dir} = await fixture(t);
  const project = join(dir, 'project');
  const agents = join(project, '.omp', 'agents');
  const path = join(agents, 'scout.md.disabled');
  await mkdir(agents, {recursive: true});
  await writeFile(path, '---\nname: scout\ndescription: Old description\nfutureField: keep-me\n---\nOld prompt.\n');
  const {agents: [original]} = JSON.parse(await native.agentDefinitions(data, project));
  assert.equal(original.scope, 'project');
  const base = {id: original.id, revision: original.revision};
  const input = {kind: 'save', base, template: null, replace: null,
    draft: {name: 'scout', description: 'Find sources', model: ['@default', 'test/small'], thinking: 'low', tools: [], spawns: [], body: 'New prompt.\n'}};
  const saved = JSON.parse(await native.agentDefinitionEdit(data, project, JSON.stringify(input)));
  assert.equal(saved.listing.agents.find(row => row.id === saved.selected).enabled, false);
  assert.deepEqual(saved.draft, input.draft);
  assert.equal('body' in saved.listing.agents[0], false);
  assert.match(await readFile(path, 'utf8'), /futureField: keep-me[\s\S]*New prompt\./);
  await assert.rejects(native.agentDefinitionEdit(data, project, JSON.stringify(input)), /Changed on disk/);
  await assert.rejects(readFile(join(agents, 'scout.md')), {code: 'ENOENT'});
});

test('template details and saves require the chosen file and prompt revision, not its namesake', unsupported, async t => {
  const {data, dir, agentDir} = await fixture(t);
  const project = join(dir, 'project');
  const local = join(project, '.omp', 'agents', 'scout.md.disabled');
  const user = join(agentDir, 'agents', 'scout.md');
  await mkdir(join(project, '.omp', 'agents'), {recursive: true});
  const text = body => `---\nname: scout\ndescription: Research\n---\n${body}\n`;
  await writeFile(user, text('User'));
  await writeFile(local, text('First'));
  const list = async () => JSON.parse(await native.agentDefinitions(data, project)).agents;
  const ref = ({id, revision}) => ({id, revision});
  const rows = await list();
  assert.ok(rows.every(row => !('body' in row)));
  const template = ref(rows.find(row => row.scope === 'project'));
  const read = target => native.agentDefinitionDraft(data, project, JSON.stringify(target)).then(JSON.parse);
  const [draft, other] = await Promise.all([read(template), read(ref(rows.find(row => row.scope === 'user')))]);
  assert.equal(draft.body, 'First\n');
  assert.equal(other.body, 'User\n');
  await assert.rejects(native.agentDefinitionDraft(data, null, JSON.stringify(template)), /Changed on disk/);
  await writeFile(local, text('Later'));
  const copy = {kind: 'save', base: null, replace: null, template, draft: {...draft, name: 'copy'}};
  await Promise.all([assert.rejects(read(template), /Changed on disk/),
    assert.rejects(native.agentDefinitionEdit(data, project, JSON.stringify(copy)), /Changed on disk/)]);
  await assert.rejects(readFile(join(agentDir, 'agents', 'copy.md')), {code: 'ENOENT'});
  const updated = ref((await list()).find(row => row.id === template.id));
  assert.equal((await read(updated)).body, 'Later\n');
  const saved = JSON.parse(await native.agentDefinitionEdit(data, project, JSON.stringify({...copy, template: updated,
    draft: {...copy.draft, body: 'Later\n'}})));
  assert.equal(saved.draft.body, 'Later\n');
  assert.equal(saved.listing.agents.some(row => 'body' in row), false);
  const replace = {kind: 'save', base: null, template: null, replace: updated, draft};
  await writeFile(local, text('External'));
  await assert.rejects(native.agentDefinitionEdit(data, project, JSON.stringify(replace)), /Changed on disk/);
  assert.equal(await readFile(local, 'utf8'), text('External'));
  await writeFile(local, text('Later'));
  await rename(local, `${local}.bak`);
  await assert.rejects(native.agentDefinitionEdit(data, project, JSON.stringify(replace)), /Changed on disk/);
  assert.equal(await readFile(user, 'utf8'), text('User'));
  await symlink(`${local}.bak`, local);
  await assert.rejects(read(updated), /Changed on disk/);
});

test('draft lookup keeps listing problems separate from selected file errors', unsupported, async t => {
  const {data, dir, agentDir} = await fixture(t);
  const project = join(dir, 'project');
  const agents = join(project, '.omp', 'agents');
  const user = join(agentDir, 'agents', 'selected.md');
  await mkdir(agents, {recursive: true});
  await writeFile(join(agents, 'broken.md'), 'broken');
  await writeFile(user, '---\nname: scout\n---\nOriginal');
  const list = async () => JSON.parse(await native.agentDefinitions(data, project));
  const {agents: [{id, revision}], problems} = await list();
  const read = () => native.agentDefinitionDraft(data, project, JSON.stringify({id, revision})).then(JSON.parse);
  assert.match(problems[0], /broken\.md.*first line/);
  assert.equal((await read()).body, 'Original');
  await writeFile(user, 'broken');
  await assert.rejects(read(), /Parse agent definition:.*first line/);
  await writeFile(user, Buffer.from([0xff]));
  await assert.rejects(read(), /Read agent definition:.*UTF-8/);
  if (process.getuid() === 0) return;
  // A readable but unsearchable directory yields entries whose metadata fails.
  await chmod(agents, 0o400);
  try {
    await assert.rejects(read(), /Changed on disk/);
    await writeFile(user, 'broken');
    await assert.rejects(read(), /Changed on disk/);
    // Even when no sibling could be listed, denied metadata still matters.
    await chmod(agents, 0o700);
    await rm(join(agents, 'broken.md'));
    await mkdir(join(agents, 'ignored.md'));
    await symlink(user, join(agents, 'ignored.md.disabled'));
    await assert.rejects(read(), /Parse agent definition:.*first line/);
    await writeFile(user, Buffer.from([0xff]));
    await chmod(agents, 0o400);
    await assert.rejects(read(), /Changed on disk/);
    await writeFile(user, 'broken');
    await assert.rejects(read(), /Changed on disk/);
    await chmod(agents, 0);
    await assert.rejects(read(), /Changed on disk/);
    await writeFile(user, Buffer.from([0xff]));
    await assert.rejects(read(), /Changed on disk/);
    await writeFile(user, '---\nname: scout\n---\nOriginal');
    const [draft, listing] = await Promise.all([read(), list()]);
    assert.equal(draft.body, 'Original');
    assert.ok(listing.problems[0].startsWith(`${agents}: `));
  } finally {
    await chmod(agents, 0o700);
  }
});

test('workflow routing validates both roots without returning prompt bodies or editor revisions', unsupported, async t => {
  const {data, dir, agentDir} = await fixture(t);
  const project = join(dir, 'project');
  const agents = join(project, '.omp', 'agents');
  await mkdir(agents, {recursive: true});
  const user = join(agentDir, 'agents', 'user.md');
  const local = join(agents, 'local.md');
  const definition = name => `---\nname: ${name}\n---\nPrivate prompt.\n`;
  await writeFile(user, definition('scout'));
  await writeFile(local, definition('scout'));
  const read = async stamp => JSON.parse(await native.workflowAgents(data, project, stamp));
  const first = await read(null);
  assert.deepEqual(first.agents, Array(2).fill({name: 'scout', enabled: true}));
  assert.equal(await read(first.stamp), null);
  await rename(local, `${local}.disabled`);
  const disabled = await read(first.stamp);
  assert.deepEqual(disabled.agents.map(row => row.enabled).sort(), [false, true]);
  await writeFile(user, definition('renamed'));
  const changed = await read(disabled.stamp);
  assert.deepEqual(changed.agents, [{name: 'renamed', enabled: true}, {name: 'scout', enabled: false}]);
  assert.deepEqual(JSON.parse(await native.workflowAgents(data, null, changed.stamp)).agents, [changed.agents[0]]);
  await writeFile(user, 'broken');
  assert.deepEqual(await read(changed.stamp), {agents: [changed.agents[1]], stamp: null});
});

test('disabling the only enabled namesake invalidates routing, not workflow rules or editor grants', unsupported, async t => {
  const {data, dir, agentDir} = await fixture(t);
  const project = join(dir, 'project');
  const local = join(project, '.omp', 'agents', 'scout.md');
  const user = join(agentDir, 'agents', 'scout.md.disabled');
  await mkdir(join(project, '.omp', 'agents'), {recursive: true});
  const body = '---\nname: scout\n---\nPrivate prompt.\n';
  await writeFile(user, body);
  await writeFile(local, body);
  const rules = {kind: 'managed', name: 'Research', description: 'Research sources', allowed: ['scout'], disallowed: [],
    notes: '', routing: [{agent: 'scout', note: 'Find sources.'}], steps: [], blocks: []};
  const before = JSON.parse(await native.workflowDefinitions(data, null));
  await native.workflowEdit(data, before.revision, JSON.stringify({kind: 'save', previousRole: 'RESEARCH',
    workflow: {role: 'RESEARCH', models: ['test/small'], rules}}));
  const first = JSON.parse(await native.workflowAgents(data, project, null));
  assert.deepEqual(first.agents.map(row => row.enabled).sort(), [false, true]);
  await writeFile(local, Buffer.concat([Buffer.from(body), Buffer.from([0xff])]));
  const [invalid, editor, unchanged] = await Promise.all([native.workflowAgents(data, project, first.stamp),
    native.agentDefinitions(data, project), native.workflowDefinitions(data, null)]);
  assert.deepEqual(JSON.parse(invalid), {agents: [{name: 'scout', enabled: false}], stamp: null});
  assert.equal(JSON.parse(editor).problems.length, 1);
  assert.deepEqual(JSON.parse(unchanged).workflows.find(row => row.role === 'RESEARCH')?.rules, rules);
  await writeFile(local, body);
  const repaired = JSON.parse(await native.workflowAgents(data, project, null));
  assert.deepEqual(repaired.agents, first.agents);
  assert.ok(repaired.stamp);
  await rename(local, `${local}.disabled`);
  const [session, global, saved] = await Promise.all([native.workflowAgents(data, project, repaired.stamp),
    native.workflowAgents(data, null, repaired.stamp), native.workflowDefinitions(data, null)]);
  const disabled = JSON.parse(session);
  assert.deepEqual(disabled.agents, Array(2).fill({name: 'scout', enabled: false}));
  assert.deepEqual(JSON.parse(global).agents, [disabled.agents[0]]);
  assert.deepEqual(JSON.parse(saved).workflows.find(row => row.role === 'RESEARCH')?.rules, rules);
  const forged = {kind: 'delete', base: {id: 'scout', revision: disabled.stamp}};
  await assert.rejects(native.agentDefinitionEdit(data, project, JSON.stringify(forged)), /Changed on disk/);
  assert.equal(await readFile(user, 'utf8'), body);
  assert.equal(await readFile(`${local}.disabled`, 'utf8'), body);
});

test('switching omp to identical workflow files invalidates the draft and pending Delete', unsupported, async t => {
  const {data, agentDir} = await fixture(t);
  const other = await fixture(t);
  const read = async revision => JSON.parse(await native.workflowDefinitions(data, revision));
  const rules = '## Research Mode\nWhen the active model role is `RESEARCH`, investigate.\n';
  const config = await readFile(join(agentDir, 'config.yml'), 'utf8');
  for (const dir of [agentDir, other.agentDir]) await writeFile(join(dir, 'RULES.md'), rules);
  const before = await read(null);
  const workflow = before.workflows.find(row => row.role === 'RESEARCH');
  const save = {kind: 'save', previousRole: workflow.role, workflow: {...workflow, models: ['test/large']}};
  const remove = {kind: 'delete', role: workflow.role};

  await writeFile(join(data, 'config.toml'), await readFile(join(other.data, 'config.toml')));
  const current = await read(before.revision);
  assert.deepEqual(current.workflows, before.workflows);
  assert.notEqual(current.revision, before.revision);
  assert.equal(await read(current.revision), null);
  await Promise.all([save, remove].map(change =>
    assert.rejects(native.workflowEdit(data, before.revision, JSON.stringify(change)), /Changed on disk/)));
  for (const dir of [agentDir, other.agentDir]) {
    assert.equal(await readFile(join(dir, 'config.yml'), 'utf8'), config);
    assert.equal(await readFile(join(dir, 'RULES.md'), 'utf8'), rules);
  }

  const path = join(other.agentDir, 'RULES.md');
  await rm(path);
  const absent = await read(current.revision);
  await writeFile(path, '');
  assert.notEqual((await read(absent.revision)).revision, absent.revision);
});

test('a config change and undo during workflow load cannot pin the wrong selectors for a notes edit', unsupported, async t => {
  const {data, agentDir} = await fixture(t);
  const config = join(agentDir, 'config.yml');
  const original = await readFile(config, 'utf8');
  await writeFile(join(agentDir, 'RULES.md'), `<!-- omp-gui:workflow RESEARCH -->
## Research Mode

When the active model role is \`RESEARCH\`, operate in Research Mode.

Original notes.
<!-- /omp-gui:workflow -->
`);
  // Replace each pipe before EOF so successive opens see A, B, then the original file A.
  const run = promisify(execFile);
  await rename(config, join(agentDir, 'original'));
  await run('mkfifo', ['config.yml', 'next'], {cwd: agentDir});
  const writer = run('sh', ['-ec', `
    { mv next config.yml; printf '%s' "$1"; } >config.yml
    { mv original config.yml; printf '%s' "$2"; } >config.yml
  `, 'sh', original, original.replace('RESEARCH: test/small', 'RESEARCH: test/large')], {cwd: agentDir, timeout: 10000});
  const read = async revision => JSON.parse(await native.workflowDefinitions(data, revision));
  await Promise.all([writer, assert.rejects(read(null), /Read workflows:.*config\.yml changed on disk/)]);

  const recovered = await read(null);
  assert.equal(await read(recovered.revision), null);
  assert.deepEqual(recovered, await read(null));
  const workflow = recovered.workflows.find(row => row.role === 'RESEARCH');
  assert.deepEqual(workflow.models, ['test/small']);
  workflow.rules.notes = 'Updated notes.';
  const edit = {kind: 'save', previousRole: workflow.role, workflow};
  const saved = JSON.parse(await native.workflowEdit(data, recovered.revision, JSON.stringify(edit)));
  assert.deepEqual(saved.workflows.find(row => row.role === 'RESEARCH'), workflow);
  assert.equal(await readFile(config, 'utf8'), original);
});

test('saving managed workflow routing round-trips rules without overwriting unrelated edits', unsupported, async t => {
  const {data, agentDir} = await fixture(t);
  const path = join(agentDir, 'RULES.md');
  await writeFile(path, '# Rules\n\nExisting instructions.\n');
  const before = JSON.parse(await native.workflowDefinitions(data, null));
  const rules = {kind: 'managed', name: 'Research', description: 'Research sources', allowed: ['scout'], disallowed: ['writer'],
    notes: 'Keep citations.', routing: [{agent: 'scout', note: 'Find sources.'}], steps: ['Look up sources.', 'Summarize.'],
    blocks: [{heading: 'Naming', text: 'Use canonical names.'}]};
  const edit = {kind: 'save', previousRole: 'RESEARCH', workflow: {role: 'RESEARCH', models: ['test/small'], rules}};
  await native.workflowEdit(data, before.revision, JSON.stringify(edit));
  const after = JSON.parse(await native.workflowDefinitions(data, before.revision));
  assert.deepEqual(after.workflows.find(row => row.role === 'RESEARCH')?.rules, rules);
  assert.match(await readFile(path, 'utf8'), /^# Rules\n\nExisting instructions\./);
  await assert.rejects(native.workflowEdit(data, before.revision, JSON.stringify(edit)), /Changed on disk/);
  const poll = async () => JSON.parse(await native.workflowDefinitions(data, after.revision));
  const [hit, fresh] = await Promise.all([poll(), native.workflowDefinitions(data, null)]);
  assert.equal(hit, null);
  assert.deepEqual(JSON.parse(fresh), after);
  const markdown = await readFile(path, 'utf8');
  await writeFile(path, Buffer.from([0xff]));
  await assert.rejects(poll(), /Read workflows/);
  await writeFile(path, markdown.replace('Existing', 'External'));
  assert.notEqual((await poll()).revision, after.revision);
  await writeFile(path, markdown);
  assert.equal(await poll(), null);
  const config = join(agentDir, 'config.yml');
  await writeFile(config, (await readFile(config, 'utf8')).replace('default: test/small', 'default: test/large'));
  const changed = await poll();
  assert.deepEqual(changed.workflows.find(row => row.role === 'default').models, ['test/large']);
  await assert.rejects(native.workflowEdit(data, after.revision, JSON.stringify(edit)), /Changed on disk/);
});
