import assert from 'node:assert/strict';
import {mock, test} from 'node:test';
import type {BrowserWindow} from 'electron';
import type {Request} from '../shared/request';
import type {DesktopHandle} from './feature-host';
import {registerProjects, type ProjectsNative} from './projects';

function createHarness(chooseFolder: (window: BrowserWindow) => Promise<string | null>) {
  const handlers = new Map<string, (window: BrowserWindow, ...args: unknown[]) => Promise<unknown>>();
  const handle: DesktopHandle = <Args extends unknown[]>(
    request: Request<Args>,
    run: (window: BrowserWindow, ...args: Args) => Promise<unknown>,
  ) => {
    handlers.set(request.channel, (window, ...args) => run(window, ...request.parse(args)));
  };
  const createProject = mock.fn(async (_dataDir: string, name: string, _folder: string, _instructions: string) => name);
  const native: ProjectsNative = {
    listProjects: async () => '[]',
    projectSessionFolder: async () => ({available: false}),
    projectOverview: async () => '{}',
    createProject,
    setProjectFolder: async (_dataDir, _project, folder) => folder,
    saveProjectSettings: async () => '{}',
    setProjectSessionIncluded: async () => true,
  };
  registerProjects(handle, native, '/tmp/omgui-data', chooseFolder);
  return {
    createProject,
    call<T>(channel: string, window: BrowserWindow, ...args: unknown[]): Promise<T> {
      const fn = handlers.get(channel);
      assert.ok(fn, `Missing handler for ${channel}`);
      return fn(window, ...args) as Promise<T>;
    },
  };
}

test('registerProjects keeps chosen dialog folder and redeems one-use window-bound token on create', async () => {
  const windowA = {id: 1} as unknown as BrowserWindow;
  const windowB = {id: 2} as unknown as BrowserWindow;
  const harness = createHarness(async () => '/work/orchard');

  const chosen = await harness.call<{folder: string; token: string} | null>('omgui:chooseProjectFolder', windowA);
  assert.ok(chosen);
  assert.equal(chosen.folder, '/work/orchard');

  // Cannot redeem another window's token.
  await assert.rejects(
    harness.call('omgui:createProject', windowB, {name: 'Orchard', token: chosen.token, instructions: 'Keep clean'}),
    /expired/,
  );
  assert.equal(harness.createProject.mock.callCount(), 0);

  // Valid window redeems the token once and uses host-retained folder.
  const created = await harness.call<string>(
    'omgui:createProject',
    windowA,
    {name: 'Orchard', token: chosen.token, instructions: 'Keep clean'},
  );
  assert.equal(created, 'Orchard');
  assert.equal(harness.createProject.mock.callCount(), 1);
  assert.deepEqual(harness.createProject.mock.calls[0]?.arguments, ['/tmp/omgui-data', 'Orchard', '/work/orchard', 'Keep clean']);

  // Replay of the same token fails.
  await assert.rejects(
    harness.call('omgui:createProject', windowA, {name: 'Orchard2', token: chosen.token, instructions: ''}),
    /expired/,
  );
  assert.equal(harness.createProject.mock.callCount(), 1);

  // Renderer cannot supply a folder field.
  await assert.rejects(
    async () => harness.call('omgui:createProject', windowA, {name: 'Orchard2', folder: '/etc', instructions: ''}),
    /Invalid new project input/,
  );
});
