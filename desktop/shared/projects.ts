import {parseSessionId} from './sessionId';
import {requestsFor} from './request';
import {parseNoteProject} from './notes';
import {
  type Decoded, exactRecord, fitsUtf8, flag, hexToken, int, oneOf, project, record, stringOrNull, text, utf8Text,
} from './validation';

export const MAX_PROJECT_INSTRUCTIONS_BYTES = 256 * 1024;
export const MAX_PINNED_PROJECT_FILES = 256;
const MAX_PIN_PATH_BYTES = 1024;
const MAX_PIN_NOTE_BYTES = 2048;
const MAX_MODEL_BYTES = 256;

export type ProjectSummary = Decoded<typeof summaryFields>;
export type ProjectSessionItem = Decoded<typeof sessionFields>;
export type ProjectOverview = Decoded<typeof overviewFields>;

export interface PinnedProjectFile {
  path: string;
  note?: string;
}

export interface ProjectSettingsEdit {
  revision: string;
  instructions: string;
  pinned: PinnedProjectFile[];
  digestModel: string | null;
}

export interface ChosenProjectFolder {
  folder: string;
  token: string;
}

export interface ProjectWorkspace {
  folder: string | null;
  available: boolean;
}

export interface CreateProjectInput {
  name: string;
  token: string;
  instructions: string;
}

export interface ProjectsApi {
  listProjects(): Promise<ProjectSummary[]>;
  projectWorkspace(project: string): Promise<ProjectWorkspace>;
  projectOverview(project: string): Promise<ProjectOverview>;
  chooseProjectFolder(): Promise<ChosenProjectFolder | null>;
  createProject(input: CreateProjectInput): Promise<string>;
  setProjectFolder(project: string): Promise<string | null>;
  saveProjectSettings(project: string, edit: ProjectSettingsEdit): Promise<ProjectOverview>;
  setProjectSessionIncluded(sessionId: string, included: boolean): Promise<boolean>;
}

const request = requestsFor<ProjectsApi>();

function parseProjectNameInput(value: unknown): string {
  if (typeof value !== 'string' || /[\p{Cc}\uD800-\uDFFF]/u.test(value)) {
    throw new TypeError('Invalid project name');
  }
  const trimmed = value.trim();
  if (!trimmed) {
    throw new TypeError('Invalid project name');
  }
  return parseNoteProject(trimmed);
}

function parseCreateProjectInput(value: unknown): CreateProjectInput {
  const input = exactRecord(value, ['name', 'token', 'instructions'], 'Invalid new project input');
  const {name, token, instructions} = input;
  const text = utf8Text(instructions, MAX_PROJECT_INSTRUCTIONS_BYTES, 'project instructions');
  return {
    name: parseProjectNameInput(name),
    token: hexToken(token, 'project folder selection'),
    instructions: text,
  };
}

function parsePinnedProjectFileInput(value: unknown): PinnedProjectFile {
  const {path, note} = exactRecord(value, ['path'], 'Invalid pinned file', 'note');
  if (typeof path !== 'string' || !path.trim() || /[\0\uD800-\uDFFF]/u.test(path) || !fitsUtf8(path.trim(), MAX_PIN_PATH_BYTES)) {
    throw new TypeError('Invalid pinned file path');
  }
  const trimmedNote = note === undefined ? '' : utf8Text(note, MAX_PIN_NOTE_BYTES, 'pinned file note').trim();
  return trimmedNote ? {path: path.trim(), note: trimmedNote} : {path: path.trim()};
}

function settingsRevision(value: unknown): string {
  if (typeof value !== 'string' || !/^[a-f0-9]{64}$/.test(value)) throw new TypeError('Invalid project settings revision');
  return value;
}

function parseProjectSettingsEdit(value: unknown): ProjectSettingsEdit {
  const {revision, instructions, pinned, digestModel} = exactRecord(value,
    ['revision', 'instructions', 'pinned', 'digestModel'], 'Invalid project settings');
  const text = utf8Text(instructions, MAX_PROJECT_INSTRUCTIONS_BYTES, 'project instructions');
  if (!Array.isArray(pinned) || pinned.length > MAX_PINNED_PROJECT_FILES) {
    throw new TypeError('Invalid pinned files list');
  }
  if (digestModel !== null && (typeof digestModel !== 'string' || /[\p{Cc}\uD800-\uDFFF]/u.test(digestModel) || !fitsUtf8(digestModel, MAX_MODEL_BYTES))) {
    throw new TypeError('Invalid digest model');
  }
  const trimmedModel = digestModel === null ? null : digestModel.trim() || null;
  return {
    revision: settingsRevision(revision),
    instructions: text,
    pinned: pinned.map(parsePinnedProjectFileInput),
    digestModel: trimmedModel,
  };
}

export const projectsRequests = {
  listProjects: request('listProjects', 0, (): [] => []),
  projectWorkspace: request('projectWorkspace', 1, ([project]): [string] => [parseNoteProject(project)]),
  projectOverview: request('projectOverview', 1, ([project]): [string] => [parseNoteProject(project)]),
  chooseProjectFolder: request('chooseProjectFolder', 0, (): [] => []),
  createProject: request('createProject', 1, ([input]): [CreateProjectInput] => [parseCreateProjectInput(input)]),
  setProjectFolder: request('setProjectFolder', 1, ([project]): [string] => [parseNoteProject(project)]),
  saveProjectSettings: request('saveProjectSettings', 2, ([project, edit]): [string, ProjectSettingsEdit] => [
    parseNoteProject(project),
    parseProjectSettingsEdit(edit),
  ]),
  setProjectSessionIncluded: request('setProjectSessionIncluded', 2, ([sessionId, included]): [string, boolean] => {
    if (typeof included !== 'boolean') throw new TypeError('Invalid session context flag');
    return [parseSessionId(sessionId), included];
  }),
};

const digestState = oneOf('missing', 'fresh', 'stale');

function timestamp(value: unknown, label: string) {
  return int(value, Number.MIN_SAFE_INTEGER, Number.MAX_SAFE_INTEGER, label);
}

function parsePinnedFileResponse(value: unknown, index: number): PinnedProjectFile {
  const object = record(value, `pinned file at index ${index}`);
  const {path, note} = object;
  if (typeof path !== 'string' || (note !== undefined && note !== null && typeof note !== 'string')) {
    throw new TypeError(`Invalid pinned file at index ${index}`);
  }
  return typeof note === 'string' && note.length > 0 ? {path, note} : {path};
}

const sessionFields = {
  id: (value: unknown, label: string) => text(value, label, Infinity),
  title: stringOrNull,
  harness: stringOrNull,
  created: timestamp,
  lastActive: timestamp,
  turns: (value: unknown, label: string) => int(value, 0, Number.MAX_SAFE_INTEGER, label),
  excluded: flag,
  digestState: (value: unknown) => digestState(value, 'project session digest state'),
  digestModel: stringOrNull,
  digestSummary: stringOrNull,
  digestDecisions(value: unknown, label: string): string[] {
    if (!Array.isArray(value) || !value.every(item => typeof item === 'string')) {
      throw new TypeError(`Invalid ${label}`);
    }
    return value;
  },
};

const summaryFields = {
  name: parseNoteProject,
  cwd: stringOrNull,
  sessions: (value: unknown, label: string) => int(value, 0, Number.MAX_SAFE_INTEGER, label),
  lastActive: timestamp,
};

const overviewFields = {
  name: parseNoteProject,
  cwd: stringOrNull,
  revision: settingsRevision,
  instructions: (value: unknown, label: string) => text(value, label, Infinity),
  pinned(value: unknown) {
    if (!Array.isArray(value)) throw new TypeError('Invalid project overview');
    return value.map(parsePinnedFileResponse);
  },
  digestModel: stringOrNull,
  sessions(value: unknown) {
    if (!Array.isArray(value)) throw new TypeError('Invalid project overview');
    return value.map((session, index) => project(sessionFields, session, `project session at index ${index}`));
  },
};

export function parseProjectSummaries(json: string): ProjectSummary[] {
  const rows: unknown = JSON.parse(json);
  if (!Array.isArray(rows)) throw new TypeError('Expected a project summary array');
  return rows.map((row, index) => project(summaryFields, row, `project summary at index ${index}`));
}

export function parseProjectOverview(json: string): ProjectOverview {
  return project(overviewFields, JSON.parse(json), 'project overview');
}
