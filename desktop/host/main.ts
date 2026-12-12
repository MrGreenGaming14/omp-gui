import type {BusySendMode} from '../shared/preferences';
import {workspaceBranch} from './workspaceBranch';
import {createDetachedGestureGate} from './detachedGesture';
import {applyAppIdentity, handoffArguments, stableLauncher, windowAppDetails} from './appIdentity';
import { app, BrowserWindow, clipboard, dialog, ipcMain, Menu, Notification, session, shell, Tray, utilityProcess, type IpcMainInvokeEvent, type WebContents } from "electron";
import { randomUUID } from "node:crypto";
import { once } from "node:events";
import { constants, existsSync } from "node:fs";
import { mkdir, open, rename, rm } from "node:fs/promises";
import { createRequire } from "node:module";
import { isAbsolute, join, relative, sep } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import type {LayoutState, Tile} from '../shared/layout';
import type {DeliveryOutcome, HarnessChoice, SendOutcome} from '../shared/api';
import type {MermaidPreview} from '../shared/mermaid';
import type {DesktopHandle} from './feature-host';
import {
  assertRendererSender, MAX_LAYOUT_BYTES, parseHarnesses, parseSessionRows, parseStoredLayout,
  bridgeRequests, parseTileNode, parseTranscript, parseUserTileReview, parseUserTiles, RENDERER_URL_ARG, requests,
  NOTES_CLOSE_CHANNEL, SESSION_CHANGES_CHANNEL, SOURCE_RENDERER_ARG, SOURCE_RENDERER_CHANNEL, tileWindowPolicy,
} from "../shared/ipc";
import { resolveDataDir } from "./data-dir";
import {registerAccounts, type AccountsNative} from './accounts';
import {registerSessionControls, type SessionControlsNative} from './sessionControls';
import {registerSessionActivity, type SessionActivityNative} from './sessionActivity';
import {startSessionChanges, type SessionChangesNative} from './sessionChanges';
import {decisionNotices, systemNotifier, type DecisionNoticesNative} from './notifications';
import {registerVoice, type VoiceNative} from './voice';
import {registerUpdates, type UpdatesNative} from './updates';
import {registerUsage, type UsageNative} from './usage';
import {registerPreferences, type PreferencesNative} from './preferences';
import {registerProfiles, type ProfilesNative} from './profiles';
import {registerProcessManager, type ProcessManagerNative} from './processManager';
import {parseNoteProject, parseProjectNote} from '../shared/notes';
import {createNotesCloseGate} from './notesClose';
import {registerProjectTools, type ProjectToolsNative} from './projectTools';
import {localImagePath, type InspectedImage, type LocalImageStatus} from '../shared/localImage';
import {registerJam, type JamNative} from './jam';
import {registerProjects, type ProjectsNative} from './projects';
import {registerSessions, type SessionsNative} from './sessions';
import {startSessionInWorkspace, type SessionStartNative} from './sessionStart';
import {registerSurfaces, type SurfacesNative} from './surfaces';
import {SURFACE_DOCUMENT_EXTENSIONS, SURFACE_HTML_EXTENSIONS} from '../shared/surfaces';
import {registerTheme, type ThemeNative} from './theme';
import {PEERS_NATIVE_EXPORTS, registerPeers, type PeersNative} from './peers';
import {REMOTE_SHELL_NATIVE_EXPORTS, registerRemoteShell, type RemoteShellNative} from './remoteShell';
import {registerDomainScreens, type DomainScreensNative} from './domainScreens';
import {registerTools, TOOLS_NATIVE_EXPORTS, type ToolsNative} from './tools';

interface NativeBinding extends AccountsNative, DecisionNoticesNative, SessionActivityNative, SessionChangesNative, SessionControlsNative, SessionStartNative, VoiceNative, UpdatesNative, UsageNative, PreferencesNative, ProfilesNative, ProcessManagerNative, ProjectToolsNative, JamNative, ProjectsNative, SessionsNative, SurfacesNative, ThemeNative, PeersNative, RemoteShellNative, DomainScreensNative, ToolsNative {
  listSessions(dataDir: string): Promise<string>;
  listSessionPins(dataDir: string): Promise<string[]>;
  setSessionPinned(dataDir: string, id: string, pinned: boolean): Promise<void>;
  listProjectPins(dataDir: string): Promise<string[]>;
  setProjectPinned(dataDir: string, project: string, pinned: boolean): Promise<void>;
  renameProject(dataDir: string, from: string, to: string): Promise<void>;
  deleteProject(dataDir: string, project: string): Promise<void>;
  renameSession(dataDir: string, id: string, title: string): Promise<void>;
  moveSession(dataDir: string, id: string, project?: string): Promise<void>;
  deleteSession(dataDir: string, id: string): Promise<void>;
  transcript(dataDir: string, id: string): Promise<string>;
  renderMermaidPreview(source: string): Promise<MermaidPreview>;
  readFullOutput(dataDir: string, id: string, callId: string): Promise<string | null | undefined>;
  sentImage(dataDir: string, id: string, key: string): Promise<Buffer | null | undefined>;
  harnesses(dataDir: string): Promise<string>;
  reconnectSession(dataDir: string, id: string): Promise<void>;
  listNoteProjects(dataDir: string): Promise<string>;
  registerNoteFolder(dataDir: string, cwd: string): Promise<string>;
  loadProjectNote(dataDir: string, project: string): Promise<string>;
  saveProjectNote(dataDir: string, project: string, revision: string, text: string, shared: boolean): Promise<string>;
  send(dataDir: string, id: string, text: string, images?: Buffer[], mode?: BusySendMode, files?: {name: string; bytes: Buffer}[], turn?: string):
    Promise<Exclude<SendOutcome, {state: 'queued'}> | {state: 'queued'; rowId: string; delivery: Promise<DeliveryOutcome>}>;
  withdrawQueuedMessage(dataDir: string, id: string, rowId: string): Promise<void>;
  interrupt(dataDir: string, id: string): Promise<void>;
  answer(dataDir: string, id: string, decision: string, values: string[], reason: string): Promise<void>;
  userTiles(dataDir: string, revision: string | null): Promise<string | null | undefined>;
  userTilePreview(source: string, sessionRead: boolean): Promise<string>;
  saveUserTile(dataDir: string, definitionJson: string): Promise<void>;
  reviewUserTile(dataDir: string, id: string): Promise<string>;
  grantUserTile(dataDir: string, id: string, allow: boolean, reviewedJson?: string): Promise<void>;
  runUserTile(dataDir: string, instance: string, session: string | null, eventJson: string | null, revision: string): Promise<string>;
  probeSessionImage(dataDir: string, id: string, path: string): Promise<LocalImageStatus>;
  readSessionImage(dataDir: string, id: string, path: string): Promise<InspectedImage | null | undefined>;
  updatesAppHandoff(dataDir: string): Promise<string | null | undefined>;
  migrateLegacyData(dataDir: string): Promise<void>;
  initWorkload(): string | null;
  shutdownWorkload(): void;
  shutdown?(dataDir: string): Promise<void>;
}

function isRendererAsset(rawURL: string, rendererDir: string): boolean {
  try {
    const url = new URL(rawURL);
    if (url.protocol !== "file:" || url.hostname) return false;
    const path = relative(rendererDir, fileURLToPath(url));
    return path !== "" && path !== ".." && !path.startsWith(`..${sep}`) && !isAbsolute(path);
  } catch {
    return false;
  }
}

function restrictNavigation(contents: WebContents, reloadURL?: () => string | undefined): void {
  contents.on("will-frame-navigate", event => {
    if (!event.isMainFrame || event.url !== reloadURL?.()) event.preventDefault();
  });
  contents.on("will-redirect", (event) => event.preventDefault());
  contents.on("will-attach-webview", (event) => event.preventDefault());
}

async function loadLayout(path: string): Promise<LayoutState | null> {
  try {
    const file = await open(path, constants.O_RDONLY | constants.O_NONBLOCK | constants.O_NOFOLLOW);
    try {
      const stat = await file.stat();
      if (!stat.isFile() || stat.size === 0 || stat.size > MAX_LAYOUT_BYTES) return null;
      const bytes = Buffer.allocUnsafe(stat.size + 1);
      let length = 0;
      while (length < bytes.length) {
        const { bytesRead } = await file.read(bytes, length, bytes.length - length);
        if (!bytesRead) break;
        length += bytesRead;
      }
      return length === bytes.length ? null : parseStoredLayout(bytes.subarray(0, length));
    } finally {
      await file.close();
    }
  } catch (error) {
    if ((error as NodeJS.ErrnoException).code !== "ENOENT") {
      console.warn("Unable to read the Electron layout:", error);
    }
    return null;
  }
}

async function saveLayout(dataDir: string, path: string, layout: LayoutState): Promise<void> {
  await mkdir(dataDir, { recursive: true, mode: 0o700 });
  const temp = `${path}.${randomUUID()}.tmp`;
  const file = await open(temp, "wx", 0o600);
  try {
    try {
      await file.writeFile(JSON.stringify(layout));
      await file.sync();
    } finally {
      await file.close();
    }
    await rename(temp, path);
  } catch (error) {
    await rm(temp, { force: true });
    throw error;
  }
}

function failStartup(error: unknown): void {
  console.error("Unable to start Oh My GUI Desktop:", error);
  app.exit(1);
}

async function start(): Promise<void> {
  if (!app.requestSingleInstanceLock()) {
    app.quit();
    return;
  }
  Menu.setApplicationMenu(null);
  const rendererDir = join(__dirname, "renderer");
  const entryURL = pathToFileURL(join(rendererDir, "index.html"));
  // Electron cannot load the .ico window icon on Linux, where the packaged
  // binary's own resource is used instead.
  const windowIcon = process.platform === "win32" ? join(__dirname, "assets", "omp.ico") : undefined;
  if (entryURL.hostname) throw new Error("The desktop package must be on a local filesystem");
  const devEntry = join(__dirname, '..', 'dev.mjs');
  const source = !app.isPackaged && process.defaultApp && existsSync(devEntry);
  let server: Electron.UtilityProcess | undefined;
  let devHost: string | undefined;
  let expectedURL = entryURL.href;
  let switching = false;

  function selectRenderer(port?: number) {
    devHost = port ? `127.0.0.1:${port}` : undefined;
    expectedURL = devHost ? `http://${devHost}/dev.html` : entryURL.href;
  }

  function stopRefresh() {
    const child = server;
    server = undefined;
    selectRenderer();
    child?.kill();
  }

  async function startRefresh() {
    // Only a fixed, checkout-local entry point can start the watcher. Vite is
    // isolated from the main process and released completely when switched off.
    const child = utilityProcess.fork(devEntry, [], {serviceName: 'Fast Refresh'});
    server = child;
    const stopped = new AbortController();
    child.once('exit', () => {
      stopped.abort();
      if (server !== child) return;
      server = undefined;
      if (!devHost) return;
      selectRenderer();
      if (quitState === 'running' && mainWindow && !mainWindow.isDestroyed()) {
        void mainWindow.loadURL(expectedURL).catch(failStartup);
      }
    });
    const signal = AbortSignal.any([stopped.signal, AbortSignal.timeout(15_000)]);
    const [port] = await once(child, 'message', {signal}).catch(cause => {
      throw new Error('Fast Refresh could not start. Check your desktop dependencies.', {cause});
    });
    if (server !== child || !Number.isInteger(port) || port < 1 || port > 65535) {
      throw new Error('Invalid Fast Refresh server port.');
    }
    selectRenderer(port);
  }
  const dataDir = resolveDataDir();
  const layoutPath = join(dataDir, "electron-layout.json");
  const backgroundFlag = join(dataDir, "electron-keep-running");
  let background = existsSync(backgroundFlag);
  let tray: Tray | undefined;
  let trayHintShown = false;
  let saved = Promise.resolve();
  const requireNative = createRequire(__filename);
  // Local Electron builds keep the companion with the addon, not with the Electron runtime.
  const bridgePath = join(__dirname, '..', 'native', process.platform === 'win32' ? 'omgui-bridge.exe' : 'omgui-bridge');
  if (!process.env.OMGUI_LSP_BRIDGE && existsSync(bridgePath)) process.env.OMGUI_LSP_BRIDGE = bridgePath;
  const native = requireNative(join(__dirname, "..", "native", "omgui_app.node")) as NativeBinding;
  for (const method of [
    "listSessions", "watchSessionChanges", "listSessionPins", "setSessionPinned", "transcript", "readFullOutput", "harnesses", "startSession", "send",
    "sessionTimeline",
    "renderMermaidPreview",
    "reconnectSession",
    "listProjectPins", "setProjectPinned", "renameSession", "moveSession", "deleteSession", "projectSessionFolder",
    "renameProject", "deleteProject", "repairProjectFolder",
    "sessionExportExtension", "exportSession", "importSession",
    "listProjects", "projectOverview", "createProject", "setProjectFolder", "saveProjectSettings", "setProjectSessionIncluded",
    "profilesSnapshot", "profilesSwitch", "profilesCreate", "profilesRename", "profilesDelete", "profilesSaveLayout",
    "profilesExport", "profilesImport", "profilesActiveFolder", "profilesSaveButton", "profilesDeleteButton", "profilesSaveBar",
    "profilesPrepareButton", "profilesRunButtonShell", "profilesFinishButton",
    "interrupt", "answer",
    "pendingDecisionNotices",
    "probeSessionImage", "readSessionImage", "updatesAppHandoff", "migrateLegacyData", "initWorkload", "shutdownWorkload",
    "surfacesSnapshot", "surfacesOpenUrl", "surfacesOpenFile", "surfacesConnect", "surfacesOpenAvailable", "surfacesClose",
    "surfacesSetCapture", "surfacesFrame", "surfacesRelease", "surfacesInput", "surfacesDocument", "surfacesPage",
    "surfacesLinkUrl",
    ...PEERS_NATIVE_EXPORTS, ...REMOTE_SHELL_NATIVE_EXPORTS,
    ...TOOLS_NATIVE_EXPORTS,
  ] as const) {
    if (typeof native[method] !== "function") throw new Error(`Native binding does not export ${method}`);
  }
  await native.migrateLegacyData(dataDir);
  // A shortcut may still point at the initial install. Electron's relaunch
  // helper waits until this process exits and releases the instance lock.
  function relaunch(executable: string) {
    app.relaunch({execPath: executable, args: handoffArguments(process.argv.slice(1), launcher)});
    app.quit();
  }
  if (app.isPackaged) {
    const installed = await native.updatesAppHandoff(dataDir).catch(error => {
      console.error("Unable to start the installed desktop update; using this build:", error);
      return null;
    });
    if (installed) {
      relaunch(installed);
      return;
    }
  }
  const workloadWarning = native.initWorkload();
  if (workloadWarning) console.warn(workloadWarning);

  let quitState: "running" | "stopping" | "stopped" = "running";
  let restartExecutable: string | undefined;
  let mainWindow: BrowserWindow | undefined;
  const notesClose = createNotesCloseGate();
  function sendNotesClose(window: BrowserWindow, id: number): void {
    window.webContents.send(NOTES_CLOSE_CHANNEL, id);
  }
  function resetNotesClose(): void {
    if (notesClose.setReady(false)) restartExecutable = undefined;
  }
  let closingApproved = false;
  let notificationFailed = false;
  function reportNotificationFailure(error: unknown) {
    if (notificationFailed) return;
    notificationFailed = true;
    console.warn("System notifications are unavailable:", error);
  }
  const notify = systemNotifier(({title, body}) => {
    try {
      if (!Notification.isSupported()) return;
      const notification = new Notification({title, body});
      notification.on("failed", (_event, error) => reportNotificationFailure(error));
      notification.on("click", reopen);
      notification.show();
    } catch (error) {
      reportNotificationFailure(error);
    }
  });
  const updateDecisionNotices = notify && decisionNotices(native, dataDir, () => {
    if (quitState !== "running" || !mainWindow || mainWindow.isDestroyed()) return false;
    return (background && !mainWindow.isVisible()) || !BrowserWindow.getFocusedWindow();
  }, notify, error => console.warn("Unable to read pending decision notifications:", error));
  const sessionChanges = startSessionChanges(native, dataDir, message => {
    if (mainWindow && !mainWindow.isDestroyed() && quitState === "running") {
      const contents = mainWindow.webContents;
      if (!contents.isDestroyed() && contents.mainFrame?.url === expectedURL) {
        contents.send(SESSION_CHANGES_CHANNEL, message);
      }
    }
    if (quitState === "running") return updateDecisionNotices?.(message.changes);
  });
  const shutdown = native.shutdown;
  app.on("before-quit", (event) => {
    if (quitState === "stopped") return;
    event.preventDefault();
    if (quitState === "stopping") return;
    const window = mainWindow;
    if (window && !window.isDestroyed() && !closingApproved &&
        notesClose.request('quit', id => sendNotesClose(window, id))) return;
    beginQuit();
  });

  function beginQuit(): void {
    quitState = "stopping";
    tray?.destroy();
    stopRefresh();
    sessionChanges.stop();
    void (async () => {
      try {
        await saved;
        await shutdown?.(dataDir);
      } catch (error) {
        console.error("Unable to shut down Oh My GUI Desktop:", error);
        app.exit(1);
        return;
      } finally {
        native.shutdownWorkload();
      }
      quitState = "stopped";
      if (restartExecutable) relaunch(restartExecutable);
      else app.quit();
    })();
  }

  const rendererSession = session.fromPartition("omgui-desktop", { cache: false });
  rendererSession.setPermissionCheckHandler(() => false);
  rendererSession.setDevicePermissionHandler(() => false);
  rendererSession.on("will-download", (event) => event.preventDefault());
  rendererSession.webRequest.onBeforeRequest(({ url, resourceType, webContentsId }, callback) => {
    const isMainWindow = webContentsId !== undefined && webContentsId === mainWindow?.webContents.id;
    const allowed = resourceType === "mainFrame"
      ? url === expectedURL && (webContentsId === undefined || isMainWindow)
      : (isMainWindow ? resourceType !== "subFrame" : resourceType === "stylesheet" || resourceType === "font") &&
        (devHost
          ? url.startsWith(`http://${devHost}/`) ||
            (resourceType === "webSocket" && url.startsWith(`ws://${devHost}/`))
          : isRendererAsset(url, rendererDir));
    callback({ cancel: !allowed });
  });

  function requireMainWindow(event: Pick<IpcMainInvokeEvent, "sender" | "senderFrame">): BrowserWindow {
    const window = mainWindow;
    if (!window || window.isDestroyed()) throw new Error("Unauthorized desktop IPC sender");
    const contents = window.webContents;
    const frame = event.senderFrame;
    assertRendererSender(!contents.isDestroyed() && event.sender === contents && frame === contents.mainFrame,
      frame?.url, expectedURL);
    if (quitState !== "running") throw new Error("Oh My GUI Desktop is shutting down");
    return window;
  }

  const handle: DesktopHandle = (request, run) => {
    ipcMain.handle(request.channel, (event, ...args: unknown[]) => {
      const window = requireMainWindow(event);
      return run(window, ...request.parse(args));
    });
  };
  if (source) {
    handle(bridgeRequests.toggleFastRefresh, async window => {
      if (switching) throw new Error('Fast Refresh is already switching.');
      switching = true;
      try {
        const action = devHost ? 'Disable' : 'Enable';
        const {response} = await dialog.showMessageBox(window, {
          type: 'question', message: `${action} Fast Refresh?`,
          detail: 'This reloads the window and discards unsaved drafts and notes. Running tasks continue.',
          buttons: ['Cancel', `${action} and reload`], defaultId: 0, cancelId: 0,
        });
        if (response !== 1 || window.isDestroyed() || quitState !== 'running') return;
        if (devHost) stopRefresh();
        else await startRefresh();
        if (!window.isDestroyed() && quitState === 'running') await window.loadURL(expectedURL);
      } catch (error) {
        stopRefresh();
        if (!window.isDestroyed() && quitState === 'running' && window.webContents.getURL() !== expectedURL) {
          await window.loadURL(expectedURL);
        }
        throw error;
      } finally {
        switching = false;
      }
    });
  }
  registerAccounts(handle, native, dataDir, {
    openExternal: url => shell.openExternal(url),
    writeClipboard: text => clipboard.writeText(text),
  });
  registerSessionControls(handle, native, dataDir);
  registerSessionActivity(handle, native, dataDir, chooseExecutable);
  const takeMicrophone = registerVoice(handle, native, dataDir);
  rendererSession.setPermissionRequestHandler((contents, permission, callback, details) => {
    callback(permission === 'media' && contents === mainWindow?.webContents &&
      details.isMainFrame && details.requestingUrl === expectedURL && 'mediaTypes' in details &&
      details.mediaTypes?.length === 1 && details.mediaTypes[0] === 'audio' && takeMicrophone(contents));
  });
  registerUpdates(handle, native, dataDir, executable => {
    restartExecutable = executable;
    app.quit();
  });
  registerUsage(handle, native, dataDir);
  const preferencesProject = registerPreferences(handle, native, dataDir);
  registerDomainScreens(handle, native, dataDir, preferencesProject, (window, options) => dialog.showMessageBox(window, options));
  const profiles = registerProfiles(handle, native, dataDir, folder => shell.openPath(folder), {
    showSaveDialog: (window, options) => dialog.showSaveDialog(window, options),
    showOpenDialog: (window, options) => dialog.showOpenDialog(window, options),
    showMessageBox: (window, options) => dialog.showMessageBox(window, options),
  }, () => quitState !== "running");
  registerProcessManager(handle, native, dataDir, dialog, () => quitState !== 'running');
  registerTools(handle, native, dataDir, url => shell.openExternal(url));
  const bindWindowTheme = registerTheme(handle, native, dataDir);
  registerJam(handle, native, dataDir);
  registerSessions(handle, native, dataDir, () => quitState !== "running");
  registerProjects(handle, native, dataDir, (window) => chooseFolder(window));
  const bindProjectTools = registerProjectTools(handle, native, dataDir);
  registerSurfaces(handle, native, dataDir, {
    chooseFile: window => chooseSurfaceFile(window),
    openExternal: url => shell.openExternal(url),
  });
  registerPeers(handle, native, dataDir, {
    chooseFolder: window => chooseFolder(window, "Choose a folder to share"),
    openExternal: url => shell.openExternal(url),
    writeClipboard: text => clipboard.writeText(text),
  });
  registerRemoteShell(handle, native, dataDir);
  // Start the peer node at launch so peers can reach
  // what this node shares before anyone opens a Peers tile.
  void native.peersSnapshot(dataDir).catch(error => console.warn("The peer endpoint didn't start:", error));

  // The IPC parser already checked the destination in both preload and main.
  // Decode here so native receives only a pathname, never a URL or a renderer-supplied root.
  handle(requests.probeSessionImage, async (_window, id, destination) =>
    native.probeSessionImage(dataDir, id, localImagePath(destination, process.platform === 'win32')).catch(() => 'disallowed' as const));
  handle(requests.readSessionImage, async (_window, id, destination) =>
    (await native.readSessionImage(dataDir, id, localImagePath(destination, process.platform === 'win32')).catch(() => null)) ?? null);

  handle(requests.listNoteProjects, async () => {
    const projects: unknown = JSON.parse(await native.listNoteProjects(dataDir));
    if (!Array.isArray(projects)) throw new TypeError('Invalid native project list');
    return projects.map(parseNoteProject);
  });
  handle(requests.loadProjectNote, async (_window, project) =>
    parseProjectNote(JSON.parse(await native.loadProjectNote(dataDir, project))));
  handle(requests.saveProjectNote, async (_window, project, revision, text, shared) =>
    parseProjectNote(JSON.parse(await native.saveProjectNote(dataDir, project, revision, text, shared))));
  handle(requests.answerNotesClose, async (window, id, answer) => {
    switch (notesClose.answer(id, answer)) {
      case 'prompt':
        if (window.isMinimized()) window.restore();
        window.show();
        window.focus();
        break;
      case 'cancel':
        restartExecutable = undefined;
        break;
      case 'quit':
        beginQuit();
        break;
      case 'close':
        closingApproved = true;
        window.close();
        break;
    }
  });

  handle(requests.listSessions, async () => parseSessionRows(await native.listSessions(dataDir)));
  handle(bridgeRequests.sessionChangesSnapshot, async () => sessionChanges.snapshot());
  handle(requests.listSessionPins, () => native.listSessionPins(dataDir));
  handle(requests.setSessionPinned, (_window, id, pinned) => native.setSessionPinned(dataDir, id, pinned));
  handle(requests.listProjectPins, () => native.listProjectPins(dataDir));
  handle(requests.setProjectPinned, (_window, project, pinned) => native.setProjectPinned(dataDir, project, pinned));
  handle(requests.renameProject, (_window, from, to) => native.renameProject(dataDir, from, to));
  handle(requests.deleteProject, (_window, project) => native.deleteProject(dataDir, project));
  handle(requests.renameSession, (_window, id, title) => native.renameSession(dataDir, id, title));
  handle(requests.moveSession, (_window, id, project) => native.moveSession(dataDir, id, project ?? undefined));
  handle(requests.deleteSession, (_window, id) => native.deleteSession(dataDir, id));
  handle(requests.transcript, async (_window, id) => {
    const view = parseTranscript(await native.transcript(dataDir, id));
    if (view.cwd) view.branch = await workspaceBranch(view.cwd);
    return view;
  });
  handle(requests.renderMermaidPreview, (_window, source) => native.renderMermaidPreview(source));
  handle(requests.copyFullOutput, async (_window, id, callId) => {
    const text = await native.readFullOutput(dataDir, id, callId);
    if (text == null) return {status: 'unavailable'} as const;
    await clipboard.writeText(text);
    return {status: 'copied'} as const;
  });
  handle(requests.sentImage, async (_window, id, key) => (await native.sentImage(dataDir, id, key)) ?? null);
  // Share only an in-flight probe; later calls must see settings and executable changes.
  let harnesses: Promise<HarnessChoice[]> | undefined;
  handle(requests.harnesses, () => harnesses ??= native.harnesses(dataDir).then(parseHarnesses).finally(() => { harnesses = undefined; }));
  handle(requests.reconnectSession, (_window, id) => native.reconnectSession(dataDir, id));
  const deliveries = new WeakMap<BrowserWindow, Map<string, {
    session: string; rowId: string; outcome: Promise<DeliveryOutcome>; claimed: boolean;
  }>>();
  handle(requests.send, async (window, id, text, images = undefined, mode = undefined, files = undefined, turn = undefined): Promise<SendOutcome> => {
    const result = await native.send(dataDir, id, text,
      images?.map(image => Buffer.from(image.buffer, image.byteOffset, image.byteLength)), mode,
      files?.map(file => ({name: file.name, bytes: Buffer.from(file.bytes.buffer, file.bytes.byteOffset, file.bytes.byteLength)})), turn);
    if (result.state !== 'queued') return result;
    const receipt = randomUUID();
    let pending = deliveries.get(window);
    if (!pending) deliveries.set(window, pending = new Map());
    const outcome = result.delivery.catch((): DeliveryOutcome => ({
      state: 'unconfirmed', message: 'The delivery receipt was lost.',
    }));
    pending.set(receipt, {session: id, rowId: result.rowId, outcome, claimed: false});
    return {state: 'queued', receipt, rowId: result.rowId};
  });
  handle(requests.awaitDelivery, async (window, id, receipt): Promise<DeliveryOutcome> => {
    const pending = deliveries.get(window);
    const delivery = pending?.get(receipt);
    if (!pending || delivery?.session !== id || delivery.claimed) {
      throw new Error('This delivery receipt is not available for the session.');
    }
    delivery.claimed = true;
    try {
      return await delivery.outcome;
    } finally {
      pending.delete(receipt);
    }
  });
  handle(requests.withdrawQueuedMessage, async (window, id, receipt) => {
    const delivery = deliveries.get(window)?.get(receipt);
    if (delivery?.session !== id) throw new Error('Queued message can no longer be withdrawn');
    await native.withdrawQueuedMessage(dataDir, id, delivery.rowId);
    // The native receipt settles only after staged attachments have been cleaned up.
    await delivery.outcome;
  });
  handle(requests.interrupt, (_window, id) => native.interrupt(dataDir, id));
  handle(requests.answer, (_window, id, decision, values, reason) => native.answer(dataDir, id, decision, values, reason));
  handle(requests.backgroundMode, async () => {
    await saved;
    return background;
  });
  handle(requests.setBackgroundMode, (_window, enabled) => {
    // Serialize the opt-in marker with layout saves so Quit waits for both.
    const write = saved.then(async () => {
      if (background === enabled) return;
      if (enabled) {
        await mkdir(dataDir, {recursive: true, mode: 0o700});
        await (await open(backgroundFlag, 'wx', 0o600)).close();
      } else {
        await rm(backgroundFlag, {force: true});
      }
      background = enabled;
      updateTray();
    });
    saved = write.catch(() => {});
    return write;
  });
  handle(requests.quitApp, async () => app.quit());
  handle(requests.loadLayout, async () => {
    await saved;
    return loadLayout(layoutPath);
  });
  handle(requests.saveLayout, (_window, layout) => {
    const write = saved.then(() => saveLayout(dataDir, layoutPath, layout));
    saved = write.catch(() => {}); // A failed write must not stop later saves.
    return write;
  });

  handle(requests.userTiles, async (_window, revision) => {
    const catalog = await native.userTiles(dataDir, revision);
    return catalog == null ? null : parseUserTiles(catalog);
  });
  handle(requests.userTilePreview, async (_window, source, sessionRead) =>
    parseTileNode(await native.userTilePreview(source, sessionRead)));
  handle(requests.saveUserTile, (_window, definition) => native.saveUserTile(dataDir, JSON.stringify(definition)));
  handle(requests.runUserTile, async (_window, instance, selectedSession, event, revision) =>
    parseTileNode(await native.runUserTile(dataDir, instance, selectedSession, event === null ? null : JSON.stringify(event), revision)));

  let reviewingUserTile = false;
  handle(requests.grantUserTile, async (window, id, allow) => {
    if (!allow) return native.grantUserTile(dataDir, id, false);
    if (reviewingUserTile) throw new Error("A user tile permission is already being reviewed");
    reviewingUserTile = true;
    try {
      const frame = window.webContents.mainFrame;
      const reviewed = await native.reviewUserTile(dataDir, id);
      const definition = parseUserTileReview(reviewed);
      if (definition.id !== id || !definition.sessionRead) {
        throw new Error("This user tile does not request session transcript access");
      }
      if (definition.granted || quitState !== "running" || window.isDestroyed()) return;
      requireMainWindow({ sender: window.webContents, senderFrame: frame });

      const title = definition.title.replace(/[\p{Cc}\p{Cf}\p{Zl}\p{Zp}]/gu, " ");
      const { response } = await dialog.showMessageBox(window, {
        type: "warning",
        title: "Allow session transcript access?",
        message: `Allow “${title}” (${id}) to read the selected session’s transcript?`,
        detail: "This read-only permission applies to the current script. Changing the script requires a new grant.",
        buttons: ["Cancel", "Allow"],
        defaultId: 0,
        cancelId: 0,
        noLink: true,
      });
      if (response !== 1 || quitState !== "running" || window.isDestroyed()) return;
      requireMainWindow({ sender: window.webContents, senderFrame: frame });
      // Only the store can match the opaque review to the definition it grants.
      await native.grantUserTile(dataDir, id, true, reviewed);
    } finally {
      reviewingUserTile = false;
    }
  });

  let choosingFolder = false;
  async function chooseExecutable(window: BrowserWindow, harness: string): Promise<string | null> {
    const frame = window.webContents.mainFrame;
    const { canceled, filePaths: [executable] } = await dialog.showOpenDialog(window, {
      title: `Choose the ${harness} program`,
      properties: ["openFile"],
    });
    if (canceled || !executable || quitState !== "running" || window.isDestroyed()) return null;
    requireMainWindow({ sender: window.webContents, senderFrame: frame });
    return executable;
  }

  async function chooseSurfaceFile(window: BrowserWindow): Promise<string | null> {
    const frame = window.webContents.mainFrame;
    const { canceled, filePaths: [path] } = await dialog.showOpenDialog(window, {
      title: "Open a file as a surface",
      properties: ["openFile"],
      filters: [
        { name: "Documents and pages", extensions: [...SURFACE_DOCUMENT_EXTENSIONS, ...SURFACE_HTML_EXTENSIONS] },
      ],
    });
    if (canceled || !path || quitState !== "running" || window.isDestroyed()) return null;
    requireMainWindow({ sender: window.webContents, senderFrame: frame });
    return path;
  }

  async function chooseFolder(window: BrowserWindow, title = "Choose a project folder"): Promise<string | null> {
    if (choosingFolder) throw new Error("A folder is already being selected");
    choosingFolder = true;
    try {
      const frame = window.webContents.mainFrame;
      const { canceled, filePaths: [cwd] } = await dialog.showOpenDialog(window, {
        title,
        properties: ["openDirectory"],
      });
      if (canceled || !cwd || quitState !== "running" || window.isDestroyed()) return null;
      requireMainWindow({ sender: window.webContents, senderFrame: frame });
      return cwd;
    } finally {
      choosingFolder = false;
    }
  }

  handle(requests.chooseNoteProject, async (window) => {
    const cwd = await chooseFolder(window);
    return cwd === null ? null : parseNoteProject(await native.registerNoteFolder(dataDir, cwd));
  });

  let startingSession = false;
  handle(requests.startSession, async (window, harness, choices = undefined, project = undefined) => {
    if (startingSession) throw new Error("A new session is already being started");
    startingSession = true;
    try {
      const frame = window.webContents.mainFrame;
      return await startSessionInWorkspace(native, dataDir, {
        authorized() {
          if (quitState !== "running" || window.isDestroyed()) return false;
          requireMainWindow({sender: window.webContents, senderFrame: frame});
          return true;
        },
        choose: title => chooseFolder(window, title),
        async confirmRepair(options) {
          const {response} = await dialog.showMessageBox(window, {
            ...options,
            type: "warning",
            buttons: ["Cancel", "Choose replacement…"],
            defaultId: 0,
            cancelId: 0,
            noLink: true,
          });
          return response === 1;
        },
      }, harness, choices, project);
    } finally {
      startingSession = false;
    }
  });

  const rendererWebPreferences = {
    session: rendererSession,
    sandbox: true,
    contextIsolation: true,
    nodeIntegration: false,
    webSecurity: true,
    webviewTag: false,
    devTools: false,
    spellcheck: false,
  };

  async function openWindow(): Promise<void> {
    const window = new BrowserWindow({
      width: 1440,
      height: 900,
      minWidth: 360,
      minHeight: 280,
      icon: windowIcon,
      ...(process.platform === "linux" && {titleBarStyle: "hidden", titleBarOverlay: true}),
      webPreferences: {
        ...rendererWebPreferences,
        preload: join(__dirname, "preload.cjs"),
        additionalArguments: [source ? SOURCE_RENDERER_ARG : `${RENDERER_URL_ARG}${expectedURL}`],
      },
    });
    if (appDetails) window.setAppDetails(appDetails);
    mainWindow = window;
    profiles.watchWindow(window);
    bindWindowTheme(window, false);
    bindProjectTools(window);
    let dismissed = false;
    window.on("show", () => { dismissed = false; });
    window.on("close", event => {
      if (quitState === "stopped" || closingApproved) return;
      // Detached tiles are portals: destroying their opener also destroys them.
      // Hiding keeps the same renderer, drafts and pending decisions alive.
      if (quitState === "running" && (background || detached.size > 0)) {
        event.preventDefault();
        dismissed = true;
        window.hide();
        if (background && tray && notify && !trayHintShown) {
          trayHintShown = true;
          notify({title: "OMGUI is still running in the system tray", body: ""});
        }
        return;
      }
      if (quitState === "stopping" || notesClose.request('close', id => sendNotesClose(window, id))) {
        event.preventDefault();
      }
    });
    window.on("closed", () => {
      resetNotesClose();
      closingApproved = false;
      mainWindow = undefined;
    });
    const contents = window.webContents;
    restrictNavigation(contents, () => devHost ? expectedURL : undefined);
    if (source) {
      contents.ipc.on(SOURCE_RENDERER_CHANNEL, event => {
        try {
          requireMainWindow(event);
          event.returnValue = expectedURL;
        } catch {
          event.returnValue = null;
        }
      });
    }
    contents.on("render-process-gone", resetNotesClose);
    contents.on("did-start-navigation", details => {
      if (details.isMainFrame && !details.isSameDocument) resetNotesClose();
    });
    const readiness = bridgeRequests.notesCloseReady;
    contents.ipc.on(readiness.channel, (event, ...args: unknown[]) => {
      let registered = false;
      try {
        requireMainWindow(event);
        const [ready] = readiness.parse(args);
        if (ready) notesClose.setReady(true);
        else resetNotesClose();
        registered = true;
      } catch {
        // A readiness flag is only accepted from the authenticated main frame.
      }
      event.returnValue = registered;
    });
    const popupPolicy = tileWindowPolicy();
    const detached = new Set<Tile>();
    const detachedGesture = createDetachedGestureGate();
    let detachedUserTiles = 0;
    const authorize = bridgeRequests.authorizeTileWindow;
    contents.ipc.on(authorize.channel, (event, ...args: unknown[]) => {
      let frameName: string | null = null;
      try {
        requireMainWindow(event);
        const [tile] = authorize.parse(args);
        if (!detached.has(tile)) frameName = popupPolicy.authorize(tile, randomUUID(), performance.now());
      } catch {
        // Reject unauthenticated or malformed requests without issuing a name.
      }
      event.returnValue = frameName;
    });
    const detachedGestureRequest = bridgeRequests.detachedGesture;
    contents.ipc.on(detachedGestureRequest.channel, (event, ...args: unknown[]) => {
      let granted = false;
      try {
        requireMainWindow(event);
        const [action] = detachedGestureRequest.parse(args);
        granted = detachedGesture.authorize(action);
      } catch {
        // Reject unauthenticated or malformed requests without lending a gesture.
      }
      event.returnValue = granted;
    });
    contents.setWindowOpenHandler((details) => {
      const tile = popupPolicy.take(details, performance.now());
      if (!tile || detached.has(tile) || quitState !== "running" || contents.mainFrame.url !== expectedURL) {
        return { action: "deny" };
      }
      return {
        action: "allow",
        overrideBrowserWindowOptions: {
          width: 620,
          height: 600,
          minWidth: 320,
          minHeight: 240,
          icon: windowIcon,
          webPreferences: rendererWebPreferences,
        },
        createWindow: (options) => {
          // Electron has already created this about:blank WebContents in the
          // opener's partition. Attach controls before returning it to Chromium.
          const child = new BrowserWindow(options);
          if (appDetails) child.setAppDetails(appDetails);
          bindWindowTheme(child, true);
          const childContents = child.webContents;
          restrictNavigation(childContents);
          childContents.setWindowOpenHandler(() => ({ action: "deny" }));
          detached.add(tile);
          detachedGesture.attach(child, tile);
          const userTile = tile.startsWith("user:");
          // Detached tile content is a portal owned by the workspace renderer.
          // Keep live updates running when only a detached window is visible.
          if (userTile && ++detachedUserTiles === 1) contents.setBackgroundThrottling(false);
          child.on("closed", () => {
            detached.delete(tile);
            if (userTile && --detachedUserTiles === 0 && !contents.isDestroyed()) contents.setBackgroundThrottling(true);
            if (dismissed && !background && !detached.size && quitState === "running") window.close();
          });
          return childContents;
        },
      };
    });
    await window.loadURL(expectedURL);
  }

  function reopen() {
    if (quitState !== "running") return;
    if (!mainWindow) { void openWindow().catch(failStartup); return; }
    if (mainWindow.isMinimized()) mainWindow.restore();
    mainWindow.show();
    mainWindow.focus();
  }
  function updateTray() {
    if (!background || quitState !== "running") {
      tray?.destroy();
      tray = undefined;
      return;
    }
    try {
      tray = new Tray(windowIcon ?? join(__dirname, "assets", "tray.png"));
      tray.setToolTip("Oh My GUI");
      tray.setContextMenu(Menu.buildFromTemplate([
        {label: "Open Oh My GUI", click: reopen},
        {label: "Quit", click: () => app.quit()},
      ]));
      tray.on("click", reopen);
    } catch (error) {
      tray?.destroy();
      tray = undefined;
      console.warn("Tray unavailable; launch Oh My GUI again to reopen it.", error);
    }
  }
  app.on("second-instance", reopen);
  app.on("activate", reopen);
  updateTray();
  if (source && process.argv.includes('--omgui-fast-refresh')) await startRefresh();
  await openWindow();
}

// Windows groups taskbar buttons and pins by AppUserModelID. A shortcut that
// carries this ID joins the running window even when the updater hands off to
// a different versioned executable path.
applyAppIdentity(app, process.platform);

// A pin records the command and icon of the window it was created from. Track
// the installed launcher so a handed-off build pins that path, not its own
// versioned folder, and forward it to later hand-offs.
const launcher = stableLauncher(process.execPath, process.argv.slice(1));
// An unpackaged run is Electron's own executable plus a script path; pinning
// it would record a command that does not start OMGUI.
const appDetails = app.isPackaged ? windowAppDetails(process.platform, process.execPath, launcher) : undefined;

app.on("window-all-closed", () => {
  if (process.platform !== "darwin") app.quit();
});
void app.whenReady().then(start).catch(failStartup);
