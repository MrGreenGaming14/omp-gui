import assert from 'node:assert/strict';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import {access, mkdir, mkdtemp, readFile, realpath, rename, rm, symlink, writeFile} from 'node:fs/promises';
import {createRequire} from 'node:module';
import {tmpdir} from 'node:os';
import {dirname, extname, join, resolve} from 'node:path';
import {setTimeout as delay} from 'node:timers/promises';
import {fileURLToPath} from 'node:url';
import {activityTurn, approvalId, approvalTurn, backgroundQuestion, backgroundTurn, feedbackTurn, interruptTurn, keyboardApprovals, orchard, protocolLog, seedInterruptTurn, station, steeringTurn, streamingTurn} from './smoke-codex.mjs';
import {exerciseUserTiles, exerciseUserTileRestart, interceptSessionConsent} from './user-tile-smoke.mjs';
import {exerciseAurora, exerciseProfileContrast, exerciseTheme, exerciseThemeFallback, seedProfileContrast} from './theme-smoke.mjs';
import {exerciseLiveTools} from './live-tools-smoke.mjs';
import {exerciseFullOutput} from './full-output-smoke.mjs';
import {exerciseLocalImages, localImageTurn, seedLocalImages} from './image-smoke.mjs';
import {exerciseApprovalKeys} from './approval-keys-smoke.mjs';
import {exerciseApprovalScope, seedApprovalScope} from './approval-scope-smoke.mjs';
import {exerciseAskForm} from './ask-form-smoke.mjs';
import {exerciseJam} from './jam-smoke.mjs';
import {exerciseAppearance} from './appearance-smoke.mjs';
import {exerciseSessionSummary} from './session-summary-smoke.mjs';
import {exerciseSessionActivity, prepareSessionActivity} from './session-activity-smoke.mjs';
import {exerciseNotesClose} from './notes-smoke.mjs';
import {exerciseProjectWorkspace, projectReplacement, seedProjectWorktrees} from './project-workspace-smoke.mjs';
import {exerciseInterop} from './interop-smoke.mjs';
import {exerciseComposer} from './composer-smoke.mjs';
import {exercisePlugins} from './plugins-smoke.mjs';
import {exerciseChat, seedChat} from './chat-smoke.mjs';
import {exerciseProcessManager} from './process-manager-smoke.mjs';

const askFormOnly = process.argv.includes('--ask-form-only');
const liveToolsFlag = process.argv.find(flag => ['--live-command', '--live-files', '--full-output-only'].includes(flag));
const fullOutputOnly = liveToolsFlag === '--full-output-only';
const localImagesOnly = process.argv.includes('--local-images-only');
const workspaceFocusOnly = process.argv.includes('--workspace-focus-only');
const paneSplitMenuOnly = process.argv.includes('--pane-split-menu-only');
const projectToolKeysOnly = process.argv.includes('--project-tool-keys-only');
const jamOnly = process.argv.includes('--jam-only');
const interopOnly = process.argv.includes('--interop-only');
const steerOnly = process.argv.includes('--steer-only');
const streamingOnly = process.argv.includes('--streaming-only');
const approvalKeysOnly = process.argv.includes('--approval-keys-only');
const approvalScopeOnly = process.argv.includes('--approval-scope-only');
const backgroundOnly = process.argv.includes('--background-only');
const backgroundSessionTitle = 'general';
const resetLayoutOnly = process.argv.includes('--workbench-reset-only');
const layoutTemplatesOnly = process.argv.includes('--layout-templates-only');
const profileContrastOnly = process.argv.includes('--profile-contrast-only');
const sidebarOnly = process.argv.includes('--sidebar-only');
const sidebarFirst = 'Division orchard notes';
const sidebarRecent = `Division station ${'long conversation title with shared words '.repeat(4)}ending in Polaris`;
const sidebarFilename = `division-${'wide-common-filename-prefix-'.repeat(7)}rightmost-extension.txt`;
const sidebarFileText = 'The full filename identifies this saved fixture.\n';
const sessionSummaryOnly = process.argv.includes('--session-summary-only');
const sessionActivityOnly = process.argv.includes('--session-activity-only');
const usageOnly = process.argv.includes('--usage-only');
const notesCloseOnly = process.argv.includes('--notes-close-only');
const sandboxProvidersOnly = process.argv.includes('--sandbox-providers-only');
const hostLimitsOnly = process.argv.includes('--host-limits-only');
const projectWorkspaceOnly = process.argv.includes('--project-workspace-only');
const composerOnly = process.argv.includes('--composer-only');
const chatOnly = process.argv.includes('--chat-only');
const appearanceOnly = process.argv.includes('--appearance-only');
const pluginsOnly = process.argv.includes('--plugins-only');
const processManagerOnly = process.argv.includes('--process-manager-only');
const themeFallbackOnly = process.argv.includes('--theme-fallback-only');
const settingsScrollOnly = process.argv.includes('--settings-scroll-only');

const require = createRequire(import.meta.url);
const script = fileURLToPath(import.meta.url);
const desktop = dirname(script);
const renderer = new URL('./dist/renderer/index.html', import.meta.url);
const appData = (env = process.env) => join(env.XDG_DATA_HOME, 'omgui');
const tileCheckpoint = root => join(root, 'user-tile-smoke.json');

function restartTileScript(env, scriptPath) {
  return {
    original: join(appData(env), 'profiles', 'default', scriptPath),
    backup: join(env.OMGUI_SMOKE_ROOT, 'held-user-tile.rhai'),
  };
}

async function childRun(name, executable, args, env, timeout, {processGroup = false} = {}) {
  const child = spawn(executable, args, {cwd: desktop, env, stdio: 'inherit', detached: processGroup});
  const stop = () => {
    if (!processGroup) return child.kill('SIGKILL');
    if (!child.pid) return;
    try {
      process.kill(-child.pid, 'SIGKILL');
    } catch (error) {
      if (error.code !== 'ESRCH') throw error;
    }
  };
  let timedOut = false;
  const timer = setTimeout(() => {
    timedOut = true;
    stop();
  }, timeout);
  try {
    const [code, signal] = await once(child, 'close');
    assert.ok(!timedOut, `${name} timed out`);
    assert.equal(code, 0, `${name} failed (${signal ?? `exit ${code}`})`);
  } finally {
    clearTimeout(timer);
    // If startup or an assertion failed, don't leave Chromium helpers running.
    if (processGroup) stop();
  }
}

const shellQuote = text => `'${text.replaceAll("'", "'\\''")}'`;

async function launch() {
  assert.equal(process.platform, 'linux', 'The isolated desktop smoke uses Linux (run under Xvfb)');
  // The installed distribution is a prerequisite; requiring Electron's npm
  // entry instead could download it when the local binary is missing.
  const electronPackage = dirname(require.resolve('electron'));
  const executable = (await readFile(join(electronPackage, 'path.txt'), 'utf8')).trim();
  const temporary = await mkdtemp(join(tmpdir(), 'omgui-desktop-smoke-'));
  try {
    const root = await realpath(temporary);
    // Do not inherit a user's credentials, harness overrides, PATH, or profile.
    const env = {
      OMGUI_SMOKE_ROOT: root,
      PATH: join(root, 'bin'),
      HOME: join(root, 'home'),
      TMPDIR: join(root, 'tmp'),
      XDG_DATA_HOME: join(root, 'data'),
      XDG_CONFIG_HOME: join(root, 'config'),
      XDG_CACHE_HOME: join(root, 'cache'),
      ...(!backgroundOnly ? {OMGUI_NO_SYSTEM_NOTIFICATIONS: '1'} : {}),
      ...(usageOnly ? {OMGUI_SMOKE_USAGE: '1'} : {}),
      ...(process.argv.includes('--themes-only') ? {OMGUI_SMOKE_THEMES: '1'} : {}),
      XDG_RUNTIME_DIR: join(root, 'runtime'),
      // Exercise offline usage and update states without contacting release feeds.
      HTTPS_PROXY: 'http://127.0.0.1:1',
      HTTP_PROXY: 'http://127.0.0.1:1',
      // Force the application's normal scratch-file identity fallback. An
      // unset bus address can autolaunch against the display's user session.
      DBUS_SESSION_BUS_ADDRESS: `unix:path=${join(root, 'no-session-bus')}`,
      DBUS_SYSTEM_BUS_ADDRESS: `unix:path=${join(root, 'no-system-bus')}`,
    };
    for (const key of ['DISPLAY', 'XAUTHORITY', 'LANG', 'LC_ALL']) {
      if (process.env[key]) env[key] = process.env[key];
    }
    if (process.env.OMGUI_SCREENSHOT) env.OMGUI_SCREENSHOT = resolve(process.env.OMGUI_SCREENSHOT);
    await Promise.all(['bin', 'home', 'tmp', 'data', 'config', 'cache', 'runtime', 'electron', 'orchard', 'station']
      .map(name => mkdir(join(root, name), {mode: 0o700})));
    const electron = join(process.env.ELECTRON_OVERRIDE_DIST_PATH || join(electronPackage, 'dist'), executable);
    const electronEnv = {...env, LP_NUM_THREADS: '1'};
    if (pluginsOnly) {
      const data = appData(env);
      await mkdir(data);
      await writeFile(join(data, 'config.toml'), 'version = 1\n[network.discovery]\nmdns = false\ntailscale = false\n');
      for (const key of ['OMGUI_OPENCODE_PROOF', 'OMGUI_OPENCODE_PROOF_RUN']) {
        if (process.env[key]) electronEnv[key] = resolve(process.env[key]);
      }
      assert.equal(Boolean(electronEnv.OMGUI_OPENCODE_PROOF), Boolean(electronEnv.OMGUI_OPENCODE_PROOF_RUN));
      await childRun('Desktop plugins smoke', electron,
        ['--disable-background-networking', script, '--plugins-only'], electronEnv, 70_000, {processGroup: true});
      console.log('Desktop plugins smoke passed: scope isolation, canceled and stale plans, native config lifecycle');
      return;
    }
    if (interopOnly) {
      const fixture = fileURLToPath(new URL('./interop-smoke.mjs', import.meta.url));
      const data = appData(env);
      await Promise.all([mkdir(data), mkdir(join(root, 'omp-agent'))]);
      await writeFile(join(data, 'config.toml'), 'version = 1\n[harness]\ndefault = "claude-code"\n[network.discovery]\nmdns = false\ntailscale = false\n');
      for (const harness of ['claude', 'omp']) {
        await writeFile(join(env.PATH, harness),
          `#!/bin/sh\nexec ${shellQuote(process.execPath)} ${shellQuote(fixture)} ${harness} "$@"\n`, {mode: 0o700});
      }
      const codex = fileURLToPath(new URL('./smoke-codex.mjs', import.meta.url));
      await writeFile(join(env.PATH, 'codex'),
        `#!/bin/sh\nexec ${shellQuote(process.execPath)} ${shellQuote(codex)} "$@"\n`, {mode: 0o700});
      try {
        await childRun('Desktop interop and permission controls smoke', electron,
          ['--disable-background-networking', script, '--interop-only'], electronEnv, 25_000, {processGroup: true});
      } catch (error) {
        const events = await readFile(join(root, 'interop-events'), 'utf8').catch(cause => {
          if (cause.code !== 'ENOENT') throw cause;
          return '';
        });
        if (events) console.error(`Interop fixture events:\n${events.trimEnd()}`);
        throw error;
      }
      console.log('Desktop interop smoke passed: LOA launch, streaming, cancellation, history, caller opt-ins, and Codex presets');
      return;
    }
    if (notesCloseOnly) {
      for (const phase of ['save', 'discard', 'check']) {
        await childRun(`Desktop Notes close: ${phase}`, electron,
          ['--disable-background-networking', '--disable-breakpad', script, '--notes-close-only'],
          {...electronEnv, OMGUI_SMOKE_NOTES_PHASE: phase}, 20_000, {processGroup: true});
      }
      console.log('Desktop Notes smoke passed: stale recovery and copy, hidden close, failed save, detached quit, and clean close');
      return;
    }
    if (resetLayoutOnly) return await replayWorkbenchReset(electron, electronEnv);
    if (layoutTemplatesOnly) {
      return await childRun('Desktop layout templates smoke', electron,
        ['--disable-background-networking', script, '--layout-templates-only'], electronEnv, 20_000);
    }
    if (hostLimitsOnly) {
      await mkdir(appData(env));
      await writeFile(join(appData(env), 'config.toml'), 'version = 1\n[remote_hosts.build]\nhost = "build.invalid"\n');
      // Only OpenSSH's offline configuration lookup is needed; no connection is made.
      await symlink('/usr/bin/ssh', join(env.PATH, 'ssh'));
      await childRun('Desktop remote host limits smoke', electron,
        ['--disable-background-networking', script, '--host-limits-only'], electronEnv, 20_000, {processGroup: true});
      console.log('Desktop remote host limits smoke passed');
      return;
    }
    if (processManagerOnly) {
      await childRun('Desktop Process Manager smoke', electron,
        ['--disable-background-networking', script, '--process-manager-only'], electronEnv, 25_000, {processGroup: true});
      console.log('Process Manager passed: native snapshot, then synthetic shadow, hold, recovery and unavailable readings');
      return;
    }
    if (sandboxProvidersOnly) {
      await childRun('Desktop Sandbox providers smoke', electron,
        ['--disable-background-networking', script, '--sandbox-providers-only'], electronEnv, 20_000, {processGroup: true});
      console.log('Desktop Sandbox providers smoke passed');
      return;
    }
    if (profileContrastOnly) {
      await seedProfileContrast(appData(env));
      return await childRun('Desktop active workspace profile contrast smoke', electron,
        ['--disable-background-networking', script, '--profile-contrast-only'], electronEnv, 15_000);
    }
    if (settingsScrollOnly) {
      // Native Peers opens its stores normally, but must not start a daemon in this UI-only run.
      await assert.rejects(access(join(dirname(await realpath(electron)), 'omgui-netd')), {code: 'ENOENT'},
        'Use the unbundled Electron distribution without a sibling omgui-netd');
      return await childRun('Desktop Settings scroll isolation', electron,
        ['--disable-background-networking', '--disable-breakpad', script, '--settings-scroll-only'],
        electronEnv, 20_000, {processGroup: true});
    }
    const realOmp = fullOutputOnly && !approvalScopeOnly && !askFormOnly && !paneSplitMenuOnly &&
      !sessionSummaryOnly && !sessionActivityOnly && !composerOnly && process.env.OMGUI_SMOKE_OMP;
    if (realOmp) {
      electronEnv.OMGUI_SMOKE_REAL_OMP = '1';
      electronEnv.PI_CODING_AGENT_DIR = join(root, 'omp-agent');
      await Promise.all([
        mkdir(join(root, 'omp-sessions'), {mode: 0o700}),
        mkdir(electronEnv.PI_CODING_AGENT_DIR, {mode: 0o700}),
        symlink('/bin/bash', join(env.PATH, 'bash')),
        symlink('/usr/bin/seq', join(env.PATH, 'seq')),
      ]);
    }
    const harness = (approvalScopeOnly || sessionSummaryOnly || sessionActivityOnly || composerOnly || askFormOnly || liveToolsFlag) &&
      !paneSplitMenuOnly ? 'omp' : 'codex';
    const fixtureName = harness === 'codex' ? './smoke-codex.mjs'
      : sessionSummaryOnly ? './session-summary-smoke.mjs'
      : sessionActivityOnly ? './session-activity-smoke.mjs'
      : composerOnly || approvalScopeOnly ? './composer-smoke.mjs'
      : askFormOnly ? './ask-form-smoke.mjs'
      : fullOutputOnly ? './full-output-smoke.mjs' : './live-tools-smoke.mjs';
    const fixture = fileURLToPath(new URL(fixtureName, import.meta.url));
    // In the empty profile, reject the normal version probe and record any
    // attempted session launch without running a harness.
    const harnessScript = paneSplitMenuOnly
      ? `#!/bin/sh\nif [ "$#" -ne 1 ] || [ "$1" != --version ]; then\n  printf '%s\\n' '{"event":"harness-launch"}' >> ${shellQuote(protocolLog(root))}\nfi\nexit 127\n`
      : realOmp
      ? `#!/bin/sh\ncase " $* " in
  *" --mode rpc-ui "*|*" --mode rpc "*) set -- "$@" --no-extensions --no-title --no-lsp --no-judge --no-spotlight --no-rules --no-context-files --approval-mode yolo --session-dir ${shellQuote(join(root, 'omp-sessions'))} --extension ${shellQuote(join(desktop, 'full-output-provider.ts'))} --model shell-replay/proof ;;
esac
exec ${shellQuote(resolve(realOmp))} "$@"\n`
      : `#!/bin/sh\nexec ${shellQuote(process.execPath)} ${shellQuote(fixture)} "$@"\n`;
    await Promise.all([
      symlink(process.execPath, join(env.PATH, 'node')),
      writeFile(join(env.PATH, harness), harnessScript, {mode: 0o700}),
    ]);
    if (approvalScopeOnly) {
      const data = appData(env);
      const agent = join(root, 'omp-agent');
      electronEnv.PI_CODING_AGENT_DIR = agent;
      await Promise.all([mkdir(data), mkdir(agent)]);
      await writeFile(join(agent, 'config.yml'), 'modelRoles:\n  default: example/reasoner:low\n');
      const config = join(data, 'config.toml');
      await writeFile(config, 'version = 1\n[network.discovery]\nmdns = false\ntailscale = false\n[interop]\nenabled = false\n' +
        '[harness]\ndefault = "omp"\n[harness.approval_modes.omp]\nmode = "always-ask"\n');
      await childRun('Native OMP journal seed', process.execPath, [script, '--seed', '--approval-scope-only'], electronEnv, 12_000);
      const args = ['--disable-background-networking', script, '--approval-scope-only'];
      await childRun('Desktop OMP approval scope', electron, args, electronEnv, 20_000, {processGroup: true});
      // Change the actual persisted default with the app stopped. Unlike the
      // composer choice, this changes inheriting chats without touching overrides.
      const saved = await readFile(config, 'utf8');
      const defaultMode = /(^\[harness\.approval_modes\.omp\]\r?\n(?:(?!\[)[^\n]*\n)*?mode\s*=\s*)"always-ask"/m;
      assert.match(saved, defaultMode, 'The composer must not change the saved OMP default');
      await writeFile(config, saved.replace(defaultMode, '$1"write"'));
      await childRun('Desktop OMP approval scope cold relaunch', electron, [...args, '--approval-scope-relaunch'],
        electronEnv, 20_000, {processGroup: true});
      const requests = (await readFile(join(root, 'composer-rpc.jsonl'), 'utf8')).trim().split('\n').map(line => JSON.parse(line));
      assert.ok(requests.every(frame => frame.type !== 'prompt'), 'Changing permissions and visiting saved chats must not send a prompt');
      console.log('Desktop OMP approval scope smoke passed: disclosure before selection, isolated chat override, and inherited default after relaunch');
      return;
    }
    if (chatOnly) {
      await childRun('Native chat history seed', process.execPath, [script, '--seed', '--chat-only'], env, 25_000);
      await childRun('Desktop chat smoke', electron,
        ['--disable-background-networking', '--disable-smooth-scrolling', '--disable-features=OverlayScrollbar', script, '--chat-only'],
        electronEnv, 40_000,
        {processGroup: true});
      console.log('Desktop chat smoke passed: history input, anchoring, restoration, live follow and compact drafts');
      return;
    }
    if (sessionSummaryOnly) return await childRun('Desktop session summary smoke', electron,
      ['--disable-background-networking', script, '--session-summary-only'], electronEnv, 22_000, {processGroup: true});
    if (sessionActivityOnly) {
      const native = require('./native/omgui_app.node');
      const data = appData(env);
      await mkdir(data);
      try {
        await prepareSessionActivity(native, data, root);
      } finally {
        await native.shutdown(data);
      }
      const args = ['--disable-background-networking', '--disable-breakpad', script, '--session-activity-only'];
      await childRun('Desktop live Session Activity smoke', electron, args, electronEnv, 100_000, {processGroup: true});
      await childRun('Desktop reopened Session Activity smoke', electron, [...args, '--session-activity-reopened', '--dark'],
        electronEnv, 20_000, {processGroup: true});
      return;
    }
    if (composerOnly) {
      const agent = join(root, 'omp-agent');
      electronEnv.PI_CODING_AGENT_DIR = agent;
      const orchardFolder = join(root, 'orchard');
      const projectConfig = join(orchardFolder, '.omp');
      await Promise.all([mkdir(agent), mkdir(projectConfig)]);
      await Promise.all([
        writeFile(join(agent, 'config.yml'), 'modelRoles:\n  default: example/reasoner:low\n  plan: example/reasoner:medium\n'),
        writeFile(join(projectConfig, 'config.yml'), 'modelRoles:\n  default: example/reasoner:high\n  smol: example/plain\n'),
      ]);
      const native = require('./native/omgui_app.node');
      const data = appData(env);
      try {
        await native.createProject(data, 'Orchard', orchardFolder, '');
      } finally {
        await native.shutdown(data);
      }
      const args = ['--disable-background-networking', '--force-device-scale-factor=1.25', script, '--composer-only'];
      await childRun('Desktop composer smoke', electron, args, electronEnv, 35_000, {processGroup: true});
      await childRun('Desktop reopened composer smoke', electron, [...args, '--composer-restart'],
        electronEnv, 20_000, {processGroup: true});
      console.log('Desktop composer smoke passed: new, project and live effort; model role, Chat mode and Rules; Tab model arguments and live palette');
      return;
    }
    if (projectWorkspaceOnly) {
      await seedProjectWorktrees(root);
      await writeFile(protocolLog(root), '');
      const args = ['--disable-background-networking', script, '--project-workspace-only'];
      await childRun('Desktop first project and workspace routing', electron, args, electronEnv, 30_000);
      await rename(join(root, 'orchard'), projectReplacement(root));
      await childRun('Desktop missing project after restart', electron, [...args, '--project-workspace-restart'], electronEnv, 25_000);
      console.log('Desktop project workspace smoke passed: first-run project, Recents, Files and Diff, missing folder cancellation and repair, and harness process cwd');
      return;
    }
    if (usageOnly) {
      const at = Date.now();
      const live = JSON.stringify({generatedAt: at, reports: [{
        provider: 'anthropic', fetchedAt: at, metadata: {credentialId: 'invalid-id'},
        resetCredits: {availableCount: 2, redeemableCount: 1},
      }]});
      await writeFile(join(env.PATH, 'omp'), `#!/bin/sh
case "$*" in
  'usage --json') printf '%s\\n' ${shellQuote(live)} ;;
  'usage --history --days 1 --json') printf '%s\\n' '{"entries":[]}' ;;
  *) exit 127 ;;
esac
`, {mode: 0o700});
    }
    if (!askFormOnly && !liveToolsFlag && !paneSplitMenuOnly) await childRun('Native journal seed', process.execPath,
      [script, '--seed', ...(localImagesOnly ? ['--local-images-only'] : []), ...(streamingOnly ? ['--streaming-only'] : []),
        ...(backgroundOnly ? ['--background-only'] : [])], env, 8_000);
    if (projectToolKeysOnly || jamOnly) {
      const native = require('./native/omgui_app.node');
      const data = appData(env);
      const rows = JSON.parse(await native.listSessions(data));
      const orchardSession = rows.find(row => row.title === orchard.prompt);
      assert.ok(orchardSession, 'The seeded orchard chat must survive native shutdown');
      await native.createProject(data, 'Orchard', join(root, 'orchard'), '');
      await native.moveSession(data, orchardSession.id, 'Orchard');
      assert.equal(JSON.parse(await native.listSessions(data)).find(row => row.id === orchardSession.id)?.project, 'Orchard');
      await native.shutdown(data);
    }
    if (sidebarOnly) {
      const native = require('./native/omgui_app.node');
      const data = appData(env);
      const rows = JSON.parse(await native.listSessions(data));
      const first = rows.find(row => row.title === orchard.prompt);
      const recent = rows.find(row => row.title === station.prompt);
      assert.ok(first && recent, 'The two sidebar fixture sessions must survive native shutdown');
      try {
        await native.createProject(data, 'Orchard', join(root, 'orchard'), '');
        await native.moveSession(data, first.id, 'Orchard');
        await native.renameSession(data, first.id, sidebarFirst);
        await native.renameSession(data, recent.id, sidebarRecent);
        await writeFile(join(root, 'orchard', sidebarFilename), sidebarFileText);
      } finally {
        await native.shutdown(data);
      }
      await writeFile(protocolLog(root), '');
      await childRun('Desktop sidebar smoke', electron,
        ['--disable-background-networking', script, '--sidebar-only', ...(process.argv.includes('--dark') ? ['--dark'] : [])],
        electronEnv, 20_000);
      assert.deepEqual(await protocolFrames(root), [], 'Sidebar navigation and file previews must not contact the harness');
      console.log('Desktop sidebar smoke passed: filtered shortcuts, modal and compact navigation, full row names, and palette keys');
      return;
    }
    await writeFile(protocolLog(root), '');
    if (appearanceOnly) {
      const args = ['--disable-background-networking', script, '--appearance-only'];
      await childRun('Desktop Appearance edits', electron, args, electronEnv, 25_000);
      await childRun('Desktop Appearance cold relaunch', electron, [...args, '--appearance-relaunch'], electronEnv, 15_000);
      assert.deepEqual(await protocolFrames(root), [], 'Opening Appearance and saved chats must not launch a harness');
      console.log('Desktop Appearance smoke passed: live text scale and width, guarded exits, draft retention, relaunch and independent reset');
      return;
    }
    if (themeFallbackOnly) {
      await childRun('Desktop Appearance theme fallback', electron,
        ['--disable-background-networking', '--disable-breakpad', script, '--theme-fallback-only'],
        electronEnv, 20_000, {processGroup: true});
      assert.deepEqual(await protocolFrames(root), [], 'Theme fallback and reselection must not launch a harness');
      return;
    }
    const tilesOnly = process.argv.includes('--user-tiles-only');
    const themeOnly = process.argv.includes('--themes-only');
    const feedbackOnly = process.argv.includes('--session-feedback-only');
    if (feedbackOnly) {
      const native = require('./native/omgui_app.node');
      const data = appData(env);
      await native.profilesSaveBar(data, JSON.stringify({kind: 'add', id: 'delivery', place: 'topbar'}));
      await native.profilesSaveButton(data, JSON.stringify({
        previousId: null, bars: ['delivery'],
        button: {id: 'follow', label: 'Follow up', icon: null, tooltip: null, keys: null, iconOnly: false,
          steps: [`prompt: ${station.prompt}`, 'sidebar.pin', 'sidebar.pin', 'insert: Sent'], script: null, file: null},
      }));
      await native.shutdown(data);
    }
    const electronArgs = ['--disable-background-networking', script, ...process.argv.slice(2).filter(flag =>
      flag === '--ask-form-only' ||
      ['--themes-only', '--user-tiles-only', '--session-feedback-only', '--workspace-focus-only', '--pane-split-menu-only',
        '--project-tool-keys-only', '--jam-only', liveToolsFlag, '--steer-only', '--streaming-only',
        '--local-images-only', '--approval-keys-only', '--background-only', '--usage-only', '--dark'].includes(flag))];
    if (backgroundOnly) {
      await childRun('Desktop background mode', electron, electronArgs, electronEnv, 30_000);
      const frames = await protocolFrames(root);
      assert.deepEqual(frames.filter(frame => frame.method === 'turn/start').map(frame => frame.params.input[0].text),
        [keyboardApprovals[0].prompt, backgroundTurn.prompt]);
      assert.equal(frames.filter(frame => frame.event === 'stdin-closed').length, 1);
      assert.deepEqual(frames.filter(frame => frame.id === keyboardApprovals[0].id).map(frame => frame.result),
        [{decision: 'accept'}], 'Only the explicit Allow once should reach the harness');
      assert.deepEqual(frames.filter(frame => frame.id === backgroundQuestion.id).map(frame => frame.result),
        [{answers: {color: {answers: []}}}], 'Only the explicit Skip question should reach the harness');
      await childRun('Quit while hidden with notifications disabled', electron, [...electronArgs, '--hidden-quit'],
        {...electronEnv, OMGUI_NO_SYSTEM_NOTIFICATIONS: '1'}, 15_000);
      await childRun('Desktop background restart', electron, [...electronArgs, '--restart'], electronEnv, 15_000);
      console.log('Desktop background smoke passed: live opt-in, pending approval and question, notification deduplication, relaunch, Quit, persistence and last close');
      return;
    }
    if (workspaceFocusOnly) {
      await childRun('Desktop workspace focus setup', electron, electronArgs, electronEnv, 35_000);
      await childRun('Desktop workspace focus relaunch', electron,
        [...electronArgs, '--workspace-focus-relaunch'], electronEnv, 12_000);
      console.log('Desktop workspace focus smoke passed: fresh Message autofocus and restored Decisions focus after window close');
      return;
    }
    const smokeName = paneSplitMenuOnly ? 'Desktop pane split menu smoke' : tilesOnly ? 'Desktop user tile smoke' : 'Desktop workspace smoke';
    await childRun(smokeName, electron, electronArgs, electronEnv, 35_000);
    if (paneSplitMenuOnly) {
      assert.deepEqual(await protocolFrames(root), [], 'Using layout commands must not launch or contact a harness');
      console.log('Desktop pane split smoke passed: Add, Split, and keyboard choosers in main and detached windows');
      return;
    }
    if (askFormOnly) {
      console.log('Desktop ask form smoke passed: required and optional choices, local keys, and exact OMP responses');
      return;
    }
    if (liveToolsFlag) {
      if (!fullOutputOnly) console.log(`Desktop ${liveToolsFlag.slice(2)} preview smoke passed`);
      return;
    }
    const frames = await protocolFrames(root);
    if (jamOnly) {
      assert.deepEqual(frames, [], 'Local Jam programs must not contact a harness');
      console.log('Desktop Jam smoke passed: edit a copy, deny the original and approve the copy once');
      return;
    }
    if (projectToolKeysOnly) {
      assert.deepEqual(frames, [], 'Using project tools must not launch or contact a harness');
      console.log('Desktop project tool keyboard smoke passed: Files preview and Terminal start, focus, and command');
      return;
    }
    if (localImagesOnly) {
      assert.deepEqual(frames, [], 'Inspecting saved local images must not launch or contact a harness');
      console.log('Desktop local image smoke passed in Light and Dark');
      return;
    }
    if (usageOnly) {
      assert.deepEqual(frames, [], 'Reading saved Usage must not launch or contact a harness');
      console.log('Desktop Usage smoke passed: saved session tokens after restart without a harness; unreported spend is not zero');
      return;
    }
    const resumed = frames.filter(frame => frame.method === 'thread/resume').map(frame => frame.params.threadId);
    const stopped = frames.filter(frame => frame.event === 'stdin-closed' || (feedbackOnly && frame.event === 'unexpected-exit')).map(frame => frame.threadId);
    assert.deepEqual(stopped.sort(), resumed.sort(), 'Every resumed harness must exit');
    if (approvalKeysOnly) {
      console.log('Desktop approval keyboard smoke passed: bounded focus traversal, no implicit replies, explicit approval and denial, independent question and form');
      return;
    }
    if (steerOnly) {
      console.log('Desktop Steer smoke passed: the active turn used the steer after its tool completed, then Queue ran a follow-up');
      return;
    }
    if (themeOnly || feedbackOnly || streamingOnly) return;
    const {scriptPath} = JSON.parse(await readFile(tileCheckpoint(root), 'utf8'));
    const {original, backup} = restartTileScript(env, scriptPath);
    await rename(original, backup);
    await childRun('Desktop user tile restart smoke', electron,
      [...electronArgs, '--user-tile-restart'], electronEnv, 12_000);
    assert.deepEqual(await protocolFrames(root), frames, 'Reading restored tiles must not launch or contact a harness');
    if (tilesOnly) {
      console.log('Desktop user tile smoke passed: draft preview, native live reload, detached windows, permissions, and missing-script recovery after restart');
      return;
    }
    console.log('Desktop smoke passed: stored chats, drafts, resume, interrupt, approval denial, tiling, detached windows, layout persistence, compact navigation, user tile authoring and permissions, and harness shutdown');
  } finally {
    await rm(temporary, {recursive: true, force: true});
  }
}

async function replayWorkbenchReset(electron, env) {
  const layout = join(env.XDG_DATA_HOME, 'omgui', 'electron-layout.json');
  const snapshot = async () => {
    // Startup input focus can change independently of the saved arrangement.
    const {focus, ...arrangement} = JSON.parse(await readFile(layout, 'utf8'));
    return arrangement;
  };
  const run = phase => childRun(`Workbench reset: ${phase}`, electron,
    ['--disable-background-networking', '--disable-breakpad', script, '--workbench-reset-only'],
    {...env, OMGUI_SMOKE_RESET_PHASE: phase}, 20_000, {processGroup: true});

  await run('arrange');
  const customized = await snapshot();
  await run('cancel');
  assert.deepEqual(await snapshot(), customized, 'Cancel and Escape must leave the saved arrangement unchanged after quit');

  await run('confirm');
  const reset = await snapshot();
  const {root} = reset;
  assert.deepEqual(
    [root.axis, root.first.tabs, root.first.active, root.second.tabs, root.second.active],
    ['row', ['sidebar'], 'sidebar', ['chat'], 'chat'],
    'Confirmed reset must write the default layout, not merely fall back to it on launch',
  );
  await run('relaunch');
  assert.deepEqual(await snapshot(), reset, 'Relaunch must keep the saved default arrangement');
  console.log('Desktop workbench reset smoke passed: Cancel and Escape preserve the customized layout; confirmed reset persists');
}

async function waitFor(check, describe) {
  const deadline = performance.now() + 5_000;
  while (performance.now() < deadline) {
    const result = await check();
    if (result) return result;
    await delay(25);
  }
  assert.fail(await describe());
}

async function protocolFrames(root = process.env.OMGUI_SMOKE_ROOT) {
  const lines = (await readFile(protocolLog(root), 'utf8')).trim();
  return lines ? lines.split('\n').map(line => JSON.parse(line)) : [];
}

async function seed() {
  const root = process.env.OMGUI_SMOKE_ROOT;
  assert.ok(root, 'Seed only through npm run smoke');
  const native = require('./native/omgui_app.node');
  const data = appData();
  if (approvalScopeOnly) {
    try {
      await seedApprovalScope(native, data, root);
    } finally {
      await native.shutdown(data);
    }
    return;
  }
  if (chatOnly) {
    try {
      return await seedChat(native, data, root, waitFor);
    } finally {
      await native.shutdown(data);
    }
  }
  async function expectReply(id, text, working, status) {
    let transcript;
    await waitFor(async () => {
      transcript = JSON.parse(await native.transcript(data, id));
      return transcript.working === working && (status === undefined || transcript.status === status) &&
        transcript.messages.some(message => message.role === 'assistant' && message.text.includes(text));
    }, () => `Native transcript never showed ${JSON.stringify(text)} (working=${working}): ${JSON.stringify(transcript)}`);
  }
  try {
    const orchardId = await native.startSession(data, 'codex', join(root, 'orchard'));
    const stationId = await native.startSession(data, 'codex', join(root, 'station'));
    assert.ok(orchardId && stationId && orchardId !== stationId);
    // The streaming smoke needs history above the viewport before sending.
    const turns = streamingOnly ? 7 : 1;
    for (let i = 0; i < turns; i++) {
      await native.send(data, orchardId, orchard.prompt);
      await expectReply(orchardId, orchard.reply, false);
    }
    if (backgroundOnly) await native.renameSession(data, orchardId, backgroundSessionTitle);
    if (localImagesOnly) {
      const images = await seedLocalImages(join(root, 'orchard'));
      await native.send(data, orchardId, localImageTurn.prompt);
      await expectReply(orchardId, localImageTurn.heading, false);
      await native.send(data, orchardId, '', images);
      await waitFor(async () => {
        const {working, messages} = JSON.parse(await native.transcript(data, orchardId));
        return !working && messages.some(message => message.role === 'user' && message.images?.[0]?.key);
      }, () => 'Native transcript did not retain the sent PNG');
    }
    await native.send(data, stationId, station.prompt);
    await expectReply(stationId, station.reply, false);
    await native.send(data, stationId, seedInterruptTurn.prompt);
    await expectReply(stationId, seedInterruptTurn.reply, true);
    await native.interrupt(data, stationId);
    await expectReply(stationId, seedInterruptTurn.reply, false, 'Interrupted');
    const frames = await protocolFrames();
    assert.deepEqual(frames.filter(frame => frame.method === 'thread/start').map(frame => frame.params.cwd), [
      join(root, 'orchard'), join(root, 'station'),
    ]);
    assert.equal(frames.filter(frame => frame.method === 'turn/interrupt').length, 1);
  } finally {
    await native.shutdown(data);
  }
  assert.equal((await protocolFrames()).filter(frame => frame.event === 'stdin-closed').length, 2,
    'Native shutdown must close both harnesses');
}

// Page code only locates controls and observes state. Clicks and typing travel
// through Chromium's input path, not through injected calls to window.omgui.
function inPage(action, args) {
  const visible = element => element?.getClientRects().length > 0 &&
    getComputedStyle(element).visibility === 'visible' && !element.closest('[aria-hidden="true"], [inert]');
  const name = element => (element.getAttribute('aria-label') ?? element.innerText).trim();
  const nav = [...document.querySelectorAll(':is(nav, [role="navigation"])[aria-label="Sessions"]')].find(visible);
  const notes = [...document.querySelectorAll('section[aria-label="Project notes"]')].find(visible);
  const dialog = document.querySelector('dialog[open][aria-label="Sessions"]');
  const notesCloseDialog = document.querySelector('dialog[open][aria-label="Unsaved project notes"]');
  const projectDialog = document.querySelector('dialog[open][aria-label="Projects"]');
  const settings = document.querySelector('dialog[open][aria-label="Settings"]');
  const resetDialog = document.querySelector('dialog[open][aria-label="Reset layout?"]');
  const menu = document.querySelector('.tile-popover:popover-open');
  const commandPalette = document.querySelector('dialog[open][aria-label="Command palette"]');
  const tileCatalog = document.querySelector('dialog[open][aria-label="Tile catalog"]');
  const main = [...document.querySelectorAll('main, [role="main"]')].find(visible);
  const button = (title, scope = document) => [...(scope?.querySelectorAll('button') ?? [])]
    .find(element => visible(element) && name(element) === title);
  const author = document.querySelector('dialog[open][aria-label="User tiles"]');
  const settingsField = title => [...(settings?.querySelectorAll('label') ?? [])].find(label =>
    [...label.childNodes].filter(node => node !== label.control).map(node => node.textContent).join('').trim() === title)?.control;
  const field = label => [...(author?.querySelectorAll('input, textarea') ?? [])].find(element =>
    (element.getAttribute('aria-label') ?? [...element.labels].flatMap(node => [...node.childNodes])
      .filter(node => node !== element).map(node => node.textContent).join(' ')).trim() === label);
  const composer = [...document.querySelectorAll('textarea[aria-label="Message"]')].find(visible);
  const harness = main?.querySelector('.composer-harness [role="combobox"]');
  const sessionPicker = title => [...(main?.querySelectorAll('.composer-area label') ?? [])]
    .find(label => label.textContent.trim() === title)?.control;
  const transcript = main?.querySelector('[role="log"][aria-label="Transcript"]');
  const hasMessage = text => visible(transcript) && transcript.innerText.includes(text);
  const headingIs = title => [...(main?.querySelectorAll('h1, [role="heading"][aria-level="1"]') ?? [])]
    .some(element => visible(element) && name(element) === title);
  const ready = element => visible(element) && !element.disabled && element.getAttribute('aria-disabled') !== 'true';
  const tabFor = tile => document.querySelector(`[role="tab"][data-tile="${tile}"]`);
  const paneFor = tile => tabFor(tile)?.closest('[data-pane]');
  const paneIds = () => [...document.querySelectorAll('[data-pane]')].filter(visible).map(pane => pane.dataset.pane);
  const paneRect = tile => {
    const pane = paneFor(tile);
    if (!visible(pane)) return null;
    const {left, right, top, bottom, width, height} = pane.getBoundingClientRect();
    return {left, right, top, bottom, width, height};
  };
  const userTileFor = tile => (document.querySelector(`[data-detached-tile="${tile}"]`) ??
    document.querySelector(`[data-active-tile="${tile}"]`))?.querySelector('.tile-mount');
  const point = target => {
    if (!ready(target)) return null;
    target.scrollIntoView({block: 'nearest', inline: 'nearest', behavior: 'instant'});
    const rect = target.getBoundingClientRect();
    const x = Math.round(rect.left + rect.width / 2);
    const y = Math.round(rect.top + rect.height / 2);
    return target.contains(document.elementFromPoint(x, y)) ? {x, y} : null;
  };
  return action({author, button, commandPalette, composer, dialog, field, harness, hasMessage, headingIs, main, menu, name, nav,
    notes, notesCloseDialog, paneFor, paneIds, paneRect, point, projectDialog, ready, resetDialog, sessionPicker, settings, settingsField, tabFor, tileCatalog,
    transcript, userTileFor, visible}, ...args);
}

function evaluate(contents, action, ...args) {
  return contents.executeJavaScript(`(${inPage})(${action}, ${JSON.stringify(args)})`);
}

function expectPage(contents, description, action, ...args) {
  return waitFor(() => evaluate(contents, action, ...args), async () => {
    const text = await contents.executeJavaScript('document.body.innerText');
    return `Expected ${description}; renderer displayed:\n${text}`;
  });
}

function mouseClick(contents, point) {
  contents.sendInputEvent({type: 'mouseDown', button: 'left', clickCount: 1, ...point});
  contents.sendInputEvent({type: 'mouseUp', button: 'left', clickCount: 1, ...point});
}

async function clickButton(contents, title, scope) {
  const point = await expectPage(contents, `a clickable ${JSON.stringify(title)} button`, (page, label, region) => {
    const target = region === null ? document : (typeof region === 'string' ? page[region] :
      region.userTile ? page.userTileFor(region.userTile) : page.paneFor(region.pane)) ?? null;
    return page.point(page.button(label, target));
  }, title, scope ?? null);
  mouseClick(contents, point);
}

async function clickTab(contents, tile) {
  mouseClick(contents, await expectPage(contents, `a clickable ${tile} tab`,
    ({point, tabFor}, tile) => point(tabFor(tile)), tile));
}

function pressKey(contents, keyCode, modifiers = []) {
  contents.sendInputEvent({type: 'keyDown', keyCode, modifiers});
  // Electron sends keyDown as RawKeyDown; Blink's native button activation
  // also needs the Enter character event. Its text must be CR, not "Enter".
  if (keyCode === 'Enter') contents.sendInputEvent({type: 'char', keyCode: '\r', modifiers});
  contents.sendInputEvent({type: 'keyUp', keyCode, modifiers});
}

async function focusButtonByKeyboard(contents, title, scope) {
  await expectPage(contents, `the ${title} control`, (page, title, scope) =>
    page.ready(page.button(title, page[scope])), title, scope);
  const tabStops = await evaluate(contents, ({visible}) => [...document.querySelectorAll(
    'button, a[href], input, select, textarea, [tabindex]')].filter(visible).length + 2);
  for (let steps = 0; steps < tabStops; steps++) {
    const focused = await evaluate(contents, (page, title, scope) =>
      document.activeElement === page.button(title, page[scope]), title, scope);
    if (focused) return;
    pressKey(contents, 'Tab');
    // Native input is queued independently of the next renderer evaluation.
    await contents.executeJavaScript('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
  }
  assert.fail(`Could not reach ${title} with Tab`);
}

async function chooseByKeyboard(contents, title, scope = 'menu') {
  await focusButtonByKeyboard(contents, title, scope);
  pressKey(contents, 'Enter');
}

async function chooseFromPicker(contents, scope, query, label) {
  await expectPage(contents, `the open ${scope} with keyboard focus on its search field`, (page, scope) =>
    page.ready(page[scope]?.querySelector('input')) && document.activeElement === page[scope].querySelector('input'), scope);
  await contents.insertText(query);
  await expectPage(contents, `the filtered ${label} action`, (page, scope, label) =>
    page.ready(page.button(label, page[scope])), scope, label);
  pressKey(contents, 'Down');
  await expectPage(contents, `keyboard focus on ${label}`, (page, scope, label) =>
    document.activeElement === page.button(label, page[scope]), scope, label);
  pressKey(contents, 'Enter');
}

async function resizeBetween(contents, leading, trailing, delta) {
  const from = await expectPage(contents, `a divider between ${leading} and ${trailing}`,
    ({paneFor, point}, leading, trailing) => {
      const second = paneFor(trailing);
      if (!second) return null;
      let split = paneFor(leading)?.closest('[data-split]');
      while (split && !split.contains(second)) split = split.parentElement?.closest('[data-split]');
      if (!split) return null;
      const separator = [...split.querySelectorAll('[role="separator"]')]
        .find(element => element.closest('[data-split]') === split);
      return point(separator);
    }, leading, trailing);
  contents.sendInputEvent({type: 'mouseMove', ...from});
  contents.sendInputEvent({type: 'mouseDown', button: 'left', clickCount: 1, ...from});
  const to = {x: from.x + delta.x, y: from.y + delta.y};
  contents.sendInputEvent({type: 'mouseMove', modifiers: ['leftButtonDown'], ...to});
  contents.sendInputEvent({type: 'mouseUp', button: 'left', clickCount: 1, ...to});
}

async function typeMessage(contents, text) {
  await expectPage(contents, 'a focused, enabled Message composer',
    ({composer, ready}) => ready(composer) && document.activeElement === composer);
  await contents.insertText(text);
  await expectPage(contents, 'typed text in the composer', ({composer}, value) => composer.value === value, text);
}

async function selectSession(contents, entry, other, {compact = false, expected = entry.reply, title = entry.prompt} = {}) {
  if (compact) await clickButton(contents, 'Sessions', 'main');
  await expectPage(contents, `the ${title} sidebar entry`, ({button, dialog, nav, ready, visible}, title, compact) =>
    nav && (!compact || visible(dialog) && dialog.contains(nav)) && ready(button(title, nav)), title, compact);
  await clickButton(contents, title, 'nav');
  await expectPage(contents, `${title} shown with no messages from the other session`,
    ({button, composer, dialog, hasMessage, headingIs, nav, ready, visible}, title, prompt, expected, excluded, compact) =>
      headingIs(title) && hasMessage(prompt) && hasMessage(expected) && !hasMessage(excluded) &&
      ready(composer) && document.activeElement === composer &&
      (compact ? !visible(nav) && !visible(dialog) : nav && button(title, nav)?.getAttribute('aria-current') === 'true'),
    title, entry.prompt, expected, other.reply, compact);
}

async function viewport(window, width, height, compact) {
  window.setContentSize(width, height);
  await expectPage(window.webContents, `${width}×${height} workspace layout without overflow`,
    ({button, composer, main, nav, transcript, visible}, width, height, compact) => {
      if (innerWidth !== width || innerHeight !== height || document.documentElement.scrollWidth > width) return false;
      if (compact && document.documentElement.scrollHeight > height + 1) return false;
      if (!visible(composer) || !visible(transcript)) return false;
      if (compact ? !visible(button('Sessions', main)) : !visible(nav)) return false;
      const chat = transcript.getBoundingClientRect();
      const input = composer.getBoundingClientRect();
      return chat.width > 0 && chat.height > 0 && chat.left >= 0 && chat.right <= width && chat.bottom <= input.top + 1 &&
        input.left >= 0 && input.right <= width && input.bottom <= height &&
        (compact || nav.getBoundingClientRect().right <= chat.left + 1);
    }, width, height, compact);
}

async function screenshot(contents, variant, rect) {
  const target = process.env.OMGUI_SCREENSHOT;
  if (!target) return;
  const suffix = extname(target);
  const path = variant ? `${target.slice(0, target.length - suffix.length)}-${variant}${suffix || '.png'}` : target;
  const image = await contents.capturePage(rect);
  assert.ok(!image.isEmpty(), `Chromium returned no screenshot for ${path}`);
  await mkdir(dirname(path), {recursive: true});
  await writeFile(path, image.toPNG());
}

async function exerciseSidebar(window) {
  const contents = window.webContents;
  await once(contents, 'did-finish-load');
  assert.equal(contents.getURL(), renderer.href);
  window.setContentSize(1440, 900);
  window.focus();
  contents.focus();
  await waitFor(() => window.isFocused() && contents.isFocused(),
    () => 'The sidebar smoke window never received native input focus');

  // Load completion precedes the workbench's initial session and focus commit.
  await expectPage(contents, 'the loaded desktop workspace with keyboard focus',
    ({composer, nav, ready, tabFor, visible}) => innerWidth === 1440 && innerHeight === 900 &&
      document.hasFocus() && ready(nav?.querySelector('input[aria-label="Search sessions"]')) &&
      visible(tabFor('sidebar')) && !!nav?.querySelector('button[aria-current="true"]') &&
      visible(composer) && document.activeElement === composer);

  const afterPaint = () => evaluate(contents, () =>
    new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(() => resolve(true)))));
  const captureSidebar = async variant => {
    if (!process.env.OMGUI_SCREENSHOT) return;
    await afterPaint();
    await screenshot(contents, variant);
  };

  const activeSession = (title, focusComposer = false) => expectPage(contents, `the ${title} chat selected`,
    ({button, composer, headingIs, nav}, title, focusComposer) =>
      headingIs(title) && button(title, nav)?.getAttribute('aria-current') === 'true' &&
      (!focusComposer || document.hasFocus() && document.activeElement === composer), title, focusComposer);
  const searchFocused = (value, compact, selected = false) => expectPage(contents,
    selected ? 'the search shortcut to focus the field and select the entire query' : 'search focus with the original query',
    ({dialog, nav}, value, compact, selected) => {
      const search = nav?.querySelector('input[type="search"][aria-label="Search sessions"]');
      return search && document.hasFocus() && document.activeElement === search && (!compact || dialog?.contains(search)) &&
        search.value === value && (!selected || search.selectionStart === 0 && search.selectionEnd === value.length);
    }, value, compact, selected);
  const openSearch = (value, compact = false) => {
    pressKey(contents, 'F', ['control', 'shift']);
    // The shortcut focuses and selects on an animation frame. Focus alone
    // can already be true when repeating it from an empty-result search.
    return searchFocused(value, compact, true);
  };
  const tooltipShown = (title, beforeSelection) => expectPage(contents, `the full ${title} in a visible tooltip`,
    ({button, nav, visible}, title, beforeSelection) => {
      const tooltip = [...document.querySelectorAll('[role="tooltip"]:popover-open')]
        .find(tip => visible(tip) && tip.textContent.trim() === title);
      const stillUnselected = beforeSelection === 'session'
        ? button(title, nav)?.getAttribute('aria-current') !== 'true'
        : !document.querySelector('[aria-label="File preview"]');
      return !!tooltip && stillUnselected && Number(getComputedStyle(tooltip).opacity) > 0 &&
        !tooltip.getAnimations({subtree: true}).some(animation => animation.pending || animation.playState === 'running');
    }, title, beforeSelection);
  const parkPointer = async (title, scope) => {
    const corner = {x: 4, y: 4};
    contents.sendInputEvent({type: 'mouseMove', ...corner});
    await expectPage(contents, 'the pointer off the disclosure row', (page, title, scope, {x, y}) =>
      document.elementFromPoint(x, y)?.matches(':hover') && !page.button(title, page[scope])?.matches(':hover'),
    title, scope, corner);
  };
  const checkDisclosure = async (title, scope, kind) => {
    await parkPointer(title, scope);
    const hover = await expectPage(contents, `a reachable one-line ellipsis on the long ${kind} row`,
      async (page, title, scope) => {
        const row = page.button(title, page[scope]);
        if (!page.ready(row)) return null;
        const label = [...row.querySelectorAll('*')].findLast(label => {
          if (label.textContent.trim() !== title || label.clientWidth <= 0 || label.scrollWidth <= label.clientWidth) return false;
          const style = getComputedStyle(label);
          return style.textOverflow === 'ellipsis' && ['clip', 'hidden'].includes(style.overflowX) &&
            style.whiteSpace === 'nowrap';
        });
        const point = page.point(label);
        if (!point) return null;
        // Hit-test the clipped text itself, after layout/ResizeObserver delivery
        // and after any scrolling from bringing the label into view.
        await new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)));
        return label.clientWidth > 0 && label.scrollWidth > label.clientWidth &&
          label.contains(document.elementFromPoint(point.x, point.y)) && point;
      }, title, scope);
    contents.sendInputEvent({type: 'mouseMove', ...hover});
    await expectPage(contents, `pointer hover on the ${kind} row`, (page, title, scope, {x, y}) => {
      const hit = document.elementFromPoint(x, y);
      return page.button(title, page[scope])?.contains(hit) && hit.matches(':hover');
    }, title, scope, hover);
    await tooltipShown(title, kind);
    await captureSidebar(`sidebar-${kind}-hover`);
    await parkPointer(title, scope);
    await expectPage(contents, `the ${kind} tooltip to dismiss before keyboard focus`, (_page, title) =>
      ![...document.querySelectorAll('[role="tooltip"]:popover-open')].some(tip => tip.textContent.trim() === title), title);
    await focusButtonByKeyboard(contents, title, scope);
    await expectPage(contents, `visible keyboard focus on the ${kind} row`, (page, title, scope) => {
      const row = page.button(title, page[scope]);
      return document.hasFocus() && document.activeElement === row && row.matches(':focus-visible');
    }, title, scope);
    await tooltipShown(title, kind);
    await captureSidebar(`sidebar-${kind}-focus`);
  };

  // Start with the project chat selected so the long Recent is not activated
  // during the disclosure checks, regardless of the app's initial selection.
  await openSearch('');
  await contents.insertText('division');
  await searchFocused('division', false);
  await clickButton(contents, sidebarFirst, 'nav');
  await activeSession(sidebarFirst, true);
  await expectPage(contents, 'the long title in Recents without a status', ({button, nav}, title) => {
    const row = button(title, nav?.querySelector('[aria-label="Recents"]'));
    return !!row && !row.getAttribute('aria-description');
  }, sidebarRecent);
  await checkDisclosure(sidebarRecent, 'nav', 'session');

  // With the full-title tooltip open and a non-editable row focused, the
  // existing search shortcut must still reach the workbench.
  await openSearch('division');
  pressKey(contents, 'Tab', ['control']);
  await activeSession(sidebarRecent, true);
  await openSearch('division');
  pressKey(contents, '1', ['control']);
  await activeSession(sidebarFirst, true);
  await expectPage(contents, 'Ctrl+1 leaves both results and the query untouched', ({button, nav}, first, recent) =>
    nav?.querySelector('input[type="search"]')?.value === 'division' && !!button(first, nav) && !!button(recent, nav),
  sidebarFirst, sidebarRecent);
  await captureSidebar('sidebar-filtered');

  await openSearch('division');
  await contents.insertText('no matching sidebar fixture');
  await expectPage(contents, 'an empty session search', ({nav}) => nav?.innerText.includes('No matching sessions'));
  pressKey(contents, '1', ['control']);
  await afterPaint();
  await searchFocused('no matching sidebar fixture', false);
  await expectPage(contents, 'an empty search does not change the conversation', ({headingIs}, title) => headingIs(title), sidebarFirst);
  await openSearch('no matching sidebar fixture');
  await contents.insertText('division');
  await searchFocused('division', false);
  await clickButton(contents, sidebarRecent, 'nav');
  await activeSession(sidebarRecent);

  const actions = await expectPage(contents, 'the Recent row with its action controls', ({button, nav, point}, title) => {
    const toggle = button(`Session actions: ${title}`, nav);
    const disclosure = point(toggle);
    if (disclosure) return {disclosure, expanded: toggle.getAttribute('aria-expanded') === 'true'};
    const hover = point(button(title, nav));
    return hover && {hover};
  }, sidebarRecent);
  if (actions.hover) contents.sendInputEvent({type: 'mouseMove', ...actions.hover});
  else if (!actions.expanded) mouseClick(contents, actions.disclosure);
  await clickButton(contents, `Delete session: ${sidebarRecent}`, 'nav');
  const deletionOpen = () => expectPage(contents, 'the actual deletion dialog above the unchanged chat',
    ({headingIs, visible}, title) => headingIs(title) && visible(document.querySelector('dialog[open][aria-label="Delete session"]')),
  sidebarRecent);
  await deletionOpen();
  pressKey(contents, '1', ['control']);
  pressKey(contents, 'Tab', ['control']);
  pressKey(contents, 'F', ['control', 'shift']);
  await afterPaint();
  await deletionOpen();
  await clickButton(contents, 'Cancel');
  await expectPage(contents, 'the modal closes without changing the active session or the query',
    ({button, headingIs, nav}, title) => !document.querySelector('dialog[open][aria-label="Delete session"]') &&
      headingIs(title) && button(title, nav)?.getAttribute('aria-current') === 'true' &&
      nav?.querySelector('input[type="search"]')?.value === 'division', sidebarRecent);

  window.setContentSize(760, 800);
  await expectPage(contents, 'the compact Sessions button', ({button, main, visible}) =>
    innerWidth === 760 && visible(button('Sessions', main)));
  await openSearch('division', true);
  pressKey(contents, '1', ['control']);
  await expectPage(contents, 'compact Ctrl+1 selects the first filtered chat and closes Sessions',
    ({composer, dialog, headingIs}, title) => !dialog && headingIs(title) && document.activeElement === composer, sidebarFirst);
  await openSearch('division', true);
  await clickButton(contents, 'Close sessions', 'dialog');
  await expectPage(contents, 'the compact Sessions dialog to close', ({dialog}) => !dialog);
  window.setContentSize(1440, 900);
  await expectPage(contents, 'the restored desktop sidebar', ({button, dialog, nav, tabFor, visible}, title) =>
    innerWidth === 1440 && innerHeight === 900 && !dialog && visible(tabFor('sidebar')) && !!button(title, nav), sidebarFirst);
  await activeSession(sidebarFirst);

  await clickButton(contents, 'Add tile', {pane: 'chat'});
  await clickButton(contents, 'Files', 'menu');
  await expectPage(contents, 'the Files tile for the selected local project', ({menu, tabFor, visible}) =>
    !menu && tabFor('files')?.getAttribute('aria-selected') === 'true' &&
      visible(document.querySelector('[aria-label="Project files"]')));
  await checkDisclosure(sidebarFilename, undefined, 'file');
  pressKey(contents, 'Enter');
  await expectPage(contents, 'the long-named file opened only on Enter', ({visible}, text) => {
    const preview = document.querySelector('[aria-label="File preview"] pre');
    return visible(preview) && preview.textContent === text;
  }, sidebarFileText);

  // Independently cover the reported palette regression, without using the
  // palette to set up or reach any of the sidebar/Files behaviors above.
  await clickTab(contents, 'files');
  await expectPage(contents, 'keyboard focus on the Files tab before opening the palette', ({tabFor}) =>
    document.activeElement === tabFor('files'));
  pressKey(contents, 'K', ['control']);
  await expectPage(contents, 'Ctrl+K opens the palette from a non-editable tab', ({commandPalette}) =>
    !!commandPalette?.contains(document.activeElement));
  pressKey(contents, 'K', ['control']);
  await expectPage(contents, 'Ctrl+K closes its own command palette', ({commandPalette}) => !commandPalette);
}

async function exercisePaneSplitMenu(window, BrowserWindow) {
  const contents = window.webContents;
  await once(contents, 'did-finish-load');
  assert.equal(contents.getURL(), renderer.href);
  window.focus();
  contents.focus();
  window.setContentSize(1280, 800);

  const initial = await expectPage(contents, 'the Chat pane in the empty workspace', ({paneFor, paneIds, tabFor, visible}) => {
    const chat = tabFor('chat');
    return innerWidth === 1280 && innerHeight === 800 && visible(chat) && chat.getAttribute('aria-selected') === 'true' &&
      {chat: paneFor('chat').dataset.pane, panes: paneIds()};
  });
  await expectPage(contents, 'tile actions clear of the native Linux window controls', () => {
    const overlay = navigator.windowControlsOverlay;
    if (!overlay?.visible) return false;
    const safe = overlay.getTitlebarAreaRect();
    return [...document.querySelectorAll('.tile-bar')].every(bar => {
      const rect = bar.getBoundingClientRect();
      return rect.top === 0 && rect.left >= safe.left && rect.right <= safe.right && rect.bottom >= safe.bottom;
    });
  });
  window.setContentSize(360, 600);
  await expectPage(contents, 'compact navigation clear of the window buttons at minimum width', ({button, visible}) => {
    const safe = navigator.windowControlsOverlay.getTitlebarAreaRect();
    return innerWidth === 360 && ['Sessions', 'Manage tiles'].every(label => {
      const control = button(label);
      if (!visible(control)) return false;
      const rect = control.getBoundingClientRect();
      return rect.left >= safe.left && rect.right <= safe.right && rect.top < safe.bottom;
    });
  });
  window.setContentSize(1280, 800);
  await expectPage(contents, 'Chat tab after leaving compact mode', ({tabFor, visible}) => visible(tabFor('chat')));
  const expectChoice = (pane, title, added) => expectPage(contents, `the ${title} choice in the open ${pane} split menu`,
    ({button, menu, paneFor, paneIds, ready, visible}, pane, title, count) =>
      visible(menu) && menu.closest('[data-pane]') === paneFor(pane) && ready(button(title, menu)) && paneIds().length === count,
    pane, title, initial.panes.length + added);
  const expectNeighbor = (pane, paneId, tile, side, added) => expectPage(contents, `a new ${tile} pane ${side} of ${pane}`,
    ({menu, paneFor, paneIds, paneRect, tabFor}, pane, paneId, tile, side, count) => {
      const source = paneRect(pane);
      const neighbor = paneRect(tile);
      const id = paneFor(tile)?.dataset.pane;
      if (menu || paneIds().length !== count || paneFor(pane)?.dataset.pane !== paneId || !id || id === paneId ||
          !source || !neighbor?.width || !neighbor.height || tabFor(tile).getAttribute('aria-selected') !== 'true') return null;
      const aligned = (a, b) => Math.abs(a - b) <= 1;
      const placed = side === 'right'
        ? source.right <= neighbor.left + 1 && aligned(source.top, neighbor.top) && aligned(source.bottom, neighbor.bottom)
        : source.bottom <= neighbor.top + 1 && aligned(source.left, neighbor.left) && aligned(source.right, neighbor.right);
      return placed && id;
    }, pane, paneId, tile, side, initial.panes.length + added);

  await clickButton(contents, 'Add tile', {pane: 'chat'});
  const labels = await expectPage(contents, 'the opened Chat Plus menu', ({menu, paneFor, visible}) =>
    visible(menu) && menu.closest('[data-pane]') === paneFor('chat') && menu.innerText.split('\n').map(line => line.trim()));
  const [right, down, catalog] = ['Split right', 'Split down', 'Add tile'].map(label => labels.indexOf(label));
  assert.ok(right >= 0 && right < down && down < catalog, `Expected Split right, Split down, then Add tile; got ${labels.join(', ')}`);
  // OMGUI_SCREENSHOT=workbench.png writes workbench-pane-split-menu.png
  // here and workbench-pane-split-layout.png after all three splits.
  await screenshot(contents, 'pane-split-menu');
  await clickButton(contents, 'Decisions', 'menu');
  await expectPage(contents, 'Decisions selected as a second Chat pane tab with no extra pane',
    ({menu, paneFor, paneIds, tabFor, visible}, {chat, panes}) => {
      const decisions = tabFor('decisions');
      const ids = paneIds();
      return !menu && visible(decisions) && decisions.getAttribute('aria-selected') === 'true' &&
        tabFor('chat')?.getAttribute('aria-selected') === 'false' && paneFor('chat')?.dataset.pane === chat &&
        paneFor('decisions')?.dataset.pane === chat && ids.length === panes.length && ids.every((id, index) => id === panes[index]);
    }, initial);
  await clickTab(contents, 'chat');

  await clickButton(contents, 'Add tile', {pane: 'chat'});
  await clickButton(contents, 'Split right', 'menu');
  await expectChoice('chat', 'Composer', 0);
  await clickButton(contents, 'Composer', 'menu');
  const composerPane = await expectNeighbor('chat', initial.chat, 'composer', 'right', 1);

  await clickButton(contents, 'Add tile', {pane: 'chat'});
  await clickButton(contents, 'Split down', 'menu');
  await expectChoice('chat', 'Notes', 1);
  await chooseByKeyboard(contents, 'Notes');
  await expectNeighbor('chat', initial.chat, 'notes', 'below', 2);

  await clickButton(contents, 'Arrange layout', {pane: 'composer'});
  await clickButton(contents, 'Split vertically', 'menu');
  await expectChoice('composer', 'Decisions', 2);
  await clickButton(contents, 'Decisions', 'menu');
  await expectNeighbor('composer', composerPane, 'decisions', 'below', 3);
  // Starting at the Chat tab (rather than its composer) makes this a
  // shortcut invocation instead of an editor operation.
  await clickTab(contents, 'chat');
  pressKey(contents, 'K', ['control']);
  await expectPage(contents, 'the command palette in the main window', ({commandPalette}) =>
    commandPalette?.querySelector('input') === document.activeElement);
  pressKey(contents, 'K', ['control']);
  await expectPage(contents, 'the palette closed and focus back on Chat', ({commandPalette, tabFor}) =>
    !commandPalette && document.activeElement === tabFor('chat'));
  pressKey(contents, 'K', ['control']);
  await chooseFromPicker(contents, 'commandPalette', 'keyboard shortcuts', 'Keyboard shortcuts');
  await expectPage(contents, 'the working Keyboard shortcuts command', ({commandPalette, visible}) =>
    !commandPalette && visible(document.querySelector('dialog[open][aria-label="Keyboard shortcuts"]')));
  await clickButton(contents, 'Close');
  await clickTab(contents, 'chat');
  pressKey(contents, 'P', ['control', 'shift']);
  await chooseFromPicker(contents, 'tileCatalog', 'files', 'Files');
  await expectPage(contents, 'Files added to the focused Chat pane', ({paneFor, tabFor}) =>
    paneFor('files') === paneFor('chat') && tabFor('files')?.getAttribute('aria-selected') === 'true');
  await clickButton(contents, 'Close Files', {pane: 'chat'});

  await clickButton(contents, 'Open in a window', {pane: 'composer'});
  const detached = await waitFor(() => BrowserWindow.getAllWindows().find(candidate => candidate !== window),
    () => 'Composer did not open in a native Electron window');
  const child = detached.webContents;
  detached.focus();
  child.focus();
  assert.equal(await child.executeJavaScript('navigator.windowControlsOverlay?.visible ?? false'), false,
    'detached tiles retain their native title bar');
  await focusButtonByKeyboard(child, 'Return to workspace');
  pressKey(child, 'K', ['control']);
  await chooseFromPicker(child, 'commandPalette', 'open tile catalog', 'Open tile catalog');
  await expectPage(child, 'the Tile catalog opened by the command from the detached window', ({tileCatalog, commandPalette}) =>
    !commandPalette && tileCatalog?.querySelector('input') === document.activeElement);
  pressKey(child, 'Escape');
  await expectPage(child, 'focus returned inside the detached window', ({button, tileCatalog}) =>
    !tileCatalog && document.activeElement === button('Return to workspace'));

  // Move the main window's focus to a different pane before invoking the
  // detached shortcut; it should still target the detached tile's own pane.
  window.focus();
  contents.focus();
  await clickTab(contents, 'chat');
  detached.focus();
  child.focus();
  await focusButtonByKeyboard(child, 'Return to workspace');
  pressKey(child, 'P', ['control', 'shift']);
  await chooseFromPicker(child, 'tileCatalog', 'files', 'Files');
  await expectPage(contents, 'the detached catalog added Files to Composer’s pane', ({paneFor, tabFor}) =>
    paneFor('files') === paneFor('composer') && tabFor('files')?.getAttribute('aria-selected') === 'true');
  await clickButton(contents, 'Close Files', {pane: 'composer'});
  detached.focus();
  child.focus();
  await chooseByKeyboard(child, 'Return to workspace', null);
  await waitFor(() => detached.isDestroyed(), () => 'Composer did not return to the workspace');
  window.focus();
  contents.focus();
  await clickTab(contents, 'decisions');
  await screenshot(contents, 'pane-split-layout');
  for (const [title, tile, action] of [
    ['Models', 'screen.models', 'Model settings'],
    ['Agent Definitions', 'screen.agents', 'Choose project folder…'],
    ['Workflows', 'screen.workflows', 'Retry'],
  ]) {
    await clickTab(contents, 'chat');
    pressKey(contents, 'P', ['control', 'shift']);
    await chooseFromPicker(contents, 'tileCatalog', title.toLowerCase(), title);
    await expectPage(contents, `the ${title} screen opened from the tile catalog`, ({button, tabFor, visible}, tile, title, action) =>
      tabFor(tile)?.getAttribute('aria-selected') === 'true' &&
      visible(document.querySelector(`[role="region"][aria-label="${title}"]`)) &&
      !!button(action, document.querySelector(`[role="region"][aria-label="${title}"]`)),
    tile, title, action);
  }
  await clickTab(contents, 'screen.models');
  mouseClick(contents, await expectPage(contents, 'the Models catalog search', ({point}) =>
    point(document.querySelector('[aria-label="Models"] input[type="search"]'))));
  await contents.insertText('retain-search');
  await clickTab(contents, 'chat');
  await clickTab(contents, 'screen.models');
  await expectPage(contents, 'the Models draft survives switching tabs', () =>
    document.querySelector('[aria-label="Models"] input[type="search"]')?.value === 'retain-search');
  await clickTab(contents, 'screen.workflows');
  await screenshot(contents, 'domain-screens');
  const loaded = once(contents, 'did-finish-load');
  contents.reload();
  await loaded;
  await expectPage(contents, 'Models, Agent Definitions, and Workflows persist across reload', ({tabFor, visible}) =>
    ['screen.models', 'screen.agents', 'screen.workflows'].every(tile => visible(tabFor(tile))) &&
    tabFor('screen.workflows')?.getAttribute('aria-selected') === 'true');
  await clickTab(contents, 'screen.models');
  await clickButton(contents, 'Open in a window', {pane: 'screen.models'});
  const modelsWindow = await waitFor(() => BrowserWindow.getAllWindows().find(candidate => candidate !== window),
    () => 'Models did not open in a detached window');
  await expectPage(modelsWindow.webContents, 'the Models screen in its detached window', ({button, visible}) =>
    visible(document.querySelector('[role="region"][aria-label="Models"]')) && !!button('Model settings'));
  await chooseByKeyboard(modelsWindow.webContents, 'Return to workspace', null);
  await waitFor(() => modelsWindow.isDestroyed(), () => 'Models did not return to the workspace');
}

function resetReplayGeometry({nav, paneRect, visible}, customized) {
  const workbench = document.querySelector('.tile-workbench[data-compact="false"]');
  if (!workbench || innerWidth !== 1280 || innerHeight !== 800 || !visible(nav)) return null;
  const panes = [...workbench.querySelectorAll('[data-pane]')].filter(visible).map(pane => ({
    tabs: [...pane.querySelectorAll('.tile-bar [role="tab"]')].map(tab => [
      tab.dataset.tile, tab.getAttribute('aria-selected') === 'true',
    ]),
    bounds: paneRect(pane.dataset.activeTile),
  }));
  const tabs = [[['sidebar', true]], [['chat', true]]];
  if (customized) tabs.push([['decisions', true], ['composer', false]]);
  if (JSON.stringify(panes.map(pane => pane.tabs)) !== JSON.stringify(tabs)) return null;

  const [sidebar, chat, bottom] = panes;
  if (sidebar.bounds.right > chat.bounds.left + 1) return null;
  if (customized && (chat.bounds.bottom > bottom.bounds.top + 1 ||
      Math.abs(chat.bounds.left - bottom.bounds.left) > 1 ||
      !visible(document.querySelector('[aria-label="Pending decisions"]')))) return null;
  return panes;
}

async function readyWorkbench(window) {
  const contents = window.webContents;
  await once(contents, 'did-finish-load');
  assert.equal(contents.getURL(), renderer.href);
  window.setContentSize(1280, 800);
  window.focus();
  contents.focus();
  // Chromium can report the resized DOM before the native title bar's hit regions settle.
  await expectPage(contents, 'a focused workbench with the Chat toolbar inside the content area', ({visible, tabFor}) => {
    const tab = tabFor('chat');
    if (!document.hasFocus() || innerWidth !== 1280 || innerHeight !== 800 || !visible(tab)) return false;
    const overlay = navigator.windowControlsOverlay;
    return !overlay?.visible || tab.closest('.tile-bar').getBoundingClientRect().right <= overlay.getTitlebarAreaRect().right;
  });
  await contents.executeJavaScript('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
  return contents;
}

async function exerciseLayoutTemplates(window) {
  const contents = await readyWorkbench(window);
  const arrange = async (pane, action) => {
    await clickButton(contents, 'Arrange layout', {pane});
    await clickButton(contents, action, 'menu');
  };
  const development = () => expectPage(contents, 'Files beside Chat above Terminal at the original proportions',
    ({paneIds, paneRect}) => {
      if (document.querySelector('dialog[aria-label="Layout templates"]')) return false;
      const files = paneRect('files'), chat = paneRect('chat'), terminal = paneRect('terminal');
      return paneIds().length === 3 && files && chat && terminal && files.right <= chat.left &&
        terminal.left === chat.left && chat.bottom <= terminal.top && Math.abs(files.width / innerWidth - .25) < .01 &&
        Math.abs(chat.height / files.height - 2 / 3) < .01 && files.width;
    });

  const template = name => expectPage(contents, `the ${name} preview`, ({point}, name) => {
    const cards = document.querySelectorAll('dialog[open][aria-label="Layout templates"] .astryx-clickable-card');
    return point([...cards].find(card => card.innerText.includes(name)));
  }, name);
  await arrange('chat', 'Layout templates');
  await expectPage(contents, 'three labeled layout previews', ({visible}) => {
    const previews = document.querySelectorAll('dialog[open][aria-label="Layout templates"] [role="img"][aria-label]');
    return previews.length === 3 && [...previews].every(visible);
  });
  if (process.env.OMGUI_SCREENSHOT) {
    await evaluate(contents, async () => {
      const dialog = document.querySelector('dialog[open][aria-label="Layout templates"]');
      await Promise.all(dialog.getAnimations({subtree: true}).map(animation => animation.finished));
      await new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)));
    });
    await screenshot(contents, 'templates');
  }
  mouseClick(contents, await template('Development'));
  const width = await development();
  if (process.env.OMGUI_SCREENSHOT) {
    await contents.executeJavaScript('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
    await screenshot(contents, 'development');
  }
  await resizeBetween(contents, 'files', 'chat', {x: 80, y: 0});
  await expectPage(contents, 'a resized Files pane', ({paneRect}, width) => paneRect('files').width > width + 50, width);
  await arrange('terminal', 'Replace tile');
  await clickButton(contents, 'Notes', 'menu');
  await arrange('notes', 'Move tile here');
  await clickButton(contents, 'Chat', 'menu');
  const customized = () => expectPage(contents, 'the edited two-pane layout', ({paneIds, paneFor, paneRect}, width) =>
    paneIds().length === 2 && paneRect('files')?.width > width + 50 && paneFor('chat') === paneFor('notes') &&
    paneFor('chat') && !paneFor('terminal'), width);
  await customized();
  await arrange('chat', 'Layout templates');
  mouseClick(contents, await template('Development'));
  await development();

  await clickTab(contents, 'chat');
  await expectPage(contents, 'keyboard focus on Chat after applying the template', ({tabFor}) =>
    document.activeElement === tabFor('chat'));
  pressKey(contents, 'K', ['control']);
  await chooseFromPicker(contents, 'commandPalette', 'layout templates', 'Layout templates');
  mouseClick(contents, await template('Code review'));
  await expectPage(contents, 'Chat on the left third and Diff on the right', ({paneIds, paneRect}) => {
    const chat = paneRect('chat'), diff = paneRect('diff');
    return paneIds().length === 2 && chat && diff && chat.right <= diff.left && Math.abs(chat.width / innerWidth - 1 / 3) < .01;
  });
  await arrange('chat', 'Layout templates');
  mouseClick(contents, await template('Blank'));
  await clickButton(contents, 'Choose a tile');
  await chooseFromPicker(contents, 'tileCatalog', 'profiles', 'Profiles');
  await expectPage(contents, 'Profiles replacing the blank pane', ({paneIds, paneFor, button}) =>
    paneIds().length === 1 && !paneFor('blank') && button('Layout templates', paneFor('profiles')) !== undefined);
  await clickButton(contents, 'Layout templates', {pane: 'profiles'});
  await template('Development');
  pressKey(contents, 'Escape');
  mouseClick(contents, await expectPage(contents, 'Switch back to the original Development profile', ({button, point}) => {
    let row = [...document.querySelectorAll('section[aria-label="Profiles"] *')].find(node => node.textContent === 'development');
    while (row && !button('Switch', row)) row = row.parentElement;
    return row && point(button('Switch', row));
  }));
  await customized();
  console.log('Layout templates passed: previews, geometry, edits, reuse, blank start and return to a saved profile');
}

async function exerciseWorkbenchReset(window, phase) {
  const contents = await readyWorkbench(window);
  const checkpoint = join(process.env.OMGUI_SMOKE_ROOT, 'workbench-reset-smoke.json');
  const geometry = (description, customized) => expectPage(contents, description, resetReplayGeometry, customized);
  const defaults = () => geometry('the default Sidebar and Chat panes', false);
  const custom = () => geometry('the resized workspace with Decisions selected above its Composer content tab', true);

  if (phase === 'arrange') {
    const initial = await defaults();
    for (const tile of ['Notes', 'Composer']) {
      await clickButton(contents, 'Add tile', {pane: 'chat'});
      await clickButton(contents, tile, 'menu');
    }
    await clickButton(contents, 'Arrange layout', {pane: 'chat'});
    await clickButton(contents, 'Split vertically', 'menu');
    await clickButton(contents, 'Decisions', 'menu');
    const before = await expectPage(contents, 'a Decisions pane below Chat', ({paneRect}) => {
      const chat = paneRect('chat');
      const decisions = paneRect('decisions');
      return chat && decisions && chat.bottom <= decisions.top + 1 && chat.height;
    });
    await resizeBetween(contents, 'chat', 'decisions', {x: 0, y: 56});
    await clickButton(contents, 'Arrange layout', {pane: 'decisions'});
    await chooseByKeyboard(contents, 'Move tile here');
    await chooseByKeyboard(contents, 'Composer');
    await clickButton(contents, 'Close Notes', {pane: 'chat'});
    await clickTab(contents, 'decisions');
    const customized = await custom();
    assert.ok(customized[1].bounds.height > before + 30, 'The customized layout must retain the dragged divider');
    await screenshot(contents, 'reset-custom');
    await writeFile(checkpoint, JSON.stringify({initial, customized}));
    return;
  }

  const {initial, customized} = JSON.parse(await readFile(checkpoint, 'utf8'));
  if (phase === 'relaunch') {
    assert.deepEqual(await defaults(), initial, 'Relaunch after confirmation must show the original default geometry');
    await screenshot(contents, 'reset-default');
    return;
  }

  assert.deepEqual(await custom(), customized, `Relaunch before ${phase} must restore the exact customized arrangement`);
  const expectDialog = () => expectPage(contents, 'the Reset layout? dialog with initial focus on Cancel',
    ({button, menu, ready, resetDialog, visible}) => !menu && visible(resetDialog) &&
      ready(button('Reset layout', resetDialog)) && document.activeElement === button('Cancel', resetDialog));
  const openReset = async () => {
    await clickButton(contents, 'Arrange layout', {pane: 'decisions'});
    await clickButton(contents, 'Reset layout', 'menu');
    await expectDialog();
  };
  const expectDismissal = () => expectPage(contents, 'the confirmation dismissed',
    ({resetDialog, visible}) => !visible(resetDialog));
  const expectArrangeFocus = () => expectPage(contents, 'focus returned to the Decisions Arrange button',
    ({button, paneFor}) => document.activeElement === button('Arrange layout', paneFor('decisions')));
  await openReset();
  if (phase === 'cancel') {
    if (process.env.OMGUI_SCREENSHOT) {
      await evaluate(contents, async ({resetDialog}) => {
        await Promise.all(resetDialog.getAnimations().map(animation => animation.finished));
        await new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)));
      });
      await screenshot(contents, 'reset-dialog');
    }
    await clickButton(contents, 'Cancel', 'resetDialog');
    await expectDismissal();
    await expectArrangeFocus();
    assert.deepEqual(await custom(), customized, 'Cancel must preserve the panes, tabs, selection and divider');

    await openReset();
    pressKey(contents, 'B', ['control']); // Sidebar shortcut must not rearrange the background.
    await expectDialog();
    pressKey(contents, 'Escape');
    await expectDismissal();
    await expectArrangeFocus();
    assert.deepEqual(await custom(), customized, 'Escape must preserve the panes, tabs, selection and divider');
  } else {
    assert.equal(phase, 'confirm');
    await clickButton(contents, 'Reset layout', 'resetDialog');
    await expectDismissal();
    await expectPage(contents, 'focus on the default Chat tab after confirmation', ({tabFor}) =>
      document.activeElement === tabFor('chat') && !!tabFor('chat')?.closest('[data-focused="true"]'));
    assert.deepEqual(await defaults(), initial, 'Explicit confirmation must restore the original default geometry');
  }
}

function lockedGeometry({paneFor, paneRect}) {
  const sidebar = paneRect('sidebar');
  const chat = paneRect('chat');
  const composer = paneRect('composer');
  if (!document.querySelector('.tile-workbench[data-locked="true"]') ||
      !sidebar || !chat || !composer || paneFor('decisions') !== paneFor('chat')) return null;
  const tabs = [...paneFor('chat').querySelectorAll('[role="tab"]')]
    .map(tab => [tab.dataset.tile, tab.getAttribute('aria-selected')]);
  return {sidebar, chat, composer, tabs};
}

async function exerciseProjectToolKeys(window, consent) {
  const contents = window.webContents;
  const project = join(process.env.OMGUI_SMOKE_ROOT, 'orchard');
  const filename = 'keyboard.txt';
  const fixture = 'This project file was opened from the keyboard.\n';
  await writeFile(join(project, filename), fixture);
  assert.match(await evaluate(contents, ({nav}) => nav?.innerText ?? ''), /Orchard/,
    'The selected session must retain its registered project before opening Files');
  const openTile = async (title, tile) => {
    await clickTab(contents, 'chat');
    pressKey(contents, 'K', ['control']);
    await chooseFromPicker(contents, 'commandPalette', `open ${title} tile`, `Open ${title} tile`);
    await expectPage(contents, `the ${title} tab selected with keyboard focus`, ({tabFor}, tile) =>
      document.activeElement === tabFor(tile) && tabFor(tile)?.getAttribute('aria-selected') === 'true', tile);
  };
  await openTile('Files', 'files');
  await focusButtonByKeyboard(contents, filename);
  pressKey(contents, 'Enter');
  await expectPage(contents, 'the visible file contents after Enter', ({visible}, fixture) => {
    const preview = document.querySelector('[aria-label="File preview"] pre');
    return visible(preview) && preview.textContent === fixture;
  }, fixture);
  await clickButton(contents, 'Close Files', {pane: 'chat'});

  await openTile('Terminal', 'terminal');
  const promptIndex = consent.arm();
  await focusButtonByKeyboard(contents, 'Start terminal');
  pressKey(contents, 'Enter');
  const prompt = await waitFor(() => consent.prompts[promptIndex], () => 'Enter on Start terminal did not request consent');
  assert.equal(prompt.options.title, 'Start a local shell?');
  prompt.respond(1);
  await expectPage(contents, 'a running terminal with an editable Command field', ({ready}) =>
    ready(document.querySelector('[aria-label^="Terminal for "] textarea')));
  await contents.executeJavaScript('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
  const focused = await evaluate(contents, () => ({
    active: document.activeElement?.outerHTML ?? '',
    command: document.querySelector('[aria-label^="Terminal for "] textarea')?.outerHTML ?? '',
  }));
  assert.equal(focused.active, focused.command, `Starting the shell with Enter must focus Command: ${JSON.stringify(focused)}`);
  await contents.insertText('pwd');
  pressKey(contents, 'Enter');
  await expectPage(contents, 'pwd output in the terminal, not the chat draft', ({visible}, project) => {
    const output = document.querySelector('[aria-label="Terminal output"]');
    return visible(output) && output.textContent.split('\n').includes(project);
  }, project);
  await clickButton(contents, 'Close Terminal', {pane: 'chat'});
}

async function exerciseTiling(window, BrowserWindow) {
  const contents = window.webContents;
  const reply = approvalTurn.remainder.trim();
  const draft = 'An unsent orchard draft across pane changes';
  const expectWork = () => expectPage(contents, 'the orchard chat and retained draft',
    ({composer, hasMessage, headingIs}, title, reply, draft) => headingIs(title) && hasMessage(reply) &&
      composer?.value === draft, orchard.prompt, reply, draft);
  const expectDecisions = () => expectPage(contents, 'a selected Decisions tab with its own content instead of chat',
    ({tabFor, transcript, visible}) => tabFor('decisions')?.getAttribute('aria-selected') === 'true' &&
      visible(document.querySelector('[aria-label="Pending decisions"]')) && !visible(transcript));
  const split = async (pane, direction, tileName) => {
    await clickButton(contents, 'Arrange layout', {pane});
    await clickButton(contents, `Split ${direction}`, 'menu');
    await clickButton(contents, tileName, 'menu');
  };

  mouseClick(contents, await expectPage(contents, 'the clickable Message composer', ({composer, point}) => point(composer)));
  await typeMessage(contents, draft);
  await clickButton(contents, 'Add tile', {pane: 'chat'});
  await clickButton(contents, 'Decisions', 'menu');
  await expectDecisions();
  await clickTab(contents, 'chat');
  await expectWork();

  await split('chat', 'vertically', 'Composer');
  await expectPage(contents, 'the composer in a new pane below chat', ({paneRect}) => {
    const chat = paneRect('chat');
    const composer = paneRect('composer');
    return chat && composer && chat.bottom <= composer.top + 1 && Math.abs(chat.left - composer.left) <= 1;
  });
  await split('composer', 'horizontally', 'Decisions');
  const widthBefore = await expectPage(contents, 'two lower panes nested below chat and beside Sessions', ({paneRect}) => {
    const sidebar = paneRect('sidebar');
    const chat = paneRect('chat');
    const composer = paneRect('composer');
    const decisions = paneRect('decisions');
    return sidebar && chat && composer && decisions && sidebar.right <= chat.left + 1 &&
      chat.bottom <= composer.top + 1 && Math.abs(composer.top - decisions.top) <= 1 &&
      composer.right <= decisions.left + 1 && composer.width;
  });
  await resizeBetween(contents, 'composer', 'decisions', {x: 64, y: 0});
  await expectPage(contents, 'a wider Composer pane after dragging its divider',
    ({paneRect}, width) => paneRect('composer')?.width > width + 30, widthBefore);

  await clickButton(contents, 'Maximize pane', {pane: 'composer'});
  await expectPage(contents, 'Composer maximized with its draft and the other panes hidden',
    ({composer, paneRect}, draft) => composer?.value === draft && paneRect('composer')?.width > innerWidth * 0.9 &&
      !paneRect('chat') && !paneRect('sidebar') && !paneRect('decisions'), draft);
  await clickButton(contents, 'Restore pane', {pane: 'composer'});
  await expectWork();

  await clickButton(contents, 'Open in a window', {pane: 'composer'});
  const detached = await waitFor(() => BrowserWindow.getAllWindows().find(candidate => candidate !== window),
    () => 'Composer did not open in a native Electron window');
  await expectPage(detached.webContents, 'the same draft in the detached Composer',
    ({composer, visible}, draft) => visible(document.querySelector('[data-detached-tile="composer"]')) &&
      composer?.value === draft, draft);
  assert.deepEqual(await detached.webContents.executeJavaScript(`({
    ownBridge: Object.hasOwn(window, 'omgui'),
    bridge: typeof window.omgui,
    require: typeof window.require,
    process: typeof window.process,
    noOpener: window.opener === null,
  })`), {ownBridge: false, bridge: 'undefined', require: 'undefined', process: 'undefined', noOpener: true},
    'The detached document must not receive the trusted renderer bridge, Node globals, or an opener');
  await expectPage(contents, 'chat and a dock placeholder without a duplicate Composer',
    ({button, composer, hasMessage, paneFor, ready}, reply) => !composer && hasMessage(reply) &&
      ready(button('Show window', paneFor('composer') ?? null)), reply);
  await exerciseTheme(window, detached, appData(), draft, {clickButton, expectPage, mouseClick, pressKey, screenshot});
  detached.focus();
  detached.webContents.focus();
  await clickButton(detached.webContents, 'Return to workspace');
  await waitFor(() => detached.isDestroyed(), () => 'Returning Composer did not close its native window');
  window.focus();
  contents.focus();
  await expectWork();

  await viewport(window, 620, 740, true);
  await selectSession(contents, station, orchard, {compact: true});
  await selectSession(contents, orchard, station, {compact: true, expected: reply});
  await viewport(window, 620, 740, true);
  await expectWork();
  await screenshot(contents, 'compact');
  await viewport(window, 1280, 800, false);
  await expectWork();
  await screenshot(contents);

  await clickButton(contents, 'Arrange layout', {pane: 'chat'});
  await chooseByKeyboard(contents, 'Move tile here');
  await chooseByKeyboard(contents, 'Decisions');
  await expectPage(contents, 'Decisions moved into the Chat stack and no longer has its own pane',
    ({paneFor, paneRect}) => paneFor('chat') && paneFor('chat') === paneFor('decisions') &&
      Math.abs(paneRect('composer')?.right - paneRect('chat')?.right) <= 1);
  await clickTab(contents, 'chat');
  const heightBefore = await expectPage(contents, 'the height of chat above the Composer pane',
    ({paneRect}) => paneRect('composer') && paneRect('chat')?.height);
  await clickButton(contents, 'Close Composer', {pane: 'composer'});
  await expectPage(contents, 'closing Composer collapsed the empty pane and made Chat taller',
    ({composer, paneRect, tabFor}, height, draft) => !tabFor('composer') &&
      paneRect('chat')?.height > height + 30 && composer?.value === draft, heightBefore, draft);

  await split('chat', 'vertically', 'Composer');
  const beforeResize = await expectPage(contents, 'the new horizontal divider below chat',
    ({paneRect}) => paneRect('composer') && paneRect('chat')?.height);
  await resizeBetween(contents, 'chat', 'composer', {x: 0, y: 56});
  await expectPage(contents, 'a taller Chat after dragging the horizontal divider',
    ({paneRect}, height) => paneRect('chat')?.height > height + 30, beforeResize);
  await clickButton(contents, 'Arrange layout', {pane: 'chat'});
  await clickButton(contents, 'Lock layout', 'menu');
  await expectPage(contents, 'locked panes without add, close, detach, maximize, or resize controls', ({button, visible}) =>
    document.querySelector('.tile-workbench[data-locked="true"]') &&
      !button('Add tile') && !button('Close Composer') && !button('Open in a window') && !button('Maximize pane') &&
      ![...document.querySelectorAll('[role="separator"]')].some(element => visible(element) && element.tabIndex >= 0));

  const expectSavedTab = active => waitFor(async () => {
    const raw = await readFile(join(appData(), 'electron-layout.json'), 'utf8').catch(error => {
      if (error.code === 'ENOENT') return null;
      throw error;
    });
    const layout = raw && JSON.parse(raw);
    return layout?.locked && layout.root.second?.second?.tabs?.includes('composer') &&
      layout.root.second?.first?.active === active && layout.root.second.first.tabs.includes('decisions');
  }, () => `The host did not persist ${active} as the active tab in the locked layout`);

  await clickTab(contents, 'decisions');
  await expectDecisions();
  // Observe both writes so reload cannot race the final change in selection.
  await expectSavedTab('decisions');
  await clickTab(contents, 'chat');
  await expectWork();
  const geometry = await expectPage(contents, 'a locked rearranged layout with a Chat/Decisions stack', lockedGeometry);
  assert.deepEqual(geometry.tabs, [['chat', 'true'], ['decisions', 'false']]);
  await expectSavedTab('chat');
  const loaded = once(contents, 'did-finish-load');
  contents.reload();
  await loaded;
  assert.equal(contents.getURL(), renderer.href);
  const restored = await expectPage(contents, 'the persisted pane layout after renderer reload', lockedGeometry);
  assert.deepEqual(restored, geometry, 'Reload must restore the tab stack, its selection and the resized split bounds');
  await selectSession(contents, orchard, station, {expected: reply});
  await clickButton(contents, 'Arrange layout', {pane: 'chat'});
  await clickButton(contents, 'Unlock layout', 'menu');
  await expectPage(contents, 'unlocked edit controls restored', ({button, ready}) => ready(button('Add tile')));
}

function workspaceFocusGeometry({hasMessage, paneFor, paneRect, visible}, replies) {
  const lower = paneFor('decisions');
  if (!lower || lower !== paneFor('composer') || !visible(lower.querySelector('[aria-label="Pending decisions"]')) ||
      !replies.some(hasMessage)) return null;
  const pane = tile => ({
    id: paneFor(tile).dataset.pane,
    bounds: paneRect(tile),
    tabs: [...paneFor(tile).querySelectorAll('[role="tab"]')].map(tab => [tab.dataset.tile, tab.getAttribute('aria-selected')]),
  });
  return {viewport: [innerWidth, innerHeight], sidebar: pane('sidebar'), chat: pane('chat'), decisions: pane('decisions')};
}

function decisionsKeyboardFocus({tabFor, visible}) {
  const active = document.activeElement;
  const tab = tabFor('decisions');
  const panel = document.getElementById(tab.getAttribute('aria-controls'));
  return {
    decisions: visible(active) && (active === tab || visible(panel) && panel.contains(active)),
    message: active.matches('textarea[aria-label="Message"]'),
    target: active.getAttribute('aria-label') || active.id || active.tagName,
  };
}

async function exerciseWorkspaceFocus(window, checkpoint) {
  const contents = window.webContents;
  const loaded = once(contents, 'did-finish-load');
  window.setContentSize(1280, 800);
  await loaded;
  assert.equal(contents.getURL(), renderer.href);
  const replies = [orchard.reply, station.reply];
  const observeLayout = () => expectPage(contents, 'Chat with its stored history above the visible Decisions stack',
    workspaceFocusGeometry, replies);
  const layoutPath = join(appData(), 'electron-layout.json');
  if (process.argv.includes('--workspace-focus-relaunch')) {
    const before = JSON.parse(await readFile(checkpoint, 'utf8'));
    const geometry = await observeLayout();
    assert.deepEqual(geometry, before.geometry, 'Relaunch must restore the viewport, pane bounds, tab order and selection');
    // Sample focus after the initial session has rendered and its scheduled
    // focus work has run. Neither the window nor the renderer receives input.
    await evaluate(contents, () => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
    const focus = await evaluate(contents, decisionsKeyboardFocus);
    await screenshot(contents, 'workspace-focus-relaunch');
    assert.ok(!focus.message, 'Chat Message must not autofocus when the saved pane is Decisions');
    assert.ok(focus.decisions, `Relaunch must focus the selected Decisions tab or its content, not ${focus.target}`);
    assert.deepEqual(JSON.parse(await readFile(layoutPath, 'utf8')), before.layout, 'Relaunch must retain the saved layout and pane focus');
    return;
  }

  await expectPage(contents, 'fresh workspace startup with keyboard focus on Chat Message',
    ({composer, hasMessage, paneFor, ready}, replies) => innerWidth === 1280 && innerHeight === 800 &&
      replies.some(hasMessage) && ready(composer) && paneFor('chat')?.contains(composer) && document.activeElement === composer, replies);
  window.focus();
  contents.focus();
  await clickButton(contents, 'Arrange layout', {pane: 'chat'});
  await clickButton(contents, 'Split vertically', 'menu');
  await clickButton(contents, 'Decisions', 'menu');
  // The inline Message editor is not a Composer tile until it is added.
  await clickButton(contents, 'Add tile', {pane: 'chat'});
  await clickButton(contents, 'Composer', 'menu');
  await clickButton(contents, 'Arrange layout', {pane: 'decisions'});
  await chooseByKeyboard(contents, 'Move tile here');
  await chooseByKeyboard(contents, 'Composer');
  const heightBefore = await expectPage(contents, 'Composer selected in the new stack below Chat', ({paneFor, paneRect, tabFor}) => {
    const chat = paneRect('chat');
    const lower = paneRect('decisions');
    return chat && lower && chat.bottom <= lower.top + 1 && Math.abs(chat.left - lower.left) <= 1 &&
      paneFor('decisions') === paneFor('composer') && tabFor('composer').getAttribute('aria-selected') === 'true' && chat.height;
  });
  await resizeBetween(contents, 'chat', 'decisions', {x: 0, y: 56});
  await expectPage(contents, 'a taller Chat pane after resizing the divider',
    ({paneRect}, height) => paneRect('chat')?.height > height + 30, heightBefore);
  await clickTab(contents, 'chat');
  await clickTab(contents, 'decisions');
  const geometry = await observeLayout();
  assert.deepEqual(geometry.sidebar.tabs, [['sidebar', 'true']]);
  assert.deepEqual(geometry.chat.tabs, [['chat', 'true']]);
  assert.deepEqual(geometry.decisions.tabs, [['decisions', 'true'], ['composer', 'false']]);
  const chatHeight = geometry.chat.bounds.height;
  const stackHeight = chatHeight + geometry.decisions.bounds.height;
  const matchesPane = (pane, {id, tabs}) => pane?.id === id && pane.tabs?.length === tabs.length &&
    tabs.every(([tile, selected], index) => pane.tabs[index] === tile && (pane.active === tile) === (selected === 'true'));

  // An earlier queued save can already have Decisions focused. Wait for the
  // final tab move and divider resize too, allowing for CSS pixel rounding.
  let saved;
  const layout = await waitFor(async () => {
    const raw = await readFile(layoutPath, 'utf8').catch(error => {
      if (error.code === 'ENOENT') return null;
      throw error;
    });
    saved = raw && JSON.parse(raw);
    const stack = saved?.root.second;
    return saved?.focus === geometry.decisions.id && matchesPane(saved.root.first, geometry.sidebar) &&
      matchesPane(stack?.first, geometry.chat) && matchesPane(stack?.second, geometry.decisions) &&
      Math.abs(stack.ratio * stackHeight - chatHeight) <= 1 && saved;
  }, () => `The host did not save the resized layout with Decisions focused: ${JSON.stringify(saved)}`);
  const focus = await evaluate(contents, decisionsKeyboardFocus);
  assert.ok(focus.decisions, `Decisions must have keyboard focus before closing the window, not ${focus.target}`);
  await screenshot(contents, 'workspace-focus-before');
  await writeFile(checkpoint, JSON.stringify({geometry, layout}));
}

const tileUI = {
  appData, chooseByKeyboard, clickButton, clickTab, evaluate, expectPage, mouseClick, pressKey, screenshot,
  selectSession, typeMessage, waitFor,
};

async function exerciseSteer(window) {
  const contents = window.webContents;
  await once(contents, 'did-finish-load');
  assert.equal(contents.getURL(), renderer.href);
  window.setContentSize(1280, 800);
  window.focus();
  contents.focus();
  await selectSession(contents, orchard, station);
  assert.deepEqual(await protocolFrames(), [], 'Viewing the seeded conversation must not resume the harness');

  await clickButton(contents, 'Settings', 'nav');
  mouseClick(contents, await expectPage(contents, 'the Steer preference', ({point}) =>
    point([...document.querySelectorAll('dialog[open] button')].find(button => button.textContent.trim() === 'Steer'))));
  pressKey(contents, 'Escape');
  mouseClick(contents, await expectPage(contents, 'the composer with Steer saved as its busy default', ({composer, point}) => {
    const help = composer && document.getElementById(composer.getAttribute('aria-describedby'));
    return help?.textContent.includes('Enter to steer;') && point(composer);
  }));

  await typeMessage(contents, steeringTurn.prompt);
  pressKey(contents, 'Enter');
  await expectPage(contents, 'the active read tool', ({main}, tool) => {
    const status = main.querySelector('.composer-status[data-phase="working"]');
    return status?.innerText.toLowerCase().includes(tool);
  }, steeringTurn.tool);
  await typeMessage(contents, station.prompt);
  pressKey(contents, 'Enter', ['control']);
  await expectPage(contents, 'the follow-up waiting in Queue', ({composer, transcript}, followUp) =>
    composer.value === '' && transcript.querySelector('.queued-bubble')?.innerText.includes(followUp), station.prompt);

  const instruction = `Focus on: ${steeringTurn.focus}`;
  await typeMessage(contents, instruction);
  pressKey(contents, 'Enter');
  const steer = await waitFor(async () => (await protocolFrames()).find(frame => frame.method === 'turn/steer'),
    () => 'Enter did not send a steer to the active turn');
  assert.equal(steer.params.input[0].text, instruction);
  assert.equal((await protocolFrames()).filter(frame => frame.method === 'turn/start').length, 1,
    'Only the original turn may start while the tool runs');
  const release = name => writeFile(join(process.env.OMGUI_SMOKE_ROOT, name), '');
  await release(steeringTurn.releaseTool);

  await expectPage(contents, 'the next model step following the steer while the turn is still running',
    ({composer, hasMessage, main, transcript}, reply, instruction, followUp) => {
      const sent = [...transcript.querySelectorAll('.user-bubble:not(.queued-bubble)')];
      return composer.value === '' && hasMessage(reply) && sent.some(bubble => bubble.innerText.includes(instruction)) &&
        main.querySelector('.composer-status[data-phase="working"]') &&
        transcript.querySelector('.queued-bubble')?.innerText.includes(followUp) &&
        !sent.some(bubble => bubble.innerText.includes(followUp));
    }, steeringTurn.nextReply(steeringTurn.focus), instruction, station.prompt);
  await screenshot(contents, 'steer');
  await release(steeringTurn.releaseTurn);

  await expectPage(contents, 'the queued follow-up answered after the original turn ends',
    ({hasMessage, main, transcript}, reply) => hasMessage(reply) &&
      !transcript.querySelector('.queued-bubble') && !main.querySelector('.composer-status[data-phase="working"]'),
    station.reply);
  const frames = await protocolFrames();
  const timeline = frames.filter(({method, event}) =>
    ['turn/start', 'turn/steer', 'turn/interrupt'].includes(method) || event?.startsWith('watering-'));
  assert.deepEqual(timeline.map(({method, event}) => method ?? event), [
    'turn/start', 'turn/steer', 'watering-tool-completed', 'watering-model-step', 'watering-turn-completed', 'turn/start',
  ]);
  assert.deepEqual(timeline.filter(frame => frame.method === 'turn/start').map(frame => frame.params.input[0].text),
    [steeringTurn.prompt, station.prompt]);
  assert.ok(timeline.slice(2, 5).every(frame => frame.turnId === steer.params.expectedTurnId),
    'Tool completion and the next model step must belong to the steered turn');
  assert.equal(timeline[3].focus, steeringTurn.focus);
}

async function traceScrollReversal(contents) {
  await evaluate(contents, ({transcript}) => {
    const chat = transcript.closest('.chat-layout');
    let previous = chat.scrollTop;
    let previousHeight = chat.clientHeight;
    let reversal = 0;
    const sample = () => {
      const {scrollHeight, clientHeight, scrollTop} = chat;
      // Resizing can clamp the old offset before the draft reflows. Track
      // reversals within each viewport, not across different scroll ranges.
      if (clientHeight === previousHeight) {
        reversal = Math.max(reversal, Math.min(previous, scrollHeight - clientHeight) - scrollTop);
      }
      previousHeight = clientHeight;
      previous = scrollTop;
    };
    chat.addEventListener('scroll', sample);
    window.finishScrollTrace = () => {
      chat.removeEventListener('scroll', sample);
      delete window.finishScrollTrace;
      return reversal;
    };
  });
  return () => evaluate(contents, () => window.finishScrollTrace());
}

async function exerciseStreaming(window, reads) {
  const contents = window.webContents;
  await once(contents, 'did-finish-load');
  window.focus();
  contents.focus();
  window.setContentSize(1280, 800);
  await selectSession(contents, orchard, station);
  const atBottom = ({transcript}, after = 0) => {
    const chat = transcript.closest('.chat-layout');
    return chat.scrollTop > after && chat.scrollHeight - chat.clientHeight - chat.scrollTop < 1 && chat.scrollTop;
  };
  await expectPage(contents, 'a scrollable transcript following the latest message', atBottom);
  await typeMessage(contents, streamingTurn.prompt);
  const finishTrace = await traceScrollReversal(contents);
  pressKey(contents, 'Enter');
  const advance = step => writeFile(join(process.env.OMGUI_SMOKE_ROOT, `stream-${step}`), '');
  const expectReply = (text, working) => expectPage(contents, `exact ${working ? 'partial' : 'final'} reply: ${text}`,
    ({button, ready, transcript, visible}, text, working) => {
      const rows = [...transcript.querySelectorAll('[data-transcript-message]')].filter(visible);
      return rows.at(-1)?.innerText.trim() === text && (working ? ready(button('Interrupt')) : !button('Interrupt'));
    }, text, working);
  await expectReply(streamingTurn.prompt, true);
  await expectPage(contents, 'the sent message at the bottom', atBottom);
  assert.ok(reads() > 0, 'The real transcript IPC must establish the initial view');
  const timings = [];
  let prefix = '';
  let baseline;
  for (const [index, chunk] of streamingTurn.chunks.entries()) {
    const started = performance.now();
    await advance(index);
    prefix += chunk;
    await expectReply(prefix, true);
    timings.push(Math.round(performance.now() - started));
    if (index === 0) baseline = reads();
    else assert.equal(reads(), baseline, 'Appending model text must not reload the transcript');
    if (index === 1) await screenshot(contents, 'streaming');
  }
  await advance('finish');
  await expectReply(prefix, false);
  const latest = await expectPage(contents, 'the streamed reply at the bottom', atBottom);
  const reversal = await finishTrace();
  assert.ok(reversal <= 1, `Sending scrolled back ${reversal}px before following the reply`);

  await typeMessage(contents, 'A long draft\n'.repeat(12));
  await expectPage(contents, 'composer growth keeps the last message above the draft', atBottom, latest);
  pressKey(contents, 'A', ['control']);
  await expectPage(contents, 'the long draft selected before replacing it', ({composer}) =>
    composer.selectionStart === 0 && composer.selectionEnd === composer.value.length);
  await typeMessage(contents, orchard.prompt);
  await evaluate(contents, () => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
  await expectPage(contents, 'the latest message before scrolling up', atBottom);
  const point = await evaluate(contents, ({transcript}) => {
    const {x, y, width, height} = transcript.closest('.chat-layout').getBoundingClientRect();
    return {x: Math.round(x + width / 2), y: Math.round(y + height / 3)};
  });
  contents.sendInputEvent({type: 'mouseWheel', ...point, deltaX: 0, deltaY: Math.ceil(latest * 2)});
  await expectPage(contents, 'scrolling back to the first message',
    ({transcript}) => transcript.closest('.chat-layout').scrollTop === 0);
  pressKey(contents, 'Enter');
  await expectReply(orchard.reply, false);
  assert.equal(await evaluate(contents, ({transcript}) => transcript.closest('.chat-layout').scrollTop),
    0, 'Sending while reading history keeps the reading position');
  console.log(`Streaming passed: gate-to-visible ${timings.join(', ')} ms; no append-only refetches; final reply exact; ` +
    `send reversal ${reversal}px; reading position preserved.`);
}

async function exerciseFeedback(window) {
  const contents = window.webContents;
  await once(contents, 'did-finish-load');
  window.focus();
  contents.focus();
  window.setContentSize(1280, 800);
  await selectSession(contents, station, orchard);
  await typeMessage(contents, feedbackTurn);
  pressKey(contents, 'Enter');
  const statusIncludes = (page, term) =>
    page.main.querySelector('.composer-status')?.innerText.toLowerCase().includes(term);
  const advance = name => writeFile(join(process.env.OMGUI_SMOKE_ROOT, name), '');
  await expectPage(contents, 'active reasoning at the composer', statusIncludes, 'thinking');
  assert.ok(!await evaluate(contents, ({main}) => main.querySelector('.conversation-composer')?.innerText.includes('Message accepted by the session.')));
  await screenshot(contents, 'thinking');
  await advance('read-timetable');
  await expectPage(contents, 'the running tool at the composer', statusIncludes, 'read');
  await typeMessage(contents, 'Skip this follow-up');
  pressKey(contents, 'Enter');
  await clickButton(contents, 'Cancel queued message', 'transcript');
  await expectPage(contents, 'cancel removes only the pending message', ({composer, transcript}) =>
    !transcript.querySelector('.queued-bubble') && !composer.value);
  mouseClick(contents, await expectPage(contents, 'composer ready for another follow-up', ({composer, point}) => point(composer)));
  await typeMessage(contents, 'Compare the weekdays');
  const {clipboard, ClipboardItem, nativeImage} = require('electron');
  const png = nativeImage.createFromBitmap(Buffer.from([0, 0, 255, 255]), {width: 1, height: 1}).toPNG();
  await clipboard.write([new ClipboardItem({'image/png': new Blob([png], {type: 'image/png'})})]);
  contents.paste();
  await expectPage(contents, 'a pasted attachment ready to queue', ({composer, main}) =>
    composer.value.includes('[Image #1]') && !!main.querySelector('.composer-images'));
  pressKey(contents, 'Enter');
  await expectPage(contents, 'follow-up waiting for editing', ({transcript}) =>
    transcript.querySelector('.queued-bubble')?.innerText.includes('Compare the weekdays') &&
    transcript.querySelector('.queued-bubble canvas')?.width === 1);
  await typeMessage(contents, 'Keep this note too');
  await clickButton(contents, 'Edit queued message', 'transcript');
  await expectPage(contents, 'editing returns the attachment and preserves newer typing', ({composer, main, transcript}) =>
    !transcript.querySelector('.queued-bubble') && composer.value.includes('Compare the weekdays') &&
    composer.value.includes('[Image #1]') && !!main.querySelector('.composer-images') && composer.value.includes('Keep this note too'));
  await clickButton(contents, 'Follow up');
  await expectPage(contents, 'the button prompt waiting for delivery', ({transcript}, prompt) =>
    transcript.querySelector('.queued-bubble')?.innerText.includes(prompt), station.prompt);
  await chooseByKeyboard(contents, 'Cancel queued message', 'transcript');
  await expectPage(contents, 'withdrawal stopped the button and preserved the edited draft', ({composer, transcript}) =>
    !transcript.querySelector('.queued-bubble') && composer.value.includes('Keep this note too') &&
    !composer.value.includes('Sent') && document.body.innerText.includes('The queued message was withdrawn.'));
  await screenshot(contents, 'button-withdrawn');
  await clickButton(contents, 'Dismiss notification');
  mouseClick(contents, await expectPage(contents, 'editable restored draft', ({composer, point}) => point(composer)));
  pressKey(contents, 'A', ['control']);
  await typeMessage(contents, orchard.prompt);
  pressKey(contents, 'Enter');
  await expectPage(contents, 'a queued follow-up while the tool runs', ({composer, main, transcript}, prompt) => {
    const bubble = transcript.querySelector('.queued-bubble');
    const sent = transcript.querySelector('.user-bubble:not(.queued-bubble)');
    return !composer.value && bubble && getComputedStyle(bubble).outlineStyle === 'dashed' &&
      sent && bubble.getBoundingClientRect().right < sent.getBoundingClientRect().right &&
      bubble.innerText.includes('Queued') && bubble.innerText.includes(prompt) &&
      /read/i.test(main.querySelector('.composer-status')?.innerText);
  }, orchard.prompt);
  await screenshot(contents, 'queued');
  await advance('retry-provider');
  await expectPage(contents, 'provider retry at the composer', statusIncludes, 'retry');
  await screenshot(contents, 'retry');
  await advance('exit-harness');
  await expectPage(contents, 'the exit cause and undelivered queue, without a stale activity spinner', ({main, hasMessage}) =>
    /exit[^\n]*23/i.test(main.innerText) && hasMessage('One queued message was not sent') &&
    !main.querySelector('.queued-bubble, .composer-status[data-phase="working"]'));
  await screenshot(contents, 'disconnect');
  await expectPage(contents, 'the undispatched follow-up returned to its composer', ({composer}, prompt) =>
    composer.value === prompt, orchard.prompt);
  await clickButton(contents, 'Send', 'main');
  await expectPage(contents, 'disconnected send rejected above the composer with its draft intact', ({composer, main}, prompt) => {
    const frame = composer.closest('.conversation-composer');
    const alerts = [...main.querySelectorAll('.composer-area .action-error')];
    return composer.value === prompt && alerts.some(alert => /message not sent\.[^\n]*reconnect/i.test(alert.textContent)) &&
      alerts.every(alert => alert.getBoundingClientRect().bottom <= frame.getBoundingClientRect().top);
  }, orchard.prompt);
  await screenshot(contents, 'send-error');
  assert.equal((await protocolFrames()).filter(frame => frame.method === 'thread/resume').length, 1,
    'Sending while disconnected must not resume the harness');
  await clickButton(contents, 'Reconnect', 'main');
  await expectPage(contents, 'reconnected, with the restored draft still unsent', ({button, composer, main, ready}, prompt) =>
    composer.value === prompt && !button('Reconnect', main) && !main.innerText.includes('Session disconnected:') &&
    !button('Reconnecting…', main) && ready(button('Send', main)), orchard.prompt);
  assert.equal((await protocolFrames()).filter(frame => frame.method === 'turn/start').length, 1,
    'Reconnecting must not send the restored draft');
  await clickButton(contents, 'Send', 'main');
  await expectPage(contents, 'explicit resend answered', ({hasMessage}, reply) => hasMessage(reply), orchard.reply);
  const turns = (await protocolFrames()).filter(frame => frame.method === 'turn/start');
  assert.deepEqual(turns.map(frame => frame.params.input[0].text), [feedbackTurn, orchard.prompt],
    'Recovery must not silently replay an uncertain send or the lost follow-up');
  await clickButton(contents, 'Follow up');
  await expectPage(contents, 'a new run advances after dispatch and both pin toggles', ({composer, nav, button}, title) =>
    composer.value === 'Sent' && !!button(title, nav.querySelector('section[aria-label="Recents"]')), station.prompt);
  await screenshot(contents, 'button-dispatched');
}

async function exerciseBackground(window, BrowserWindow, notices, complete) {
  const contents = window.webContents;
  await once(contents, 'did-finish-load');
  window.setContentSize(1280, 900);
  window.focus();
  const root = process.env.OMGUI_SMOKE_ROOT;
  const trayNotice = {title: 'OMGUI is still running in the system tray', body: ''};
  const questionNotice = {title: 'general has a question', body: 'Color: Which color should I use?'};
  const payloads = () => notices.map(({title, body}) => ({title, body}));
  function hide() {
    window.close();
    assert.ok(!window.isVisible(), 'Closing with background mode on must hide the workspace');
  }
  async function closeToTrayFirstTime() {
    assert.equal(notices.length, 0, 'No notification before the first close');
    hide();
    await waitFor(() => notices.length, () => 'First close did not request a tray notice');
    assert.deepEqual(payloads(), [trayNotice]);
  }
  const restart = process.argv.includes('--restart');
  const toggle = enabled => expectPage(contents, `background setting ${enabled}`, ({settings, point, ready}, enabled) => {
    const control = settings?.querySelector('[role="switch"]');
    return ready(control) && (control.checked ?? control.getAttribute('aria-checked') === 'true') === enabled && point(control);
  }, enabled);
  if (process.argv.includes('--hidden-quit')) {
    await expectPage(contents, 'loaded workspace', ({nav, visible}) => visible(nav));
    hide();
    assert.equal(notices.length, 0, 'The opt-out must suppress the first-close tray notice');
    complete();
    require('electron').app.quit();
    return;
  }
  await clickButton(contents, 'Settings', 'nav');
  mouseClick(contents, await toggle(restart));
  await toggle(!restart);
  await screenshot(contents, restart ? 'background-off' : 'background-on');
  pressKey(contents, 'Escape');
  await expectPage(contents, 'closed Settings', ({settings}) => !settings);
  if (restart) {
    await clickButton(contents, 'Open in a window', {pane: 'sidebar'});
    const child = await waitFor(() => BrowserWindow.getAllWindows().find(other => other !== window),
      () => 'Sidebar did not detach');
    await expectPage(child.webContents, 'detached sidebar', ({button, ready}) => ready(button('Return to workspace')));
    window.close();
    assert.ok(!window.isVisible() && child.isVisible());
    assert.equal(notices.length, 0, 'Closing with background mode off must not announce a tray');
    complete();
    child.close();
    return;
  }
  await selectSession(contents, orchard, station, {title: backgroundSessionTitle});
  const approval = keyboardApprovals[0];
  await typeMessage(contents, approval.prompt);
  pressKey(contents, 'Enter');
  await waitFor(async () => (await protocolFrames()).some(frame => frame.method === 'turn/start'),
    () => 'Missing running turn');
  await closeToTrayFirstTime();
  await writeFile(join(root, approval.id), '');
  const pending = () => expectPage(contents, 'one pending decision', ({button, transcript, ready}, command) =>
    transcript.innerText.split(command).length === 2 && ready(button('Deny', transcript)), approval.command);
  await pending();
  await waitFor(() => notices[1], () => 'Hidden approval did not request a notification');
  await childRun('Second launch', process.execPath, [script, '--second-launch'], process.env, 8000);
  await waitFor(() => window.isVisible(), () => 'Second launch did not restore the workspace');
  await pending();
  assert.equal(BrowserWindow.getAllWindows().length, 1);
  assert.ok(!(await protocolFrames()).some(frame => frame.id === approval.id));
  await screenshot(contents, 'background-reopened');
  await clickButton(contents, 'Allow once', 'transcript');
  await expectPage(contents, 'completed turn after explicit approval', ({hasMessage}) =>
    hasMessage('The sample folder was approved.'));
  mouseClick(contents, await expectPage(contents, 'composer after approval', ({composer, point}) => point(composer)));
  await typeMessage(contents, backgroundTurn.prompt);
  await clickButton(contents, 'Send', 'main');
  await expectPage(contents, 'survey started', ({hasMessage}, reply) => hasMessage(reply), backgroundTurn.reply);
  hide();
  const beforeQuestion = notices.length;
  assert.equal(beforeQuestion, 2, 'Only the first tray close and the approval should have notified so far');
  // Timestamp the release and the actual main-process show() call on the same clock.
  const releasedAt = performance.now();
  await writeFile(join(root, backgroundQuestion.release), '');
  const question = await waitFor(() => notices[beforeQuestion],
    () => 'Hidden Codex question did not request a notification');
  assert.ok(!window.isVisible(), 'The question must notify before reopening the workspace');
  const trayPayloads = () => payloads().filter(({title}) => title === trayNotice.title);
  function assertNotices() {
    assert.deepEqual(trayPayloads(), [trayNotice], 'Subsequent closes must not repeat the tray notice');
    assert.deepEqual(payloads().slice(beforeQuestion), [questionNotice], 'Only one exact question notice should be recorded');
  }
  assertNotices();
  await writeFile(join(root, backgroundQuestion.releaseProgress), '');
  const pendingQuestion = () => expectPage(contents, 'one pending color question after further survey traffic',
    ({button, hasMessage, ready, transcript}, text, progress) =>
      hasMessage(progress) && transcript.innerText.split(text).length === 2 && ready(button('Skip question', transcript)),
    backgroundQuestion.text, backgroundQuestion.progress);
  await pendingQuestion();
  await childRun('Reopen pending question', process.execPath, [script, '--second-launch'], process.env, 8000);
  await waitFor(() => window.isVisible(), () => 'Workspace with a pending question did not reopen');
  await pendingQuestion();
  assertNotices();
  assert.ok(!(await protocolFrames()).some(frame => frame.id === backgroundQuestion.id));
  await screenshot(contents, 'background-question');
  await clickButton(contents, 'Skip question', 'transcript');
  await waitFor(async () => (await protocolFrames()).some(frame => frame.id === backgroundQuestion.id),
    () => 'Explicit Skip question did not reach Codex');
  hide();
  await writeFile(join(root, backgroundTurn.release), '');
  const finished = () => expectPage(contents, 'one survey completion', ({transcript}, reply) =>
    transcript.innerText.split(reply).length === 2, backgroundTurn.finished);
  await finished();
  await childRun('Reopen completed work', process.execPath, [script, '--second-launch'], process.env, 8000);
  await waitFor(() => window.isVisible(), () => 'Survey workspace did not reopen');
  await finished();
  assertNotices();
  await clickButton(contents, 'Settings', 'nav');
  const trayCount = trayPayloads().length;
  console.log(`Desktop background notifications: ${trayCount} tray hint, ${beforeQuestion - trayCount} approval, ` +
    `${notices.length - beforeQuestion} question; fixture release to intercepted show(): ${(question.at - releasedAt).toFixed(1)} ms`);
  complete();
  await clickButton(contents, 'Quit app', 'settings');
}

async function exercise(window, BrowserWindow, consent) {
  const contents = window.webContents;
  await once(contents, 'did-finish-load');
  assert.equal(contents.getURL(), renderer.href);
  window.focus();
  contents.focus();
  window.setContentSize(1280, 800);

  await selectSession(contents, orchard, station);
  await viewport(window, 1280, 800, false);
  await expectPage(contents, 'the saved model named in the composer without an inline ID field', ({button, main, ready, visible}) =>
    ready(button('Model: Offline Smoke', main)) && !visible(document.querySelector('input[name="model"]')) && !button('Set model'));
  await clickButton(contents, 'Model: Offline Smoke', 'main');
  await expectPage(contents, 'the model entry opens with keyboard focus', () => document.activeElement.matches('input[name="model"]'));
  pressKey(contents, 'Escape');
  await expectPage(contents, 'Escape dismisses model entry and returns focus to the model control', ({button, main, visible}) =>
    document.activeElement === button('Model: Offline Smoke', main) && !visible(document.querySelector('input[name="model"]')));
  pressKey(contents, 'Enter');
  await expectPage(contents, 'Enter reopens the focused model control', () => document.activeElement.matches('input[name="model"]'));
  await contents.insertText('offline-alternate');
  pressKey(contents, 'Enter');
  await expectPage(contents, 'a typed model ID updates the compact control and closes the entry', ({button, main, ready, visible}) =>
    ready(button('Model: Offline Alternate', main)) && !visible(document.querySelector('input[name="model"]')));
  await clickButton(contents, 'Model: Offline Alternate', 'main');
  await clickButton(contents, 'Undo change');
  await expectPage(contents, 'cancel restores the saved model', ({button, main, ready}) => ready(button('Model: Offline Smoke', main)));
  async function clickStationAction(action) {
    const row = await expectPage(contents, 'the station session row', ({button, nav, point}, title) => {
      const toggle = button(`Session actions: ${title}`, nav);
      const disclosure = point(toggle);
      if (disclosure) return {disclosure, expanded: toggle.getAttribute('aria-expanded') === 'true'};
      const hover = point(button(title, nav));
      return hover && {hover};
    }, station.prompt);
    if (row.disclosure) {
      if (!row.expanded) mouseClick(contents, row.disclosure);
    } else {
      contents.sendInputEvent({type: 'mouseMove', ...row.hover});
    }
    await clickButton(contents, `${action}: ${station.prompt}`, 'nav');
  }
  await clickStationAction('Pin session');
  await expectPage(contents, 'the station chat in Pinned without changing the active chat',
    ({button, headingIs, nav}, pinned, active) =>
      headingIs(active) && !!button(pinned, nav.querySelector('section[aria-label="Pinned"]')),
    station.prompt, orchard.prompt);
  await clickStationAction('Unpin session');
  await expectPage(contents, 'the station chat back in Recents', ({button, nav}, title) =>
    !!button(title, nav.querySelector('section[aria-label="Recents"]')), station.prompt);
  await clickStationAction('Delete session');
  await expectPage(contents, 'delete confirmation before touching history', ({button, point}) =>
    point(button('Cancel', document.querySelector('dialog[open][aria-label="Delete session"]'))));
  await clickButton(contents, 'Cancel');
  await expectPage(contents, 'the cancelled deletion preserves the station chat', ({button, nav}, title) =>
    !document.querySelector('dialog[open][aria-label="Delete session"]') && !!button(title, nav), station.prompt);
  for (const title of ['Usage', 'Updates', 'Configs', 'Settings']) {
    await clickButton(contents, title === 'Usage' ? 'Details' : title, 'nav');
    await expectPage(contents, `the ${title} workspace panel`, ({button, point}, title) => {
      const panel = document.querySelector(`dialog[open][aria-label="${title}"]`);
      return panel && point(button('Close', panel));
    }, title);
    pressKey(contents, 'Escape');
    await expectPage(contents, `dismissed ${title} panel`, (_page, title) =>
      !document.querySelector(`dialog[open][aria-label="${title}"]`), title);
  }
  await selectSession(contents, station, orchard);
  assert.deepEqual(await protocolFrames(), [], 'Reading stored transcripts must not launch a harness');

  await typeMessage(contents, interruptTurn.prompt);
  await expectPage(contents, 'Send to be enabled before submitting with Enter', ({button, main, ready}) => ready(button('Send', main)));
  pressKey(contents, 'Enter');
  await expectPage(contents, 'a live reply and enabled Interrupt', ({button, hasMessage, main, ready}, prompt, reply) =>
    hasMessage(prompt) && hasMessage(reply) && ready(button('Interrupt', main)), interruptTurn.prompt, interruptTurn.reply);
  await expectPage(contents, 'a focused working composer offering Escape to interrupt', ({composer, main, visible}) =>
    composer === document.activeElement && composer.getAttribute('aria-keyshortcuts')?.split(' ').includes('Escape') &&
    visible(main.querySelector('.conversation-composer .composer-status[data-phase="working"]')));
  pressKey(contents, 'Escape');
  await expectPage(contents, 'the interrupted turn to return to idle', ({button, composer, hasMessage, main, ready, visible}, reply) =>
    hasMessage(reply) && ready(composer) && !button('Interrupt', main) &&
    [...main.querySelectorAll('[role="status"]')].some(status => visible(status) && status.textContent.trim() === 'Interrupted'),
    interruptTurn.reply);
  const interrupted = await protocolFrames();
  const stationResume = interrupted.find(frame => frame.method === 'thread/resume');
  assert.equal(stationResume?.params.cwd, join(process.env.OMGUI_SMOKE_ROOT, 'station'));
  assert.equal(interrupted.find(frame => frame.method === 'turn/start')?.params.input[0].text, interruptTurn.prompt);
  assert.equal(interrupted.find(frame => frame.method === 'turn/interrupt')?.params.threadId, stationResume.params.threadId);

  await typeMessage(contents, backgroundTurn.prompt);
  await clickButton(contents, 'Send', 'main');
  await expectPage(contents, 'the station chat running indicator', ({button, hasMessage, nav}, title, reply) =>
    hasMessage(reply) && !!button(title, nav)?.closest('.session-entry')?.querySelector('[aria-label="Running"]'), station.prompt, backgroundTurn.reply);
  await typeMessage(contents, station.prompt);
  await screenshot(contents, 'busy-queue');
  pressKey(contents, 'Enter');
  await expectPage(contents, 'queued bubble without a duplicate composer notice', ({button, composer, main, ready, transcript}, prompt) =>
    composer.value === '' && ready(button('Interrupt', main)) && transcript.querySelector('.queued-bubble')?.innerText.includes(prompt) &&
    !main.querySelector('.conversation-composer')?.innerText.includes('Message queued for delivery.'), station.prompt);
  await clickButton(contents, 'Settings', 'nav');
  mouseClick(contents, await expectPage(contents, 'Steer setting', ({point}) =>
    point([...document.querySelectorAll('dialog[open] button')].find(b => b.textContent.trim() === 'Steer'))));
  await expectPage(contents, 'composer follows saved Steer setting', ({button, main}) => !!button('Steer', main));
  await screenshot(contents, 'busy-settings');
  pressKey(contents, 'Escape');
  mouseClick(contents, await expectPage(contents, 'composer after settings', ({composer, point}) => point(composer)));
  await typeMessage(contents, activityTurn.prompt);
  pressKey(contents, 'Enter', ['control']);
  await expectPage(contents, 'Ctrl+Enter queues after earlier follow-ups when Steer is the default',
    ({composer, transcript}, followup, later) => {
      const rows = [...transcript.querySelectorAll('.queued-bubble')];
      return !composer.value && rows.length === 2 && rows[0].innerText.includes(followup) && rows[1].innerText.includes(later);
    }, station.prompt, activityTurn.prompt);
  await screenshot(contents, 'running');
  await selectSession(contents, orchard, station);
  await writeFile(join(process.env.OMGUI_SMOKE_ROOT, backgroundTurn.release), '');
  await expectPage(contents, 'a completed background session marked done', ({button, nav}, title) =>
    !!button(title, nav)?.closest('.session-entry')?.querySelector('[aria-label="Done"]'), station.prompt);
  await screenshot(contents, 'done');
  await selectSession(contents, station, orchard, {expected: backgroundTurn.finished});
  await expectPage(contents, 'the queued prompt receives a reply', ({hasMessage}, reply) => hasMessage(reply), activityTurn.reply);
  const queuedTurns = (await protocolFrames()).filter(frame => frame.method === 'turn/start').map(frame => frame.params.input[0].text);
  assert.deepEqual(queuedTurns.slice(-3), [backgroundTurn.prompt, station.prompt, activityTurn.prompt]);
  await expectPage(contents, 'opening the station chat clears its done indicator', ({button, nav}, title) =>
    !button(title, nav)?.closest('.session-entry')?.querySelector('[aria-label="Done"]'), station.prompt);

  await expectPage(contents, 'a live model picker populated by Codex',
    ({ready, sessionPicker}) => ready(sessionPicker('Model')));

  await clickButton(contents, 'New session', 'nav');
  await expectPage(contents, 'the new workspace with Codex available, an enabled Start session, and no old transcript',
    ({button, composer, harness, hasMessage, headingIs, main, ready}, oldReply) =>
      headingIs('New session') && ready(harness) && harness.innerText.trim() === 'Codex' &&
      ready(button('Start session', main)) && ready(composer) && document.activeElement === composer && !hasMessage(oldReply),
    station.reply);
  mouseClick(contents, await expectPage(contents, 'a model picker directly in the New composer',
    ({composer, point, sessionPicker}) => {
      const picker = sessionPicker('Model');
      return composer?.closest('.conversation-composer')?.contains(picker) ? point(picker) : null;
    }));
  mouseClick(contents, await expectPage(contents, 'the alternate draft model', ({point, visible}) =>
    point([...document.querySelectorAll('[role="option"]')].find(option =>
      visible(option) && option.innerText.includes('Alternate smoke model')))));
  mouseClick(contents, await expectPage(contents, 'the message composer after choosing a draft model',
    ({composer, point}) => point(composer)));
  await typeMessage(contents, 'An unsent draft for a new workspace');
  await selectSession(contents, orchard, station);
  await expectPage(contents, 'a clean saved-session composer after leaving the New draft', ({composer}) => composer.value === '');
  await clickButton(contents, 'New session', 'nav');
  await expectPage(contents, 'the independent New draft to be restored',
    ({composer}, draft) => document.activeElement === composer && composer.value === draft,
    'An unsent draft for a new workspace');
  await expectPage(contents, 'the chosen model restored with the New draft',
    ({sessionPicker}) => sessionPicker('Model')?.innerText.trim() === 'Alternate smoke model');
  await selectSession(contents, orchard, station);
  const beforeModelPick = await protocolFrames();
  mouseClick(contents, await expectPage(contents, 'the model picker for the saved session',
    ({point, sessionPicker}) => point(sessionPicker('Model'))));
  mouseClick(contents, await expectPage(contents, 'the alternate Codex model', ({point, visible}) =>
    point([...document.querySelectorAll('[role="option"]')].find(option =>
      visible(option) && option.innerText.includes('Alternate smoke model')))));
  await expectPage(contents, 'the orchard picker displays the pending model', ({sessionPicker}) =>
    sessionPicker('Model')?.innerText.trim() === 'Alternate smoke model');
  mouseClick(contents, await expectPage(contents, 'the message composer after choosing a model', ({composer, point}) => point(composer)));
  assert.deepEqual(await protocolFrames(), beforeModelPick, 'Choosing a model for a saved session must not contact a harness');

  await typeMessage(contents, approvalTurn.prompt);
  await expectPage(contents, 'Send to be enabled', ({button, main, ready}) => ready(button('Send', main)));
  await clickButton(contents, 'Send', 'main');
  await expectPage(contents, 'a streamed reply and actual command approval, before the turn is complete',
    ({button, hasMessage, ready, transcript}, prompt, partial, command, remainder) =>
      hasMessage(prompt) && hasMessage(partial) && !hasMessage(remainder.trim()) &&
      hasMessage(command) && ready(button('Deny', transcript)),
    approvalTurn.prompt, approvalTurn.partial, approvalTurn.command, approvalTurn.remainder);
  await expectPage(contents, 'a decision wait has no misleading Escape hint', ({composer, main, visible}) =>
    visible(main.querySelector('.conversation-composer .composer-status[data-phase="waiting"]')) &&
    !main.querySelector('.composer-interrupt-hint') && !composer.getAttribute('aria-keyshortcuts'));
  const blockedDraft = 'This draft must not be sent while a decision is pending';
  await typeMessage(contents, blockedDraft);
  await clickButton(contents, 'Steer', 'main');
  await expectPage(contents, 'a blocked submit is acknowledged without clearing the draft', ({composer, main}, draft) =>
    composer.value === draft && main.querySelector('.composer-area .action-error')?.innerText.includes('Answer the pending decision'),
    blockedDraft);
  await clickButton(contents, 'Deny', 'transcript');
  await expectPage(contents, 'the completed reply, resolved approval, and unsent draft',
    ({button, composer, hasMessage, main, ready, transcript}, partial, remainder, draft) =>
      hasMessage(partial) && hasMessage(remainder.trim()) &&
      !button('Deny', transcript) && !button('Interrupt', main) && ready(composer) && composer.value === draft,
    approvalTurn.partial, approvalTurn.remainder, blockedDraft);
  mouseClick(contents, await expectPage(contents, 'the retained draft is editable', ({composer, point}) => point(composer)));
  pressKey(contents, 'A', ['control']);
  pressKey(contents, 'Backspace');
  await expectPage(contents, 'the deliberately cleared draft', ({composer}) => composer.value === '');
  const replied = (await protocolFrames()).slice(interrupted.length);
  const orchardResume = replied.find(frame => frame.method === 'thread/resume');
  assert.equal(orchardResume?.params.cwd, join(process.env.OMGUI_SMOKE_ROOT, 'orchard'));
  assert.equal(orchardResume?.params.model, 'offline-alternate');
  const approvalStart = replied.find(frame => frame.method === 'turn/start' && frame.params.input[0].text === approvalTurn.prompt);
  assert.equal(approvalStart?.params.threadId, orchardResume.params.threadId);
  assert.equal(approvalStart?.params.model, 'offline-alternate');
  assert.deepEqual(replied.find(frame => frame.id === approvalId)?.result, {decision: 'decline'});
  assert.ok(!replied.some(frame => frame.method === 'turn/start' && frame.params.input[0].text === blockedDraft),
    'Resolving a pending decision must not dispatch a blocked draft');
  await exerciseTiling(window, BrowserWindow);
  return exerciseUserTiles(window, BrowserWindow, consent, tileUI);
}

async function exerciseHostLimits(window, dialog) {
  const contents = await readyWorkbench(window);
  await clickButton(contents, 'Add tile', {pane: 'chat'});
  await clickButton(contents, 'Tools', 'menu');
  mouseClick(contents, await expectPage(contents, 'Remote hosts', ({point}) =>
    point(document.querySelector('[role="radio"][data-value="hosts"]'))));
  await clickButton(contents, 'Limits');
  mouseClick(contents, await expectPage(contents, 'an allowed path input', ({point}) =>
    point(document.querySelector('input[aria-label="Allowed path"]'))));
  await expectPage(contents, 'keyboard focus on the allowed path', () =>
    document.activeElement?.matches('input[aria-label="Allowed path"]'));
  await contents.insertText('/srv/app');
  await clickButton(contents, 'Add path');
  await expectPage(contents, 'the pending path', ({button}) => Boolean(button('Remove /srv/app')));

  const config = join(appData(), 'config.toml');
  const before = await readFile(config, 'utf8');
  const original = dialog.showMessageBox;
  let approve = false;
  dialog.showMessageBox = async (_parent, options) => {
    assert.equal(options.title, 'Save host limits?');
    assert.match(options.detail, /Allowed paths: \/srv\/app$/);
    return {response: options.buttons.indexOf(approve ? 'Save limits' : 'Cancel'), checkboxChecked: false};
  };
  try {
    await clickButton(contents, 'Save limits');
    await expectPage(contents, 'cancellation retains the draft', ({button}) =>
      document.body.innerText.includes('Limits were not changed.') && Boolean(button('Remove /srv/app')));
    assert.equal(await readFile(config, 'utf8'), before);
    approve = true;
    await clickButton(contents, 'Save limits');
    await expectPage(contents, 'a successful save without a warning', ({button}) =>
      !button('Save limits') && document.body.innerText.includes('asks first · /srv/app') &&
      [...document.querySelectorAll('[role="status"]')].some(node => node.innerText === 'Saved build.'));
    assert.match(await readFile(config, 'utf8'), /\/srv\/app/);
    await screenshot(contents, 'host-limits');
  } finally {
    dialog.showMessageBox = original;
  }

  // Removing access needs no confirmation. A failed lookup after saving is a warning, not a refusal.
  await rm(join(process.env.OMGUI_SMOKE_ROOT, 'bin', 'ssh'));
  await clickButton(contents, 'Limits');
  await clickButton(contents, 'Remove /srv/app');
  await clickButton(contents, 'Save limits');
  await expectPage(contents, 'the committed edit and SSH warning', ({button}) =>
    !button('Save limits') && document.body.innerText.includes('Saved build. Some Remote hosts') &&
    document.body.innerText.includes('asks first · no paths'));
  assert.doesNotMatch(await readFile(config, 'utf8'), /\/srv\/app/);

  // An invalid external edit must leave both the file and the open draft intact.
  await clickButton(contents, 'Limits');
  const invalid = 'version = [';
  await writeFile(config, invalid);
  await clickButton(contents, 'Save limits');
  await expectPage(contents, 'a failed save with the editor still open', ({button}) =>
    Boolean(button('Save limits') && document.querySelector('.tools-form + [role="alert"], .tools-card [role="alert"]')));
  assert.equal(await readFile(config, 'utf8'), invalid);
}

async function exerciseSettingsScroll(window) {
  const {webContents: contents} = window;
  await once(contents, 'did-finish-load');
  assert.equal(contents.getURL(), renderer.href);
  window.setContentSize(1120, 600);
  window.focus();
  contents.focus();

  function measure({visible}, selector, labels, needWheelPoint) {
    const region = document.querySelector(selector);
    if (!visible(region) || !region.clientHeight) return false;
    const style = getComputedStyle(region);
    if (style.overflowY !== 'auto' && style.overflowY !== 'scroll') return false;
    const box = region.getBoundingClientRect();
    const leftEdge = box.left + region.clientLeft;
    const topEdge = box.top + region.clientTop;
    const rightEdge = leftEdge + region.clientWidth;
    const bottomEdge = topEdge + region.clientHeight;
    let point;
    if (needWheelPoint) {
      // Hit the scroller itself in its padding, not a nested field or an overlay.
      const x = Math.round(leftEdge + parseFloat(style.paddingLeft) / 2);
      const y = Math.round(topEdge + region.clientHeight / 2);
      if (document.elementFromPoint(x, y) !== region) return false;
      point = {x, y};
    }
    const elements = region.querySelectorAll('*');
    const clipped = [];
    for (const label of labels) {
      const marker = Array.from(elements).find(element =>
        !element.childElementCount && element.textContent.trim().startsWith(label));
      if (!marker) return false;
      const rect = marker.getBoundingClientRect();
      if (!visible(marker) || rect.left < leftEdge - 1 || rect.right > rightEdge + 1 ||
          rect.top < topEdge - 1 || rect.bottom > bottomEdge + 1 ||
          !marker.contains(document.elementFromPoint(rect.left + rect.width / 2, rect.top + rect.height / 2))) clipped.push(label);
    }
    // Track DOM identity without changing the renderer's DOM or scroll state.
    const ids = globalThis.__omguiSmokeScrollerIds ??= {nodes: new WeakMap(), next: 1};
    if (!ids.nodes.has(region)) ids.nodes.set(region, ids.next++);
    return {
      scroller: ids.nodes.get(region), pane: region.closest('[data-pane]')?.dataset.pane ?? null,
      top: region.scrollTop, left: region.scrollLeft, max: region.scrollHeight - region.clientHeight, clipped, point,
    };
  }

  const position = (region, needWheelPoint = false) =>
    expectPage(contents, `${region[0]} ${needWheelPoint ? 'directly under the wheel point' : 'loaded'}`,
      measure, ...region, needWheelPoint);
  const atEdge = ({top, max}, edge) => edge === 'bottom' ? Math.abs(top - max) <= 1 : top === 0;
  async function wheelToEdge(region, edge = 'bottom') {
    let before = await position(region, true);
    assert.ok(before.max >= 80, `${region[0]} needs room to scroll; measured ${JSON.stringify(before)}`);
    const wheel = async target => {
      await contents.debugger.sendCommand('Input.dispatchMouseEvent', {
        type: 'mouseWheel', ...before.point, deltaX: 0, deltaY: target === 'bottom' ? 4000 : -4000,
      });
      let actual;
      return waitFor(async () => {
        actual = await evaluate(contents, measure, ...region, false);
        return actual && actual.scroller === before.scroller && actual.top !== before.top && atEdge(actual, target) && actual;
      }, () => `Expected real wheel input on ${region[0]} to reach ${target}; before ${JSON.stringify(before)}, after ${JSON.stringify(actual)}`);
    };
    // Move away from an existing edge so a no-op cannot count as successful scrolling.
    if (atEdge(before, edge)) {
      await wheel(edge === 'bottom' ? 'top' : 'bottom');
      before = await position(region, true);
    }
    return wheel(edge);
  }

  async function record(stage, sample) {
    console.log(`Settings scroll ${stage} (px): ${JSON.stringify(sample)}`);
    if (process.env.OMGUI_SCREENSHOT) {
      await contents.executeJavaScript('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
      await screenshot(contents, `settings-scroll-${stage}`);
    }
    return sample;
  }
  async function atTop(region, stage) {
    const sample = await record(stage, await position(region));
    assert.ok(sample.top === 0 && sample.left === 0 && sample.clipped.length === 0,
      `${stage}: expected (0, 0) with ${region[1].join(' and ')} visible; measured ${JSON.stringify(sample)}`);
    return sample;
  }
  function sameScroller(sample, previous, stage) {
    assert.equal(sample.scroller, previous.scroller, `${stage} must reuse the scroller`);
    assert.equal(sample.pane, previous.pane, `${stage} must stay in the same pane`);
  }

  const settingsRegion = tab => [`dialog[open][aria-label="Settings"] .preferences-shell > .preferences-content[aria-label="${tab}"]`, [tab]];
  const appearanceRegion = settingsRegion('Appearance');
  const interopRegion = settingsRegion('Interop');
  await clickButton(contents, 'Settings', 'nav');
  await clickButton(contents, 'Appearance', 'settings');
  await expectPage(contents, 'Appearance Theme picker loaded', ({settings}) =>
    Boolean(settings?.querySelector('[aria-label="Appearance"] [role="combobox"]')));
  const appearance = await record('appearance-bottom', await wheelToEdge(appearanceRegion));
  await clickButton(contents, 'Interop', 'settings');
  const interop = await atTop(interopRegion, 'interop-top');
  sameScroller(interop, appearance, 'Appearance → Interop');
  await record('interop-bottom', await wheelToEdge(interopRegion));
  await clickButton(contents, 'Appearance', 'settings');
  const appearanceReturn = await atTop(appearanceRegion, 'appearance-return-top');
  sameScroller(appearanceReturn, appearance, 'Interop → Appearance');
  pressKey(contents, 'Escape');
  await expectPage(contents, 'closed Settings', ({settings}) => !settings);

  // The legacy Settings sections now live as tiles. Add both to the same pane
  // so only the selected tile—not the window or pane—changes between samples.
  const tileRegion = (tile, label, ...markers) =>
    [`[data-pane][data-active-tile="${tile}"] section[aria-label="${label}"]`, [label, ...markers]];
  const harnesses = tileRegion('harnesses', 'Harnesses');
  const peers = tileRegion('peers', 'Peers', 'This node', 'Key:', 'failed: omgui-netd executable not found');
  await clickButton(contents, 'Add tile', {pane: 'chat'});
  await clickButton(contents, 'Harnesses', 'menu');
  await expectPage(contents, 'loaded Harnesses provider cards', (_page, selector) =>
    document.querySelector(selector)?.querySelectorAll('.harness-card').length > 1, harnesses[0]);
  const initialHarnesses = await record('harnesses-bottom', await wheelToEdge(harnesses));
  await clickButton(contents, 'Add tile', {pane: 'harnesses'});
  await clickButton(contents, 'Peers', 'menu');
  await expectPage(contents, 'Harnesses and Peers tabs in the same pane', ({paneFor}) =>
    Boolean(paneFor('harnesses') && paneFor('harnesses') === paneFor('peers')));
  const firstPeers = await atTop(peers, 'peers-first-top');
  assert.equal(firstPeers.pane, initialHarnesses.pane, 'Adding Peers must not switch panes');
  assert.notEqual(firstPeers.scroller, initialHarnesses.scroller, 'The two tiles must have separate scrollers');

  await clickTab(contents, 'harnesses');
  const returnedHarnesses = await record('harnesses-return', await position(harnesses));
  sameScroller(returnedHarnesses, initialHarnesses, 'Harnesses re-entry');
  if (!atEdge(returnedHarnesses, 'bottom')) await record('harnesses-return-bottom', await wheelToEdge(harnesses));
  await clickTab(contents, 'peers');
  const nextPeers = await atTop(peers, 'peers-return-top');
  sameScroller(nextPeers, firstPeers, 'Peers re-entry');

  // The status can be scrolled out of view, then revealed again with the wheel.
  await record('peers-user-bottom', await wheelToEdge(peers));
  const peersTop = await record('peers-user-top', await wheelToEdge(peers, 'top'));
  assert.deepEqual(peersTop.clipped, [], 'Peers identity clipped after scrolling up');
}

async function exerciseSandboxProviders(window, dialog) {
  const {webContents: contents} = window;
  await once(contents, 'did-finish-load');
  assert.equal(contents.getURL(), renderer.href);
  window.setContentSize(1280, 800);
  window.focus();
  contents.focus();
  await clickButton(contents, 'Add tile', {pane: 'chat'});
  await clickButton(contents, 'Sandbox', 'menu');
  const snapshot = () => contents.executeJavaScript('window.omgui.sandboxSnapshot(false)');
  const before = await snapshot();
  assert.equal(before.isolationBackend, 'git worktree', 'the isolated PATH has no ovnfs');
  for (const [kind, missing] of [['docker', /Docker is not installed/], ['vm', /qemu-system-x86_64/], ['firecracker', /Firecracker is not installed|needs a Linux x86-64 host/]]) {
    const status = before.statuses.find(row => row.kind === kind);
    assert.equal(status?.availability, 'unavailable', `${kind} is not installed in the isolated PATH`);
    assert.match(status.detail, missing);
    await expectPage(contents, `the ${kind} unavailability reason on the Sandbox tile`, (_, detail) =>
      document.querySelector('[aria-label="Sandbox"]')?.innerText.includes(detail), status.detail);
  }
  assert.deepEqual(before.runs, []);
  const disk = join(process.env.OMGUI_SMOKE_ROOT, 'sample guest disk.raw');
  const diskPoint = await expectPage(contents, 'the QEMU disk input', ({point}) =>
    point(document.querySelector('[aria-label="Sandbox"] input[name="vmDisk"]')));
  mouseClick(contents, diskPoint);
  await expectPage(contents, 'focus in the QEMU disk input', () =>
    document.activeElement === document.querySelector('[aria-label="Sandbox"] input[name="vmDisk"]'));
  await contents.insertText(disk);
  await expectPage(contents, 'the typed QEMU disk path', (_, path) =>
    document.querySelector('[aria-label="Sandbox"] input[name="vmDisk"]')?.value === path, disk);

  // Drive the real renderer and host IPC; only the OS modal response is supplied by the smoke.
  const reviews = [];
  let accept = false;
  const original = dialog.showMessageBox;
  dialog.showMessageBox = async (_parent, options) => {
    assert.equal(options.title, 'Review sandbox settings');
    assert.ok(options.detail.split('\n').includes(`QEMU disk: ${disk}`), options.detail);
    assert.ok(options.detail.includes('Virtual machine network access: no'));
    reviews.push(options);
    const response = options.buttons.indexOf(accept ? 'Save settings' : 'Cancel');
    assert.notEqual(response, -1);
    return {response, checkboxChecked: false};
  };
  try {
    await clickButton(contents, 'Save sandbox settings');
    await expectPage(contents, 'the rejected sandbox save', () => document.body.innerText.includes('Sandbox settings were not saved.'));
    assert.equal((await snapshot()).settings.vmDisk, '', 'a declined dialog must not persist a guest path');
    accept = true;
    await clickButton(contents, 'Save sandbox settings');
    await expectPage(contents, 'the confirmed sandbox save', () => document.body.innerText.includes('Sandbox settings saved.'));
  } finally {
    dialog.showMessageBox = original;
  }
  assert.equal(reviews.length, 2);
  assert.equal((await snapshot()).settings.vmDisk, disk);
  await clickButton(contents, 'Check again');
  await expectPage(contents, 'the completed provider recheck', () => document.body.innerText.includes('Sandbox status checked.'));
  const after = await snapshot();
  assert.equal(after.settings.vmDisk, disk);
  assert.equal(after.statuses.find(row => row.kind === 'vm')?.availability, 'unavailable');
  assert.deepEqual(after.runs, [], 'settings and rechecks start no workers');
  await screenshot(contents, 'sandbox-providers');
}

function runInElectron() {
  const {app, BrowserWindow, clipboard, dialog, Menu, nativeTheme} = require('electron');
  let transcriptReads = 0;
  const activityTimelineReads = [];
  if (streamingOnly || sessionActivityOnly) {
    const {ipcMain} = require('electron');
    const handle = ipcMain.handle.bind(ipcMain);
    ipcMain.handle = (channel, listener) => {
      if (streamingOnly && channel === 'omgui:transcript') {
        return handle(channel, (...args) => { transcriptReads++; return listener(...args); });
      }
      if (sessionActivityOnly && channel === 'omgui:sessionTimeline') {
        return handle(channel, (event, id, revision) => {
          activityTimelineReads.push({id, revision});
          return listener(event, id, revision);
        });
      }
      return handle(channel, listener);
    };
  }
  if (chatOnly || approvalScopeOnly || askFormOnly || liveToolsFlag || sidebarOnly || sessionActivityOnly) {
    nativeTheme.themeSource = process.argv.includes('--dark') ? 'dark' : 'light';
  }
  const fail = error => {
    console.error(error);
    app.exit(1);
  };
  try {
    const root = process.env.OMGUI_SMOKE_ROOT;
    assert.ok(root, 'Run the smoke with npm run smoke from an isolated display');
    const consent = resetLayoutOnly || layoutTemplatesOnly || profileContrastOnly || sidebarOnly || notesCloseOnly ||
      hostLimitsOnly || sandboxProvidersOnly || processManagerOnly || sessionSummaryOnly || sessionActivityOnly ||
      composerOnly || chatOnly || approvalScopeOnly || pluginsOnly || settingsScrollOnly || themeFallbackOnly
      ? undefined : interceptSessionConsent(dialog);
    const checkpoint = tileCheckpoint(root);
    async function run(window) {
      if (chatOnly) {
        await once(window.webContents, 'did-finish-load');
        assert.equal(window.webContents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        window.webContents.focus();
        return exerciseChat(window, {...tileUI, traceScrollReversal});
      }
      if (backgroundOnly) return exerciseBackground(window, BrowserWindow, notices, () => { completed = true; });
      if (notesCloseOnly) return exerciseNotesClose(window, {app, BrowserWindow, clipboard, dialog},
        process.env.OMGUI_SMOKE_NOTES_PHASE, appData(), join(root, 'orchard'), tileUI, () => { completed = true; });
      if (projectWorkspaceOnly) {
        const {webContents: contents} = window;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        contents.focus();
        return exerciseProjectWorkspace(window, dialog, consent, {...tileUI, focusButtonByKeyboard, protocolFrames},
          root, process.argv.includes('--project-workspace-restart'));
      }
      if (resetLayoutOnly) return exerciseWorkbenchReset(window, process.env.OMGUI_SMOKE_RESET_PHASE);
      if (layoutTemplatesOnly) return exerciseLayoutTemplates(window);
      if (hostLimitsOnly) return exerciseHostLimits(window, dialog);
      if (processManagerOnly) {
        const {webContents: contents} = window;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        contents.focus();
        return exerciseProcessManager(contents, require('electron').ipcMain, tileUI);
      }
      if (settingsScrollOnly) {
        const input = window.webContents.debugger;
        input.attach('1.3');
        try {
          return await exerciseSettingsScroll(window);
        } finally {
          input.detach();
        }
      }
      if (sandboxProvidersOnly) return exerciseSandboxProviders(window, dialog);
      if (pluginsOnly) {
        const {webContents: contents} = window;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        contents.focus();
        return exercisePlugins(window, dialog, require('./native/omgui_app.node'), appData(),
          {clickButton, expectPage, mouseClick, pressKey, screenshot});
      }
      if (sidebarOnly) return exerciseSidebar(window);
      if (paneSplitMenuOnly) return exercisePaneSplitMenu(window, BrowserWindow);
      if (sessionSummaryOnly) {
        const {webContents: contents} = window;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        contents.focus();
        return exerciseSessionSummary(window, require('./native/omgui_app.node'), appData(),
          {clickButton, expectPage, waitFor});
      }
      if (sessionActivityOnly) {
        const {webContents: contents} = window;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        contents.focus();
        return exerciseSessionActivity(window, require('./native/omgui_app.node'), appData(), tileUI,
          activityTimelineReads, process.argv.includes('--session-activity-reopened'));
      }
      if (interopOnly) {
        dialog.showOpenDialog = async () => ({canceled: false, filePaths: [join(root, 'orchard')]});
        await once(window.webContents, 'did-finish-load');
        assert.equal(window.webContents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        window.webContents.focus();
        return exerciseInterop(window, tileUI, dialog);
      }
      if (projectToolKeysOnly || jamOnly) {
        const {webContents: contents} = window;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        contents.focus();
        const expanded = await expectPage(contents, 'the Orchard project group', ({button, nav}) =>
          button('Orchard', nav)?.getAttribute('aria-expanded'));
        if (expanded === 'false') await chooseByKeyboard(contents, 'Orchard', 'nav');
        await expectPage(contents, 'the expanded Orchard project group', ({button, nav}) =>
          button('Orchard', nav)?.getAttribute('aria-expanded') === 'true');
        await selectSession(contents, orchard, station);
        if (jamOnly) return exerciseJam(window, {
          clickButton, clickTab, expectPage, focusButtonByKeyboard, mouseClick, pressKey, screenshot,
        });
        return exerciseProjectToolKeys(window, consent);
      }
      if (profileContrastOnly) {
        await once(window.webContents, 'did-finish-load');
        assert.equal(window.webContents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        return exerciseProfileContrast(window, appData(), {clickButton, expectPage, mouseClick, screenshot});
      }
      if (composerOnly) {
        dialog.showOpenDialog = async () => { throw new Error('The registered project should not need a new folder'); };
        await once(window.webContents, 'did-finish-load');
        assert.equal(window.webContents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        window.webContents.focus();
        return exerciseComposer(window, {...tileUI, chooseFromPicker, focusButtonByKeyboard});
      }
      if (askFormOnly || liveToolsFlag) {
        dialog.showOpenDialog = async () => ({canceled: false, filePaths: [join(root, 'orchard')]});
        await once(window.webContents, 'did-finish-load');
        assert.equal(window.webContents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        window.webContents.focus();
        if (askFormOnly) return exerciseAskForm(window, tileUI);
        if (fullOutputOnly) return exerciseFullOutput(window, clipboard, tileUI);
        return exerciseLiveTools(window, liveToolsFlag === '--live-command' ? 'command' : 'files', tileUI);
      }
      if (localImagesOnly) {
        const {webContents: contents} = window;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.focus();
        contents.focus();
        window.setContentSize(1280, 800);
        await selectSession(contents, orchard, station, {expected: localImageTurn.heading});
        return exerciseLocalImages(contents, join(root, 'orchard'), theme => { nativeTheme.themeSource = theme; },
          {clickButton, chooseByKeyboard, expectPage, pressKey, screenshot});
      }
      if (usageOnly) {
        const contents = window.webContents;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.focus();
        contents.focus();
        window.setContentSize(1280, 800);
        await selectSession(contents, orchard, station);
        await clickButton(contents, 'Details', 'nav');
        await expectPage(contents, 'saved session tokens and unknown spend in Usage without a model turn',
          ({visible}, tokens) => {
            const panel = document.querySelector('dialog[open][aria-label="Usage"]');
            return visible(panel) && panel.innerText.includes(`Session · Not reported · ${tokens} tokens`);
          }, '17');
        await expectPage(contents, 'usable reset explains the invalid credential rather than offering a spend action',
          ({visible}, reason) => {
            const panel = document.querySelector('dialog[open][aria-label="Usage"]');
            return visible(panel) && panel.innerText.includes('2 saved resets, 1 usable now') &&
              panel.innerText.includes(reason) &&
              ![...panel.querySelectorAll('button')].some(button => button.textContent.includes('Use a reset'));
          }, 'no valid credential ID');
        return;
      }
      if (workspaceFocusOnly) return exerciseWorkspaceFocus(window, join(root, 'workspace-focus-smoke.json'));
      if (appearanceOnly || themeFallbackOnly) {
        const {webContents: contents} = window;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        contents.focus();
        await selectSession(contents, orchard, station);
        if (themeFallbackOnly) {
          const draft = 'Keep this unsent draft through theme fallback';
          await typeMessage(contents, draft);
          return exerciseThemeFallback(window, appData(), draft, tileUI);
        }
        return exerciseAppearance(contents, orchard, process.argv.includes('--appearance-relaunch'), tileUI);
      }
      if (steerOnly) return exerciseSteer(window);
      if (streamingOnly) return exerciseStreaming(window, () => transcriptReads);
      if (approvalKeysOnly) return exerciseApprovalKeys(window, {...tileUI, protocolFrames});
      if (approvalScopeOnly) {
        const {webContents: contents} = window;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.setContentSize(1280, 800);
        window.focus();
        contents.focus();
        return exerciseApprovalScope(contents, tileUI, process.argv.includes('--approval-scope-relaunch'));
      }
      if (process.argv.includes('--session-feedback-only')) return exerciseFeedback(window);
      if (process.argv.includes('--user-tile-restart')) {
        const contents = window.webContents;
        await once(contents, 'did-finish-load');
        assert.equal(contents.getURL(), renderer.href);
        window.focus();
        contents.focus();
        window.setContentSize(1280, 800);
        const saved = JSON.parse(await readFile(checkpoint, 'utf8'));
        const {original, backup} = restartTileScript(process.env, saved.scriptPath);
        await exerciseUserTileRestart(window, consent, tileUI, saved, () => rename(backup, original));
      } else {
        let instances;
        if (process.argv.includes('--user-tiles-only') || process.argv.includes('--themes-only')) {
          const contents = window.webContents;
          await once(contents, 'did-finish-load');
          assert.equal(contents.getURL(), renderer.href);
          window.focus();
          contents.focus();
          window.setContentSize(1280, 800);
          await selectSession(contents, orchard, station);
          if (process.argv.includes('--themes-only')) await exerciseAurora(window, {clickButton, expectPage, mouseClick, pressKey, screenshot});
          await clickButton(contents, 'Arrange layout', {pane: 'chat'});
          await clickButton(contents, 'Split vertically', 'menu');
          await clickButton(contents, 'Composer', 'menu');
          if (process.argv.includes('--themes-only')) {
            const draft = 'Keep this unsent draft while editing the theme';
            // The original inline composer can still be visible while the split is mounting.
            const input = await expectPage(contents, 'Message in the split Composer pane',
              ({composer, paneFor, point}) => paneFor('composer')?.contains(composer) && point(composer));
            mouseClick(contents, input);
            await typeMessage(contents, draft);
            await clickButton(contents, 'Open in a window', {pane: 'composer'});
            const detached = await waitFor(() => BrowserWindow.getAllWindows().find(other => other !== window), () => 'Missing detached composer');
            await exerciseTheme(window, detached, appData(), draft, {clickButton, expectPage, mouseClick, pressKey, screenshot});
            return;
          }
          instances = await exerciseUserTiles(window, BrowserWindow, consent, tileUI);
        } else {
          instances = await exercise(window, BrowserWindow, consent);
        }
        await writeFile(checkpoint, JSON.stringify(instances));
      }
    }
    app.disableHardwareAcceleration();
    const profile = join(root, 'electron');
    app.setPath('userData', profile);
    app.setPath('sessionData', profile);
    if (process.argv.includes('--second-launch')) {
      app.whenReady().then(() => app.exit(app.requestSingleInstanceLock() ? 1 : 0));
      return;
    }
    const notices = [];
    if (backgroundOnly) {
      // Replace the Electron boundary before loading main so it never probes support or sends a notification to the OS.
      const {Notification} = require('electron');
      assert.ok(Object.hasOwn(Notification.prototype, 'show'), 'Electron Notification.show must be patchable on its prototype');
      Notification.isSupported = () => true;
      Notification.prototype.show = function () {
        notices.push({title: this.title, body: this.body, at: performance.now()});
      };
    }
    // Keep the real renderer request filter, and enforce offline Chromium too.
    app.on('session-created', session => session.enableNetworkEmulation({offline: true}));
    let completed = false;
    app.on(notesCloseOnly ? 'will-quit' : 'before-quit', () => {
      if (!completed) fail(new Error('Desktop quit before the smoke completed'));
    });
    if (backgroundOnly && process.argv.includes('--hidden-quit')) {
      app.on('will-quit', () => {
        if (notices.length) fail(new Error('The notification opt-out did not hold through hidden quit'));
      });
    }
    app.on('browser-window-created', () => {
      assert.equal(Menu.getApplicationMenu(), null, 'Workspace windows must not acquire the stock Electron menu');
    });
    app.once('browser-window-created', (_event, window) => {
      void run(window).then(() => {
        if (notesCloseOnly) return; // The tested close path itself must exit.
        completed = true;
        if (backgroundOnly) return;
        if (workspaceFocusOnly) window.close();
        else app.quit();
      }, async error => {
        try {
          if (!processManagerOnly) await screenshot(window.webContents, 'failure');
        } catch (captureError) {
          console.error('Unable to capture smoke failure screenshot:', captureError);
        }
        fail(error);
      });
    });
    require('./dist/main.cjs');
  } catch (error) {
    fail(error);
  }
}

if (process.versions.electron) runInElectron();
else if (process.argv[2] === '--seed') await seed();
else await launch();