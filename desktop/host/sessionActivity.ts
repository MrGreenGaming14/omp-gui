import type {BrowserWindow} from 'electron';
import {stat} from 'node:fs/promises';
import {parseSessionId} from '../shared/sessionId';
import {
  parseAgentTranscriptPayload,
  parseAgentTranscriptPreview,
  parseBtwRecord,
  parseBtwSnapshot,
  parseHarnessesOverview,
  parseRewindResult,
  parseSessionActivitySnapshot,
  parseSessionTreeSnapshot,
  sessionActivityRequests,
} from '../shared/sessionActivity';
import {parseTimelineUpdate} from '../shared/sessionTimeline';
import type {DesktopHandle} from './feature-host';

export interface SessionActivityNative {
  sessionActivity(dataDir: string, sessionId: string): Promise<string>;
  sessionTimeline(dataDir: string, sessionId: string, revision: string | null): Promise<string>;
  sessionAgentTranscript(dataDir: string, sessionId: string, nodeId: string): Promise<string>;
  sessionAgentTranscriptPreview(dataDir: string, sessionId: string, nodeId: string): Promise<string>;
  sessionAgentDetach(dataDir: string, sessionId: string, nodeId: string): Promise<string>;
  sessionJobStop(dataDir: string, sessionId: string, nodeId: string): Promise<void>;
  sessionTree(dataDir: string, sessionId: string): Promise<string>;
  sessionTreeFork(dataDir: string, sessionId: string, nodeId: string): Promise<string>;
  sessionTreeRewind(dataDir: string, sessionId: string, nodeId: string): Promise<string>;
  sessionBtw(dataDir: string, sessionId: string): Promise<string>;
  sessionBtwAsk(dataDir: string, sessionId: string, question: string, recordId?: string): Promise<string>;
  sessionBtwCancel(dataDir: string, sessionId: string, recordId?: string): Promise<boolean>;
  harnessesOverview(dataDir: string): Promise<string>;
  harnessesSetDefault(dataDir: string, id: string): Promise<string>;
  harnessesSetExecutable(dataDir: string, id: string, executable?: string): Promise<string>;
}

export function registerSessionActivity(
  handle: DesktopHandle,
  native: SessionActivityNative,
  dataDir: string,
  chooseExecutable: (window: BrowserWindow, harness: string) => Promise<string | null>,
): void {
  handle(sessionActivityRequests.sessionActivity, async (_window, sessionId) =>
    parseSessionActivitySnapshot(await native.sessionActivity(dataDir, sessionId)));
  handle(sessionActivityRequests.sessionTimeline, async (_window, sessionId, revision) =>
    parseTimelineUpdate(await native.sessionTimeline(dataDir, sessionId, revision)));

  handle(sessionActivityRequests.sessionAgentTranscript, async (_window, sessionId, nodeId) =>
    parseAgentTranscriptPayload(await native.sessionAgentTranscript(dataDir, sessionId, String(nodeId))));

  handle(sessionActivityRequests.sessionAgentTranscriptPreview, async (_window, sessionId, nodeId) =>
    parseAgentTranscriptPreview(await native.sessionAgentTranscriptPreview(dataDir, sessionId, String(nodeId))));

  handle(sessionActivityRequests.sessionAgentDetach, async (_window, sessionId, nodeId) =>
    parseSessionId(await native.sessionAgentDetach(dataDir, sessionId, String(nodeId))));

  handle(sessionActivityRequests.sessionJobStop, async (_window, sessionId, nodeId) =>
    native.sessionJobStop(dataDir, sessionId, String(nodeId)));

  handle(sessionActivityRequests.sessionTree, async (_window, sessionId) =>
    parseSessionTreeSnapshot(await native.sessionTree(dataDir, sessionId)));

  handle(sessionActivityRequests.sessionTreeFork, async (_window, sessionId, nodeId) =>
    parseSessionId(await native.sessionTreeFork(dataDir, sessionId, String(nodeId))));

  handle(sessionActivityRequests.sessionTreeRewind, async (_window, sessionId, nodeId) =>
    parseRewindResult(await native.sessionTreeRewind(dataDir, sessionId, String(nodeId))));

  handle(sessionActivityRequests.sessionBtw, async (_window, sessionId) =>
    parseBtwSnapshot(await native.sessionBtw(dataDir, sessionId)));

  handle(sessionActivityRequests.sessionBtwAsk, async (_window, sessionId, question, recordId) =>
    parseBtwRecord(await native.sessionBtwAsk(dataDir, sessionId, question, recordId ?? undefined)));

  handle(sessionActivityRequests.sessionBtwCancel, async (_window, sessionId, recordId) =>
    native.sessionBtwCancel(dataDir, sessionId, recordId ?? undefined));

  handle(sessionActivityRequests.harnessesOverview, async () =>
    parseHarnessesOverview(await native.harnessesOverview(dataDir)));

  handle(sessionActivityRequests.harnessesSetDefault, async (_window, id) =>
    parseHarnessesOverview(await native.harnessesSetDefault(dataDir, id)));

  // The program runs as soon as it is saved (version probe), so only a file the user picked in a
  // native dialog is accepted.
  handle(sessionActivityRequests.harnessesChooseExecutable, async (window, id) => {
    const executable = await chooseExecutable(window, id);
    if (executable === null) return parseHarnessesOverview(await native.harnessesOverview(dataDir));
    if (!(await stat(executable)).isFile()) throw new Error(`${executable} isn't a file`);
    return parseHarnessesOverview(await native.harnessesSetExecutable(dataDir, id, executable));
  });

  handle(sessionActivityRequests.harnessesResetExecutable, async (_window, id) =>
    parseHarnessesOverview(await native.harnessesSetExecutable(dataDir, id, undefined)));
}
