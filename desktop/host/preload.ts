import { contextBridge, ipcRenderer } from 'electron';
import {bridgeRequests, SOURCE_RENDERER_ARG, SOURCE_RENDERER_CHANNEL} from '../shared/ipc';
import type { OmguiApi } from '../shared/api';
import { createFastRefreshBridge, createNotesCloseBridge, createOmguiBridge, createSessionChangesBridge, shouldExposeOmguiBridge } from './bridge';

// The source window can switch between a file and a new loopback port. Ask the
// host to authenticate this exact document before exposing any capabilities.
const source = process.isMainFrame && process.argv.includes(SOURCE_RENDERER_ARG);
const authorized = source
  ? ipcRenderer.sendSync(SOURCE_RENDERER_CHANNEL) === window.location.href
  : shouldExposeOmguiBridge(process.isMainFrame, window.location.href, process.argv);
if (authorized) {
  const hasUserActivation = () => navigator.userActivation.isActive;
  const detachedGesture = bridgeRequests.detachedGesture;
  const bridge = createOmguiBridge(
    ipcRenderer,
    hasUserActivation,
    // A detached tile portal runs in this realm, so its clicks never activate
    // this document. Main lends that native input only while the popup it owns
    // is focused and the action belongs to that popup's own tile.
    action => ipcRenderer.sendSync(detachedGesture.channel, ...detachedGesture.parse([action])) === true,
  );
  const api: OmguiApi = {
    ...bridge,
    ...(source && {fastRefresh: createFastRefreshBridge(ipcRenderer, window.location.protocol === 'http:', hasUserActivation)}),
    watchSessionChanges: createSessionChangesBridge(ipcRenderer),
    onNotesCloseRequested: createNotesCloseBridge(ipcRenderer),
  };
  contextBridge.exposeInMainWorld('omgui', api);
}
