import type { IpcRenderer, IpcRendererEvent } from 'electron';
import type { OmguiApi } from '../shared/api';
import { DETACHED_GESTURE_ACTIONS } from '../shared/detachedGesture';
import {features} from '../shared/features';
import {
  bridgeRequests, isNotesCloseId, NOTES_CLOSE_CHANNEL, RENDERER_URL_ARG, requests, SESSION_CHANGES_CHANNEL,
  type AsyncApi, type SessionChangesMessage,
} from '../shared/ipc';

const operations = {...requests, ...features};
type GestureReasons = Partial<Record<keyof AsyncApi, string>>;
const workload = 'Controlling a workload requires a user gesture.';
const surface = 'Opening or closing a surface requires a user gesture.';
const tools = 'Changing tools requires a user gesture.';

// These operations must see activation in the main document itself.
const activationRequired: GestureReasons = {
  voiceStart: 'Starting live voice requires a user gesture.',
  terminalStart: 'Using the local shell requires a user gesture.',
  terminalSubmit: 'Using the local shell requires a user gesture.',
  accountsLoginOpenUrl: 'Opening a sign-in link in your browser requires a user gesture.',
  accountsLoginCopyUrl: 'Copying a sign-in link requires a user gesture.',
  accountsSignOut: 'Signing out requires a user gesture.',
  harnessesChooseExecutable: 'Changing a harness program requires a user gesture.',
  harnessesResetExecutable: 'Changing a harness program requires a user gesture.',
  processManagerInterrupt: workload, processManagerPause: workload, processManagerResume: workload,
  processManagerRequestStop: workload, processManagerConfirmStop: workload,
  importSession: 'Importing a session requires a user gesture.',
  exportSession: 'Exporting a session requires a user gesture.',
  chooseProjectFolder: 'Choosing a project folder requires a user gesture.',
  setProjectFolder: 'Changing a project folder requires a user gesture.',
  deleteSession: 'Deleting a session requires a user gesture.',
  copyFullOutput: 'Copying the full output requires a user gesture.',
  setBackgroundMode: 'Changing background mode requires a user gesture.',
  quitApp: 'Quitting requires a user gesture.',
  readSessionImage: 'Opening a local image requires a user gesture.',
  chooseNoteProject: 'Choosing a project folder requires a user gesture.',
};

// Main must additionally authorize borrowing a detached tile's input for this exact action.
const gestureRequired: GestureReasons = {
  processManagerRustTrust: 'Changing Rust sharing trust requires a user gesture.',
  processManagerRustRevoke: 'Changing Rust sharing trust requires a user gesture.',
  surfacesOpenUrl: surface, surfacesOpenFile: surface, surfacesConnect: surface, surfacesOpenAvailable: surface,
  surfacesClose: surface, surfacesSetCapture: surface, surfacesOpenLink: surface,
  toolsAddServer: tools, toolsImportSubmit: tools, toolsServerAction: tools, toolsSaveLimits: tools,
  sandboxSave: tools, sandboxRunApply: tools, toolsPluginRun: tools, toolsOpenAgyMarketplace: tools,
  toolsAnswerHostPrompt: tools,
  profilesExport: 'Exporting a profile requires a user gesture.',
  profilesImport: 'Importing a profile requires a user gesture.',
  profilesOpenFolder: 'Opening the profile folder requires a user gesture.',
  profilesDelete: 'Deleting a profile requires a user gesture.',
  profilesPrepareButton: 'Running a profile button requires a user gesture.',
  peersChooseFolder: 'Choosing a folder to share requires a user gesture.',
  peersIssueGrant: 'Creating a grant requires a user gesture.',
  peersRenewGrant: 'Renewing a grant requires a user gesture.',
  peersRevokeGrant: 'Revoking a grant requires a user gesture.',
  peersRemovePeer: 'Removing a peer requires a user gesture.',
  peersCopyKey: 'Copying a peer key requires a user gesture.',
  peersSubmitTailscaleAuthKey: 'Signing in to Tailscale requires a user gesture.',
  peersTailscaleLogout: 'Signing out of Tailscale requires a user gesture.',
  peersOpenTailscaleLogin: 'Opening the Tailscale sign-in link requires a user gesture.',
  peersCopyTailscaleLogin: 'Copying the Tailscale sign-in link requires a user gesture.',
  peersSaveFolderFile: "Saving a file on a peer requires a user gesture.",
  peersSendRemotePrompt: "Prompting a peer's session requires a user gesture.",
  peersAnswerRemoteDecision: "Answering a peer's decision requires a user gesture.",
  remoteShellOpen: 'Opening a remote shell requires a user gesture.',
  remoteShellSubmit: 'Using a remote shell requires a user gesture.',
  remoteShellKey: 'Using a remote shell requires a user gesture.',
  remoteShellAnswerHostKey: 'Trusting a remote host key requires a user gesture.',
};

export function shouldExposeOmguiBridge(isMainFrame: boolean, currentURL: string, argv: readonly string[]): boolean {
  // A same-origin about:blank window may inherit preload, but must not get its own bridge.
  if (!isMainFrame) return false;
  const rendererURL = argv.find(arg => arg.startsWith(RENDERER_URL_ARG))?.slice(RENDERER_URL_ARG.length);
  return currentURL === rendererURL;
}

export function createFastRefreshBridge(ipc: Pick<IpcRenderer, 'invoke'>, enabled: boolean, hasUserActivation: () => boolean) {
  return {
    enabled,
    async toggle(...args: unknown[]): Promise<void> {
      if (!hasUserActivation()) throw new Error('Switching Fast Refresh requires a user gesture.');
      const request = bridgeRequests.toggleFastRefresh;
      await ipc.invoke(request.channel, ...request.parse(args));
    },
  };
}

export function createOmguiBridge(
  ipc: Pick<IpcRenderer, 'invoke' | 'sendSync'>,
  hasUserActivation: () => boolean,
  detachedGesture: (action: string) => boolean = () => false,
): Omit<OmguiApi, 'watchSessionChanges' | 'onNotesCloseRequested'> {
  // Detached tile portals run in this realm, so their genuine input never
  // activates this document. Borrow main's action-scoped gesture only for the
  // narrowed actions a detached tile may own; every other call keeps relying
  // on this document's activation alone.
  function hasGesture(action: string): boolean {
    if (hasUserActivation()) return true;
    if (!DETACHED_GESTURE_ACTIONS.has(action)) return false;
    try {
      return detachedGesture(action) === true;
    } catch {
      return false;
    }
  }

  const api = {} as AsyncApi;
  for (const name of Object.keys(operations) as (keyof AsyncApi)[]) {
    const request = operations[name];
    const activation = activationRequired[name];
    const gesture = gestureRequired[name];
    api[name] = async (...args: unknown[]) => {
      if (activation && !hasUserActivation()) throw new Error(activation);
      if (gesture && !hasGesture(name)) throw new Error(gesture);
      if (name === 'jamLibrary' || name === 'jamAction') {
        const parsed = operations[name].parse(args);
        const {kind} = parsed[1];
        if (kind === 'review' && !hasGesture('jamReview')) {
          throw new Error('Reviewing a Jam program requires a user gesture.');
        }
        if ((kind === 'run' || kind === 'save') && !hasGesture('jamLibrary')) {
          throw new Error('Running or saving a Jam requires a user gesture.');
        }
        return ipc.invoke(request.channel, ...parsed);
      }
      return ipc.invoke(request.channel, ...request.parse(args));
    };
  }
  return {
    ...api,
    authorizeTileWindow: (...args: unknown[]) => {
      if (!hasUserActivation()) return null;
      const request = bridgeRequests.authorizeTileWindow;
      return ipc.sendSync(request.channel, ...request.parse(args));
    },
  };
}

export function createNotesCloseBridge(ipc: Pick<IpcRenderer, 'on' | 'removeListener' | 'sendSync'>): OmguiApi['onNotesCloseRequested'] {
  let subscribed = false;
  return listener => {
    if (typeof listener !== 'function' || subscribed) throw new TypeError('Expected one notes close listener');
    const request = bridgeRequests.notesCloseReady;
    function dispatch(_event: IpcRendererEvent, id: unknown) {
      if (isNotesCloseId(id)) listener(id);
    }
    ipc.on(NOTES_CLOSE_CHANNEL, dispatch);
    if (ipc.sendSync(request.channel, true) !== true) {
      ipc.removeListener(NOTES_CLOSE_CHANNEL, dispatch);
      throw new Error('Could not register notes close listener');
    }
    subscribed = true;
    let active = true;
    return () => {
      if (!active) return;
      active = false;
      subscribed = false;
      ipc.removeListener(NOTES_CLOSE_CHANNEL, dispatch);
      ipc.sendSync(request.channel, false);
    };
  };
}

type SessionChangesEvent = (event: IpcRendererEvent, message: SessionChangesMessage) => void;

interface SessionChangesIpc {
  invoke: IpcRenderer['invoke'];
  on(channel: string, listener: SessionChangesEvent): void;
  removeListener(channel: string, listener: SessionChangesEvent): void;
}

export function createSessionChangesBridge(
  ipc: SessionChangesIpc,
): OmguiApi['watchSessionChanges'] {
  type Subscription = {listener: Parameters<OmguiApi['watchSessionChanges']>[0]; revision?: number};
  const subscriptions = new Map<symbol, Subscription>();
  function deliver(subscription: Subscription, {revision, changes}: SessionChangesMessage) {
    const previous = subscription.revision;
    if (previous !== undefined && revision <= previous) return;
    subscription.revision = revision;
    // The first notification or a dropped push requires rereading the current state.
    if (changes && !changes.resync && (previous === undefined || revision > previous + 1)) {
      subscription.listener({cursor: changes.cursor, resync: true, changed: [], removed: []});
    } else {
      subscription.listener(changes);
    }
  }
  function dispatch(_event: IpcRendererEvent, message: SessionChangesMessage) {
    for (const subscription of subscriptions.values()) deliver(subscription, message);
  }

  return listener => {
    if (typeof listener !== 'function') throw new TypeError('Expected a session changes listener');
    const key = Symbol();
    if (subscriptions.size === 0) ipc.on(SESSION_CHANGES_CHANNEL, dispatch);
    subscriptions.set(key, {listener});
    void ipc.invoke(bridgeRequests.sessionChangesSnapshot.channel).then((message: SessionChangesMessage) => {
      const subscription = subscriptions.get(key);
      if (subscription) deliver(subscription, message);
    }, () => {
      const subscription = subscriptions.get(key);
      if (subscription && subscription.revision === undefined) subscription.listener(null);
    });
    return () => {
      if (subscriptions.delete(key) && subscriptions.size === 0) {
        ipc.removeListener(SESSION_CHANGES_CHANNEL, dispatch);
      }
    };
  };
}
