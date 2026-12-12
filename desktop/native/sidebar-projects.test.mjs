import assert from 'node:assert/strict';
import {cp, mkdir, mkdtemp, readFile, realpath, rm, writeFile} from 'node:fs/promises';
import {createRequire} from 'node:module';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {test} from 'node:test';

const native = createRequire(import.meta.url)('./omgui_app.node');

test('project controls migrate pins and sessions without touching the project folder', async t => {
  const root = await mkdtemp(join(tmpdir(), 'omgui-project-controls-'));
  t.after(() => rm(root, {recursive: true, force: true}));
  const data = join(root, 'data'), folder = join(root, 'Garden');
  await mkdir(folder);
  await writeFile(join(folder, 'journal.txt'), 'keep');
  await cp(new URL('../../crates/omgui-bus/tests/fixtures/journal/', import.meta.url), join(data, 'sessions'), {recursive: true});
  const initial = await native.registerNoteFolder(data, folder);
  await native.moveSession(data, 's', initial);
  await native.setProjectPinned(data, initial, true);
  await native.renameProject(data, initial, 'Orchard');
  const session = async () => JSON.parse(await native.listSessions(data)).find(row => row.id === 's');
  assert.equal((await session()).project, 'Orchard');
  assert.deepEqual(await native.listProjectPins(data), ['Orchard']);
  assert.deepEqual(await native.projectSessionFolder(data, 'Orchard'), {folder: await realpath(folder), available: true});
  await native.deleteProject(data, 'Orchard');
  assert.equal((await session()).project, null);
  assert.deepEqual(await native.listProjectPins(data), []);
  assert.equal(await readFile(join(folder, 'journal.txt'), 'utf8'), 'keep');
});

test('project overview, settings, folder change, create and session inclusion persist', async t => {
  const root = await realpath(await mkdtemp(join(tmpdir(), 'omgui-project-screen-')));
  t.after(() => rm(root, {recursive: true, force: true}));
  const data = join(root, 'data');
  const garden = join(root, 'Garden');
  const station = join(root, 'Station');
  await Promise.all([mkdir(garden), mkdir(station)]);

  assert.deepEqual(JSON.parse(await native.listProjects(data)), []);

  await cp(new URL('../../crates/omgui-bus/tests/fixtures/journal/', import.meta.url), join(data, 'sessions'), {recursive: true});
  const created = await native.createProject(data, 'Orchard', garden, 'Keep tests clean.');
  assert.equal(created, 'Orchard');
  await native.moveSession(data, 's', 'Orchard');

  const summaries = JSON.parse(await native.listProjects(data));
  assert.equal(summaries.length, 1);
  assert.equal(summaries[0].name, 'Orchard');
  assert.equal(summaries[0].cwd, garden);
  assert.equal(summaries[0].sessions, 1);

  const {revision} = JSON.parse(await native.projectOverview(data, 'Orchard'));
  const savedFolder = await native.setProjectFolder(data, 'Orchard', station);
  assert.equal(savedFolder, station);

  const updated = JSON.parse(await native.saveProjectSettings(data, 'Orchard', JSON.stringify({
    revision,
    instructions: 'Updated instructions',
    pinned: [{path: 'README.md', note: 'Start here'}],
    digestModel: '@smol',
  })));
  assert.equal(updated.cwd, station);
  assert.equal(updated.instructions, 'Updated instructions');
  assert.deepEqual(updated.pinned, [{path: 'README.md', note: 'Start here'}]);
  assert.equal(updated.digestModel, '@smol');
  assert.equal(updated.sessions.length, 1);
  assert.equal(updated.sessions[0].excluded, false);

  await native.setProjectSessionIncluded(data, 's', false);
  const afterToggle = JSON.parse(await native.projectOverview(data, 'Orchard'));
  assert.equal(afterToggle.sessions[0].excluded, true);
  assert.equal(afterToggle.revision, updated.revision);
  const save = revision => native.saveProjectSettings(data, 'Orchard', JSON.stringify({
    revision, instructions: 'New instructions', pinned: [], digestModel: null,
  }));
  await assert.rejects(save(revision), /Project settings changed/);
  assert.deepEqual(JSON.parse(await native.projectOverview(data, 'Orchard')), afterToggle);
  const concurrent = await Promise.allSettled([save(updated.revision), save(updated.revision)]);
  assert.equal(concurrent.filter(result => result.status === 'fulfilled').length, 1);
  assert.match(concurrent.find(result => result.status === 'rejected').reason.message, /Project settings changed/);
});
