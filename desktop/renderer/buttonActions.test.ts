import assert from 'node:assert/strict';
import {test} from 'node:test';
import type {ButtonAction, PreparedButton, ProfileButton} from '../shared/profiles';
import {createActionSession} from './actionSession';
import {
  analyzePreparedButton, buttonEligibility, buttonShortcuts, executeMappedActions, mapButtonStep,
  parseButtonStep, type RendererActionHost,
} from './buttonActions';

function button(id: string, label = id, keys: string | null = null): ProfileButton {
  return {
    id, label, icon: null, tooltip: null, keys, iconOnly: false,
    steps: ['notify: run'], script: null, file: null,
  };
}

function recorder(overrides: Partial<RendererActionHost> = {}) {
  const calls: string[] = [];
  const host: RendererActionHost = {
    openTile: tile => { calls.push(`open:${tile}`); },
    closeTile: tile => { calls.push(`close:${tile}`); },
    focusTile: tile => { calls.push(`focus:${tile}`); },
    closeActiveTile: () => { calls.push('closeActive'); },
    maximizeActivePane: () => { calls.push('maximize'); },
    resetLayout: () => { calls.push('reset'); },
    runLayoutCommand: command => { calls.push(`layout:${command}`); },
    navigate: command => { calls.push(command); },
    focusSidebarSearch: () => { calls.push('sidebarSearch'); },
    toggleSessionPin: async () => { calls.push('pin'); return true; },
    showKeymap: () => { calls.push('keymap'); },
    openPage: page => { calls.push(`page:${page}`); },
    insertDraft: text => { calls.push(`insert:${text}`); },
    sendPrompt: async text => { calls.push(`prompt:${text}`); return true; },
    selectTheme: async id => { calls.push(`theme:${id}`); },
    setThemeOverride: async (key, value) => { calls.push(`override:${key}=${value}`); },
    switchProfile: async slug => { calls.push(`profile:${slug}`); },
    notify: text => { calls.push(`notify:${text}`); },
    copyText: async text => { calls.push(`copy:${text}`); },
    interruptSession: async () => { calls.push('interrupt'); return true; },
    focusComposer: () => { calls.push('focusComposer'); },
    runShell: async index => { calls.push(`shell:${index}`); return `output ${index}`; },
    ...overrides,
  };
  return {calls, host};
}

function bind(step: string | ButtonAction, index = 0) {
  const result = mapButtonStep(step, index, 'local');
  if ('reason' in result) assert.fail(result.reason);
  return result.run;
}

test('steps split like the Rust grammar, including palette command IDs', () => {
  assert.deepEqual(parseButtonStep(' open: files '), {kind: 'open', value: 'files'});
  assert.deepEqual(parseButtonStep('set: color.accent = #fff'), {kind: 'set', key: 'color.accent', value: '#fff'});
  assert.equal(parseButtonStep('set: broken'), 'Malformed `set:` step (expected `set: key=value`).');
  assert.equal(parseButtonStep('button.other'), 'Nested `button.*` references are not allowed.');
  assert.equal(parseButtonStep('  '), 'Step is empty.');
  assert.deepEqual(parseButtonStep('session.new'), {kind: 'command', value: 'session.new'});
});

test('every step maps to the existing renderer control it dispatches', async () => {
  const cases: [string, string[]][] = [
    ['open: files', ['open:files']],
    ['open: screen.decisions', ['open:decisions']],
    ['open: bar.review', ['open:buttons']],
    ['close: notes', ['close:notes']],
    ['focus: chat', ['focus:chat']],
    ['insert: hello', ['insert:hello']],
    ['theme: dark', ['theme:dark']],
    ['profile: work', ['profile:work']],
    ['set: color.accent=#fff', ['override:color.accent=#fff']],
    ['notify: done', ['notify:done']],
    ['copy: text', ['copy:text']],
    ['session.new', ['session.new']],
    ['session.next', ['session.next']],
    ['project.tab.previous', ['project.previous']],
    ['sidebar.search', ['sidebarSearch']],
    ['sidebar.pin', ['pin']],
    ['keymap.show', ['keymap']],
    ['session.interrupt', ['interrupt']],
    ['composer.focus', ['focusComposer']],
    ['panel.toggle', ['layout:sidebar.toggle']],
    ['tile.close', ['closeActive']],
    ['tile.maximize', ['maximize']],
    ['layout.reset', ['reset']],
    ['panel.agents', ['open:agents']],
    ['appearance.open', ['open:appearance']],
    ['profiles.open', ['open:profiles']],
    ['updater.check', ['open:screen.updates']],
    ['models.settings', ['page:Configs']],
    ['sidebar.tools', ['page:Configs']],
    ['sidebar.peers', ['open:peers']],
    ['tab.diff', ['open:diff']],
    ['tab.bar.review', ['open:buttons']],
    ['tile.split.left', ['layout:tile.split.left']],
    ['shell: echo hi', ['shell:0', 'notify:output 0']],
    ['shell:', []],
  ];
  for (const [step, expected] of cases) {
    const {host, calls} = recorder();
    await bind(step)(host);
    assert.deepEqual(calls, expected, step);
  }
});

test('steps Electron cannot run stay deferred with a reason', () => {
  const cases: ReadonlyArray<readonly [string, RegExp]> = [
    ['button.other', /Nested/],
    ['prompt:', /empty/],
    ['open: future.view', /does not exist in Electron/],
    ['theme: Dark', /Invalid theme ID/],
    ['profile: Bad', /Invalid profile slug/],
    ['set: bad', /Malformed/],
    ['set: key=', /Invalid theme override/],
    ['palette.toggle', /palette/],
    ['profile.new', /Profiles tile/],
    ['sessions.delete', /Sessions tile/],
    ['session.goto.2', /jumps by position/],
    ['surfaces.open', /Surfaces tile/],
    ['peers.refresh', /Peers tile/],
    ['mystery.command', /no Electron equivalent/],
  ];
  for (const [step, reason] of cases) {
    const result = mapButtonStep(step, 0, 'local');
    assert.ok('reason' in result, step);
    assert.match(result.reason, reason, step);
  }
});

test('native actions map to renderer controls and keep their plan index for shell steps', async () => {
  const cases: [ButtonAction, number, string[]][] = [
    [{kind: 'command', value: 'session.new'}, 0, ['session.new']],
    [{kind: 'command', value: 'session.interrupt'}, 0, ['interrupt']],
    [{kind: 'open', value: 'bar.review'}, 0, ['open:buttons']],
    [{kind: 'close', value: 'notes'}, 0, ['close:notes']],
    [{kind: 'focus', value: 'chat'}, 0, ['focus:chat']],
    [{kind: 'theme', value: 'dark'}, 0, ['theme:dark']],
    [{kind: 'profile', value: 'work'}, 0, ['profile:work']],
    [{kind: 'set', key: 'color.accent', value: '#fff'}, 0, ['override:color.accent=#fff']],
    [{kind: 'prompt', value: 'hello'}, 0, ['prompt:hello']],
    [{kind: 'prompt', value: '  '}, 0, []],
    [{kind: 'insert', value: 'note'}, 0, ['insert:note']],
    [{kind: 'notify', value: 'done'}, 0, ['notify:done']],
    [{kind: 'copy', value: 'text'}, 0, ['copy:text']],
    [{kind: 'shell', value: 'echo hi'}, 4, ['shell:4', 'notify:output 4']],
    [{kind: 'shell', value: ' '}, 0, []],
  ];
  for (const [action, index, expected] of cases) {
    const {host, calls} = recorder();
    await bind(action, index)(host);
    assert.deepEqual(calls, expected, JSON.stringify(action));
  }
  assert.ok('reason' in mapButtonStep({kind: 'open', value: 'future.view'}, 0, 'local'));
});

test('a prepared button is preflighted before any action runs', async () => {
  const prepared = (change: Partial<PreparedButton>): PreparedButton => ({
    id: 'plan-1', origin: 'local', actions: [], shellCwd: null, ...change,
  });
  const localShell = analyzePreparedButton(prepared({
    actions: [{kind: 'shell', value: 'echo hi'}, {kind: 'notify', value: 'done'}],
    shellCwd: '/tmp/work',
  }));
  if (!localShell.runnable) assert.fail('a shell plan with a folder must run');
  const {calls, host} = recorder();
  await executeMappedActions(localShell.actions, host);
  assert.deepEqual(calls, ['shell:0', 'notify:output 0', 'notify:done']);
  assert.equal(localShell.needsConfirmation, true);

  const localEffects = analyzePreparedButton(prepared({actions: [{kind: 'notify', value: 'done'}]}));
  if (!localEffects.runnable) assert.fail('a local notice must run');
  assert.equal(localEffects.needsConfirmation, false);

  const importedEffects = analyzePreparedButton(prepared({
    origin: 'imported', actions: [{kind: 'notify', value: 'done'}],
  }));
  if (!importedEffects.runnable) assert.fail('an imported notice must run');
  assert.equal(importedEffects.needsConfirmation, true);

  const importedCommand = analyzePreparedButton(prepared({
    origin: 'imported', actions: [{kind: 'command', value: 'session.new'}],
  }));
  if (importedCommand.runnable) assert.fail('an imported session command must be refused');
  assert.match(importedCommand.reason, /not allowed for imported/);

  const importedDiff = analyzePreparedButton(prepared({
    origin: 'imported', actions: [{kind: 'command', value: 'tab.diff'}],
  }));
  assert.equal(importedDiff.runnable, true);
  for (const value of [' tab.diff ', 'panel.reveal.diff']) {
    const alias = analyzePreparedButton(prepared({
      origin: 'imported', actions: [{kind: 'notify', value: 'first'}, {kind: 'command', value}],
    }));
    assert.equal(alias.runnable, false);
    assert.ok(!('actions' in alias), 'do not expose a partially runnable plan');
  }

  const unsupported = analyzePreparedButton(prepared({actions: [{kind: 'command', value: 'tools.hosts'}]}));
  if (unsupported.runnable) assert.fail('an unsupported command must be refused');
  assert.match(unsupported.reason, /Tools & MCP/);

  const noFolder = analyzePreparedButton(prepared({
    actions: [{kind: 'shell', value: 'echo hi'}], shellCwd: null,
  }));
  if (noFolder.runnable) assert.fail('a shell action needs a trusted folder');
  assert.match(noFolder.reason, /safe shell folder/);

  const invalidOverride = analyzePreparedButton(prepared({actions: [{kind: 'set', key: 'bad', value: 'x'}]}));
  if (invalidOverride.runnable) assert.fail('an invalid override must be refused');
  assert.match(invalidOverride.reason, /Invalid theme override/);
});

test('button eligibility reports known controls and native-checked Rhai', () => {
  assert.equal(buttonEligibility({steps: [], script: 'print(1)', file: null}).checkedOnRun, true);
  assert.equal(buttonEligibility({steps: [], script: 'print(1)', file: null}).runnable, true);
  assert.equal(buttonEligibility({steps: [], script: null, file: 'a.rhai'}).checkedOnRun, true);
  assert.equal(buttonEligibility({steps: [], script: null, file: null}).runnable, false);

  const shell = buttonEligibility({steps: ['shell: echo hi'], script: null, file: null});
  assert.equal(shell.runnable, true);
  assert.match(shell.summary, /shell steps ask before running/);

  const imported = buttonEligibility({steps: ['profile: work'], script: null, file: null}, 'imported');
  assert.equal(imported.runnable, false);
  assert.match(imported.summary, /some steps cannot run here/);
  assert.match(imported.reasons[0], /not allowed for imported/);

  const blocked = buttonEligibility({steps: ['open: future.view'], script: null, file: null});
  assert.equal(blocked.runnable, false);
  assert.match(blocked.reasons[0], /does not exist in Electron/);
});

test('shortcut binding mirrors the keymap: built-ins win, then the first button', () => {
  const first = button('first', 'First', 'alt+f5');
  const duplicate = button('duplicate', 'Duplicate', 'alt+f5');
  const builtin = button('builtin', 'Built-in', 'ctrl+n');
  const invalid = button('invalid', 'Invalid', 'ctrl+');
  const {bindings, notices} = buttonShortcuts([first, duplicate, builtin, invalid], '');

  assert.deepEqual(bindings.map(binding => binding.value.id), ['first']);
  assert.match(notices[0], /`duplicate`: alt\+f5 is already Button: First/);
  assert.match(notices[1], /`builtin`: ctrl\+n is already New session/);
  assert.match(notices[2], /`invalid`: ctrl\+ is not a valid shortcut/);
  assert.deepEqual(buttonShortcuts([button('mac', 'Mac', 'primary+n')], 'darwin').bindings, []);
});

test('mapped actions run in order through the host', async () => {
  const {calls, host} = recorder();
  await executeMappedActions([
    bind('open: files'),
    bind('insert: note'),
    bind('prompt: hello'),
    bind('theme: dark'),
    bind('set: color.accent=#fff'),
    bind('profile: work'),
    bind('session.interrupt'),
    bind('composer.focus'),
    bind('shell: echo hi', 2),
    bind('notify: done'),
    bind('close: notes'),
  ], host);
  assert.deepEqual(calls, [
    'open:files', 'insert:note', 'prompt:hello', 'theme:dark', 'override:color.accent=#fff',
    'profile:work', 'interrupt', 'focusComposer', 'shell:2', 'notify:output 2', 'notify:done', 'close:notes',
  ]);
});

test('approval and async effects stay ordered across empty steps', async () => {
  const plan = analyzePreparedButton({
    id: 'plan-1', origin: 'local', shellCwd: '/tmp/work',
    actions: [
      {kind: 'shell', value: ' '},
      {kind: 'prompt', value: ''},
      {kind: 'shell', value: 'echo hi'},
      {kind: 'insert', value: 'after'},
    ],
  });
  assert.ok(plan.runnable && plan.needsConfirmation);
  const {host, calls} = recorder({runShell: index => {
    calls.push(`approve:${index}`);
    return Promise.resolve('approved');
  }});
  const run = executeMappedActions(plan.actions, host);
  assert.deepEqual(calls, ['approve:2']);
  await run;
  assert.deepEqual(calls, ['approve:2', 'notify:approved', 'insert:after']);
});

test('a thrown effect stops the run and a subsequent run can proceed', async () => {
  const {calls, host} = recorder({sendPrompt: async () => { throw new Error('The button failed.'); }});
  await assert.rejects(executeMappedActions([bind('prompt: hello'), bind('copy: stale')], host), /The button failed/);
  await executeMappedActions([bind('copy: fresh')], host);
  assert.deepEqual(calls, ['copy:fresh']);
});

test('reporting a failed session operation locally does not authorize a following effect', async () => {
  for (const step of ['sidebar.pin', 'session.interrupt', 'prompt: hello']) {
    const failure = async () => 'not confirmed';
    const {calls, host} = recorder({toggleSessionPin: failure, interruptSession: failure, sendPrompt: failure});
    await assert.rejects(executeMappedActions([bind(step), bind('shell: echo hi'), bind('copy: stale')], host), /not confirmed/);
    assert.deepEqual(calls, []);
  }
});

test('a run resolves prompts against the destination it navigated to', async () => {
  const prompts: Array<string | null> = [];
  const {host} = recorder();
  function runHost() {
    const session = createActionSession('old-session');
    return {
      ...host,
      navigate(command: string) { session.move(command === 'session.new' ? null : 'next-session'); },
      async sendPrompt() { prompts.push(session.resolve()); return true as const; },
    };
  }
  await executeMappedActions([bind('session.new'), bind('prompt: first')], runHost());
  assert.deepEqual(prompts, [null], 'the prompt starts the new session, not the old selection');

  await executeMappedActions([bind('session.next'), bind('prompt: second')], runHost());
  assert.deepEqual(prompts, [null, 'next-session']);
});
