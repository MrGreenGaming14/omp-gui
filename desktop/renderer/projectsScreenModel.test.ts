import assert from 'node:assert/strict';
import {test} from 'node:test';
import type {ProjectOverview, ProjectSessionItem, ProjectSummary} from '../shared/projects';
import {
  addPinnedFile,
  canCreateProject,
  deleteProjectDescription,
  digestStatusText,
  projectEditor,
  filterProjects,
  formatProjectSessionMeta,
  formatProjectSummaryMeta,
  isProjectSettingsDirty,
  removePinnedFile,
  sessionCountLabel,
} from './projectsScreenModel';

function makeProject(overrides: Partial<ProjectSummary> = {}): ProjectSummary {
  return {
    name: 'Orchard',
    cwd: '/work/orchard',
    sessions: 2,
    lastActive: 1_800_000_000_000,
    ...overrides,
  };
}

function makeSession(overrides: Partial<ProjectSessionItem> = {}): ProjectSessionItem {
  return {
    id: 's1',
    title: 'Initial plan',
    harness: 'omp',
    created: 1_799_999_000_000,
    lastActive: 1_800_000_000_000,
    turns: 3,
    excluded: false,
    digestState: 'fresh',
    digestModel: 'smol',
    digestSummary: 'Mapped requirements.',
    digestDecisions: ['Keep Astryx tokens'],
    ...overrides,
  };
}

test('filterProjects filters by name and folder and orders pinned projects first', () => {
  const projects = [
    makeProject({name: 'Alpha', cwd: '/repo/alpha'}),
    makeProject({name: 'Beta', cwd: '/repo/orchard-tools'}),
    makeProject({name: 'Gamma', cwd: null, sessions: 0, lastActive: 0}),
  ];
  assert.deepEqual(
    filterProjects(projects, '', new Set(['Gamma'])).map(p => p.name),
    ['Gamma', 'Alpha', 'Beta'],
  );
  assert.deepEqual(
    filterProjects(projects, 'orchard', null).map(p => p.name),
    ['Beta'],
  );
});

test('project summaries format metadata and deletion prompts', () => {
  const now = 1_800_000_120_000;
  assert.equal(sessionCountLabel(0), '0 sessions');
  assert.equal(sessionCountLabel(1), '1 session');
  assert.equal(sessionCountLabel(5), '5 sessions');

  assert.equal(
    formatProjectSummaryMeta(makeProject({cwd: null, sessions: 1, lastActive: 0}), now),
    'No folder · 1 session',
  );
  assert.equal(
    formatProjectSummaryMeta(makeProject({cwd: '/work/orchard', sessions: 3, lastActive: now - 60_000}), now),
    '/work/orchard · 3 sessions · 1m ago',
  );

  assert.equal(deleteProjectDescription(0), 'Its instructions, notes and pins are removed.');
  assert.equal(deleteProjectDescription(1), 'Its instructions, notes and pins are removed. Its session is kept, in no project.');
  assert.equal(deleteProjectDescription(4), 'Its instructions, notes and pins are removed. Its 4 sessions are kept, in no project.');
});

test('digestStatusText and formatProjectSessionMeta cover excluded, fresh, stale and missing states', () => {
  const now = 1_800_000_060_000;
  assert.deepEqual(digestStatusText(makeSession({excluded: true})), {text: 'not in context', tone: 'muted'});
  assert.deepEqual(digestStatusText(makeSession({digestState: 'fresh', digestModel: '@smol'})), {text: 'digest by @smol', tone: 'muted'});
  assert.deepEqual(digestStatusText(makeSession({digestState: 'fresh', digestModel: null})), {text: 'digest up to date', tone: 'muted'});
  assert.deepEqual(digestStatusText(makeSession({digestState: 'stale'})), {text: 'digest out of date', tone: 'warn'});
  assert.deepEqual(digestStatusText(makeSession({digestState: 'missing'})), {text: 'no digest yet', tone: 'muted'});

  assert.equal(
    formatProjectSessionMeta(makeSession({turns: 1, lastActive: now - 60_000}), now),
    'omp · 1 turn · 1m ago · digest by smol',
  );
});

test('project settings draft tracks dirtiness and pinned file additions/removals', () => {
  const overview: ProjectOverview = {
    name: 'Orchard',
    revision: 'a'.repeat(64),
    cwd: '/work/orchard',
    instructions: 'Rule 1',
    pinned: [{path: 'README.md', note: 'Start'}],
    digestModel: '@smol',
    sessions: [],
  };
  const {draft} = projectEditor(overview);
  assert.equal(isProjectSettingsDirty(overview, draft), false);
  assert.equal(isProjectSettingsDirty(overview, {...draft, instructions: 'Rule 1   '}), false);
  assert.equal(isProjectSettingsDirty(overview, {...draft, instructions: 'Rule 2'}), true);
  assert.equal(isProjectSettingsDirty(overview, {...draft, digestModel: '  '}), true);

  const edited = {...draft, instructions: 'Unfinished'};
  const renamed = {...overview, name: 'Garden', revision: 'b'.repeat(64), instructions: 'Updated on disk'};
  const refreshed = projectEditor(renamed, {overview, draft: edited});
  assert.equal(refreshed.overview.name, 'Garden');
  assert.equal(refreshed.draft.instructions, 'Unfinished');
  assert.equal(refreshed.draft.revision, overview.revision);
  const matched = projectEditor({...renamed, instructions: edited.instructions}, refreshed);
  assert.equal(matched.draft.revision, renamed.revision);
  assert.equal(projectEditor(renamed, {overview, draft}).draft.instructions, 'Updated on disk');
  assert.equal(projectEditor(renamed).draft.instructions, 'Updated on disk');

  const duplicate = addPinnedFile(draft.pinned, ' README.md ', 'dup');
  assert.equal(duplicate.added, false);
  assert.equal(duplicate.pinned.length, 1);

  const added = addPinnedFile(draft.pinned, ' src/main.ts ', ' entry ');
  assert.equal(added.added, true);
  assert.deepEqual(added.pinned, [
    {path: 'README.md', note: 'Start'},
    {path: 'src/main.ts', note: 'entry'},
  ]);
  assert.equal(isProjectSettingsDirty(overview, {...draft, pinned: added.pinned}), true);
  assert.deepEqual(removePinnedFile(added.pinned, 1), [{path: 'README.md', note: 'Start'}]);

  const token = '0123456789abcdef0123456789abcdef';
  assert.equal(canCreateProject('', '/tmp', token, false), false);
  assert.equal(canCreateProject('Orchard', ' ', token, false), false);
  assert.equal(canCreateProject('Orchard', '/tmp', null, false), false);
  assert.equal(canCreateProject('Orchard', '/tmp', token, true), false);
  assert.equal(canCreateProject('Orchard', '/tmp', token, false), true);
});
