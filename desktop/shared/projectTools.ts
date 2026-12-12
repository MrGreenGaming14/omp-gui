import type {ProjectDiff} from './projectDiff';
import {isProjectFilePath, isProjectFileSearchQuery, type ProjectDirectoryResult, type ProjectFileResult, type ProjectFileSearchResult} from './projectFiles';
import {assertTerminalCommand, type TerminalSnapshot} from './projectTerminal';
import {parseSessionId} from './sessionId';
import {requestsFor} from './request';

export interface ProjectToolsApi {
  listProjectFiles(session: string, segments: string[]): Promise<ProjectDirectoryResult>;
  readProjectFile(session: string, segments: string[]): Promise<ProjectFileResult>;
  searchProjectFiles(session: string, query: string): Promise<ProjectFileSearchResult>;
  projectDiff(session: string): Promise<ProjectDiff>;
  terminalStart(session: string, handle: string): Promise<TerminalSnapshot>;
  terminalRead(session: string, handle: string): Promise<TerminalSnapshot>;
  terminalSubmit(session: string, handle: string, command: string): Promise<void>;
  terminalStop(session: string, handle: string): Promise<void>;
}

function fileTarget([session, segments]: readonly unknown[]): [string, string[]] {
  if (!isProjectFilePath(segments)) throw new TypeError('Invalid project file path');
  return [parseSessionId(session), segments];
}

function terminalTarget([session, handle]: readonly unknown[]): [string, string] {
  if (typeof handle !== 'string' || handle.length !== 36 ||
      !/^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/.test(handle)) {
    throw new TypeError('Invalid terminal handle');
  }
  return [parseSessionId(session), handle];
}

const request = requestsFor<ProjectToolsApi>();

export const projectToolsRequests = {
  listProjectFiles: request('listProjectFiles', 2, fileTarget),
  readProjectFile: request('readProjectFile', 2, args => {
    const target = fileTarget(args);
    if (!target[1].length) throw new TypeError('Choose a project file');
    return target;
  }),
  searchProjectFiles: request('searchProjectFiles', 2, ([session, query]) => {
    if (!isProjectFileSearchQuery(query)) throw new TypeError('Invalid project file search query');
    return [parseSessionId(session), query];
  }),
  projectDiff: request('projectDiff', 1, ([id]) => [parseSessionId(id)]),
  terminalStart: request('terminalStart', 2, terminalTarget),
  terminalRead: request('terminalRead', 2, terminalTarget),
  terminalStop: request('terminalStop', 2, terminalTarget),
  terminalSubmit: request('terminalSubmit', 3, args => {
    const command = args[2];
    assertTerminalCommand(command);
    return [...terminalTarget(args), command];
  }),
};
