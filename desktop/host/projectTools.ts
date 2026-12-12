import {dialog, type BrowserWindow} from 'electron';
import {projectToolsRequests as requests} from '../shared/projectTools';
import type {DesktopHandle} from './feature-host';
import {listProjectFiles, readProjectFile, searchProjectFiles, type ProjectFilesNative} from './projectFiles';
import {readProjectDiff, type DiffProjectFs} from './projectDiff';
import {ProjectTerminalHost} from './projectTerminal';

export interface ProjectToolsNative extends DiffProjectFs, ProjectFilesNative {
  sessionProjectRoot(dataDir: string, session: string, protectData?: boolean): Promise<string>;
}

export function registerProjectTools(handle: DesktopHandle, native: ProjectToolsNative, dataDir: string) {
  const terminals = new ProjectTerminalHost();
  const root = (session: string) => native.sessionProjectRoot(dataDir, session);
  handle(requests.listProjectFiles, async (_, session, segments) => listProjectFiles(native, await root(session), segments));
  handle(requests.readProjectFile, async (_, session, segments) => readProjectFile(native, await root(session), segments));
  handle(requests.searchProjectFiles, async (_, session, query) => {
    const folder = await native.sessionProjectRoot(dataDir, session, true).catch(() => null);
    return folder === null ? {status: 'unavailable'} as const : searchProjectFiles(native, folder, query);
  });
  handle(requests.projectDiff, async (_, session) => readProjectDiff(await root(session), native));
  handle(requests.terminalStart, async (window, session, id) => terminals.start(window.webContents.id, session, id,
    () => root(session), async (folder, signal) => {
      if (signal.aborted || window.isDestroyed()) return false;
      const {response} = await dialog.showMessageBox(window, {
        type: 'warning', title: 'Start a local shell?', message: 'Start a local shell in this project?',
        detail: `${folder}\n\nCommands you submit run with your user permissions, outside the chat harness.`,
        buttons: ['Cancel', 'Start shell'], defaultId: 0, cancelId: 0, noLink: true, signal,
      });
      return response === 1 && !signal.aborted && !window.isDestroyed();
    }));
  handle(requests.terminalRead, async (window, session, id) => terminals.read(window.webContents.id, session, id));
  handle(requests.terminalSubmit, async (window, session, id, command) => terminals.submit(window.webContents.id, session, id, command));
  handle(requests.terminalStop, async (window, session, id) => terminals.stop(window.webContents.id, session, id));
  return (window: BrowserWindow) => {
    const contents = window.webContents;
    const owner = contents.id;
    const close = () => terminals.closeWindow(owner);
    contents.on('render-process-gone', close);
    contents.on('did-start-navigation', event => { if (event.isMainFrame && !event.isSameDocument) close(); });
    contents.once('destroyed', close);
  };
}
