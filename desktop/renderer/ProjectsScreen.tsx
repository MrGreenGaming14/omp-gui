import {useEffect, useState} from 'react';
import {Badge} from '@astryxdesign/core/Badge';
import {Button} from '@astryxdesign/core/Button';
import {Card} from '@astryxdesign/core/Card';
import {CheckboxInput} from '@astryxdesign/core/CheckboxInput';
import {HStack, StackItem, VStack} from '@astryxdesign/core/Layout';
import {List, ListItem} from '@astryxdesign/core/List';
import {Heading, Text} from '@astryxdesign/core/Text';
import {TextArea} from '@astryxdesign/core/TextArea';
import {TextInput} from '@astryxdesign/core/TextInput';
import type {ChosenProjectFolder, ProjectOverview, ProjectSettingsEdit, ProjectSummary} from '../shared/projects';
import {HistoryList, ListHeader, ListNotice, PinButton, useHistoryList} from './HistoryList';
import {errorMessage} from './sessionActivityModel';
import {remoteFeed, type RemoteFeed} from './remoteFeed';
import {ProjectActionDialog, type ProjectAction} from './ProjectActionDialog';
import {
  addPinnedFile,
  canCreateProject,
  deleteProjectDescription,
  digestStatusText,
  projectEditor,
  type ProjectEditor,
  filterProjects,
  formatProjectSessionMeta,
  formatProjectSummaryMeta,
  isProjectSettingsDirty,
  removePinnedFile,
  sessionCountLabel,
} from './projectsScreenModel';

interface ProjectsScreenProps {
  projectPins: ReadonlySet<string> | null;
  revision: number;
  onPinProject: (project: string, pinned: boolean) => Promise<void>;
  onSelectSession: (id: string) => void;
  onNewInProject: (project: string) => void;
  onProjectChanged: (project: string, renamedTo?: string) => void;
}

type ScreenMode =
  | {kind: 'list'}
  | {kind: 'create'}
  | {kind: 'detail'; project: string};

function useProjectTask(setError: (message?: string) => void) {
  const [busy, setBusy] = useState(false);
  async function run(task: () => Promise<void>, prefix = '') {
    if (busy) return;
    setBusy(true);
    setError(undefined);
    try {
      await task();
    } catch (error) {
      setError(prefix + errorMessage(error));
    } finally {
      setBusy(false);
    }
  }
  return [busy, run] as const;
}

const projectList = remoteFeed(() => window.omgui.listProjects(), 'focus');

// A write may finish after Back, or while the project is open in both the tile and dialog.
const overviews = new Map<string, RemoteFeed<ProjectOverview>>();

export function ProjectsScreen(props: ProjectsScreenProps) {
  const {projectPins, revision, onPinProject, onNewInProject, onProjectChanged} = props;
  const [mode, setMode] = useState<ScreenMode>({kind: 'list'});
  const [projects, setProjects] = useState<ProjectSummary[]>([]);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string>();
  useEffect(() => {
    if (mode.kind === 'list') return projectList.subscribe(setProjects, setError, setLoading);
  }, [mode.kind, revision]);
  const {query, setQuery, filtered, now} = useHistoryList(projects, projectPins, filterProjects);
  const [action, setAction] = useState<ProjectAction>();

  function openProjectDetail(project: string) {
    setMode({kind: 'detail', project});
  }

  const back = () => setMode({kind: 'list'});

  if (mode.kind === 'create') {
    return <NewProject back={back} onCreated={name => {
      onProjectChanged(name, name);
      openProjectDetail(name);
    }} />;
  }

  const dialog = action && (
    <ProjectActionDialog
      action={action}
      onChanged={(project, renamedTo) => {
        onProjectChanged(project, renamedTo);
        if (mode.kind === 'detail') {
          if (renamedTo) openProjectDetail(renamedTo);
          else back();
        }
      }}
      onClose={() => setAction(undefined)}
    />
  );

  if (mode.kind === 'detail') {
    return <ProjectDetail {...props} projectName={mode.project} now={now} back={back}
      setAction={setAction} dialog={dialog} />;
  }

  return (
    <VStack as="section" aria-label="Projects" className="standalone-projects" gap={3}>
      <ListHeader title="Projects" count={projects.length} onRefresh={projectList.refresh} loading={loading}>
        <Button label="New project" size="sm" variant="primary" onClick={() => setMode({kind: 'create'})} />
      </ListHeader>

      <HistoryList
        title="Projects"
        placeholder="Filter projects by name or folder…"
        query={query}
        setQuery={setQuery}
        loading={loading && projects.length === 0}
        error={error && `Can't list projects: ${error}`}
        onRetry={projectList.refresh}
      >
        {filtered.map(project => {
          const {name} = project;
          const isPinned = projectPins?.has(name);
          return (
            <ListItem
              key={name}
              label={
                <HStack gap={2} align="center">
                  <Text weight="semibold">{name}</Text>
                  {isPinned && <Text type="supporting" color="secondary">Pinned</Text>}
                </HStack>
              }
              description={formatProjectSummaryMeta(project, now)}
              endContent={
                <HStack gap={1} align="center" wrap="wrap">
                  <Button label="Open" size="sm" variant="secondary" onClick={() => openProjectDetail(name)} />
                  <Button label="New chat" size="sm" variant="ghost" onClick={() => onNewInProject(name)} />
                  <PinButton id={name} pinned={isPinned} onPin={onPinProject} />
                  <Button label="Rename…" size="sm" variant="ghost" onClick={() => setAction({kind: 'rename', project: name})} />
                  <Button label="Delete…" size="sm" variant="ghost" onClick={() => setAction({kind: 'delete', project: name})} />
                </HStack>
              }
            />
          );
        })}
      </HistoryList>
      {dialog}
    </VStack>
  );
}

function NewProject({back, onCreated}: {back: () => void; onCreated: (name: string) => void}) {
  // Create form state
  const [newName, setNewName] = useState('');
  const [newFolder, setNewFolder] = useState<ChosenProjectFolder | null>(null);
  const [newInstructions, setNewInstructions] = useState('');
  const [createError, setCreateError] = useState<string>();
  const [choosingFolder, chooseFolder] = useProjectTask(setCreateError);
  const [creating, createProject] = useProjectTask(setCreateError);

  function pickNewProjectFolder() {
    if (creating) return;
    return chooseFolder(async () => {
      const chosen = await window.omgui.chooseProjectFolder();
      if (chosen) setNewFolder(chosen);
    });
  }

  const canSubmit = canCreateProject(newName, newFolder?.folder ?? '', newFolder?.token ?? null, creating);
  function submitCreateProject() {
    if (!canSubmit || !newFolder) return;
    return createProject(async () => {
      let createdName: string;
      try {
        createdName = await window.omgui.createProject({
          name: newName,
          token: newFolder.token,
          instructions: newInstructions,
        });
      } finally {
        setNewFolder(null);
      }
      onCreated(createdName);
    });
  }

  return (
    <VStack as="section" aria-label="New project" className="standalone-projects" gap={3}>
      <HStack gap={2} align="center" justify="between" wrap="wrap">
        <Heading level={2}>New project</Heading>
        <Button label="Back to projects" size="sm" variant="ghost" isDisabled={creating} onClick={back} />
      </HStack>

      <Card>
        <VStack gap={3}>
          <TextInput
            label="Name"
            placeholder="Launch plan"
            value={newName}
            isReadOnly={creating}
            hasAutoFocus
            width="100%"
            onChange={setNewName}
            onEnter={() => void submitCreateProject()}
          />
          <VStack gap={1}>
            <HStack gap={2} align="end" wrap="wrap">
              <StackItem size="fill">
                <TextInput
                  label="Folder"
                  placeholder="Choose a folder…"
                  value={newFolder?.folder ?? ''}
                  isReadOnly
                  width="100%"
                />
              </StackItem>
              <Button
                label="Choose…"
                size="sm"
                variant="secondary"
                isLoading={choosingFolder}
                isDisabled={creating}
                onClick={() => void pickNewProjectFolder()}
              />
            </HStack>
            <Text type="supporting" color="secondary">
              This is the working folder for new chats in this project.
            </Text>
          </VStack>
          <VStack gap={1}>
            <TextArea
              label="Shared instructions"
              placeholder="Conventions, constraints, where things live…"
              rows={4}
              width="100%"
              value={newInstructions}
              isReadOnly={creating}
              onChange={setNewInstructions}
            />
            <Text type="supporting" color="secondary">
              Optional. Given to every chat in this project, like a CLAUDE.md for the whole project.
            </Text>
          </VStack>
          {createError && <ListNotice error>{createError}</ListNotice>}
          <HStack gap={2} hAlign="end" wrap="wrap">
            <Button label="Cancel" size="sm" variant="ghost" isDisabled={creating} onClick={back} />
            <Button
              label={creating ? 'Creating…' : 'Create project'}
              size="sm"
              variant="primary"
              isLoading={creating}
              isDisabled={!canSubmit}
              onClick={() => void submitCreateProject()}
            />
          </HStack>
        </VStack>
      </Card>
    </VStack>
  );
}

function ProjectDetail({
  projectName, revision, now, projectPins, onPinProject, onNewInProject, onSelectSession, onProjectChanged, back, setAction, dialog,
}: ProjectsScreenProps & {
  projectName: string; now: number; back: () => void; setAction: (action: ProjectAction) => void; dialog: React.ReactNode;
}) {
  // Overview detail state
  const [editor, setEditor] = useState<ProjectEditor>();
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string>();
  const refresh = () => overviews.get(projectName)?.refresh();
  const {overview, draft} = editor ?? {};
  const dirty = editor && isProjectSettingsDirty(editor.overview, editor.draft);
  const [newPinPath, setNewPinPath] = useState('');
  const [newPinNote, setNewPinNote] = useState('');
  const [settingsError, setSettingsError] = useState<string>();
  const [savingSettings, saveSettings] = useProjectTask(setSettingsError);
  const [changingFolder, changeFolder] = useProjectTask(setSettingsError);
  const [togglingSessionId, setTogglingSessionId] = useState<string | null>(null);

  useEffect(() => {
    const feed = overviews.get(projectName) ?? remoteFeed(() => window.omgui.projectOverview(projectName), 'focus');
    overviews.set(projectName, feed);
    const leave = feed.subscribe(next => setEditor(current => projectEditor(next, current)), setError, setLoading);
    return () => {
      leave();
      if (!feed.observed) overviews.delete(projectName);
    };
  }, [projectName, revision]);

  function setDraft(draft: ProjectSettingsEdit) {
    setEditor(current => {
      if (!current) return current;
      const {overview} = current;
      return {overview, draft: draft.revision !== overview.revision && !isProjectSettingsDirty(overview, draft)
        ? {...draft, revision: overview.revision} : draft};
    });
  }

  function handleChangeFolder() {
    return changeFolder(async () => {
      const folder = await window.omgui.setProjectFolder(projectName);
      if (folder !== null) onProjectChanged(projectName, projectName);
    }, `Can't change the folder of ${projectName}: `);
  }

  function handleSaveSettings() {
    if (!draft || !dirty || conflict) return;
    return saveSettings(async () => {
      const feed = overviews.get(projectName);
      const started = feed?.version;
      const updated = await window.omgui.saveProjectSettings(projectName, draft);
      setEditor(current => current?.draft === draft && current.overview.revision === draft.revision
        ? projectEditor(updated) : current);
      if (feed && started !== undefined && feed === overviews.get(projectName)) void feed.commit(started, updated);
      else void refresh();
    });
  }

  function handleRevertSettings() {
    if (!overview || savingSettings) return;
    setEditor(projectEditor(overview));
    setSettingsError(undefined);
  }

  function handleAddPin() {
    if (!draft) return;
    const result = addPinnedFile(draft.pinned, newPinPath, newPinNote);
    if (!result.added) return;
    setDraft({...draft, pinned: result.pinned});
    setNewPinPath('');
    setNewPinNote('');
  }

  async function handleToggleExcluded(sessionId: string, included: boolean) {
    if (togglingSessionId) return;
    setTogglingSessionId(sessionId);
    setSettingsError(undefined);
    try {
      await window.omgui.setProjectSessionIncluded(sessionId, included);
      await refresh();
    } catch (error) {
      setSettingsError(`Can't change the session's context toggle: ${errorMessage(error)}`);
    } finally {
      setTogglingSessionId(null);
    }
  }

  const sessionsCount = overview?.sessions.length ?? null;
  const conflict = dirty && draft?.revision !== overview?.revision;
  const statusText = settingsError ?? (conflict
    ? 'Settings changed elsewhere. Revert to load the latest version.'
    : savingSettings
      ? 'Saving…'
      : dirty
        ? 'Unsaved changes'
        : 'All changes saved');

  return (
    <VStack as="section" aria-label={`Project ${projectName}`} className="standalone-projects" gap={3}>
      <HStack gap={2} align="center" justify="between" wrap="wrap">
        <VStack gap={1}>
          <HStack gap={2} align="center" wrap="wrap">
            <Button label="← All projects" size="sm" variant="ghost" onClick={back} />
            <Heading level={2}>{projectName}</Heading>
          </HStack>
          {overview && (
            <HStack gap={2} align="center" wrap="wrap">
              <Text type="supporting" color="secondary" wordBreak="break-all">
                {overview.cwd ?? 'No folder'} · {sessionCountLabel(overview.sessions.length)}
              </Text>
              <Button
                label={overview.cwd ? 'Change folder…' : 'Set folder…'}
                size="sm"
                variant="ghost"
                isLoading={changingFolder}
                onClick={handleChangeFolder}
              />
            </HStack>
          )}
        </VStack>
        <HStack gap={2} align="center" wrap="wrap">
          <Button label="New chat" size="sm" variant="primary" onClick={() => onNewInProject(projectName)} />
          <PinButton id={projectName} pinned={projectPins?.has(projectName)} onPin={onPinProject} variant="secondary" />
          <Button label="Rename…" size="sm" variant="secondary" onClick={() => setAction({kind: 'rename', project: projectName})} />
          <Button label="Refresh" size="sm" variant="ghost" isLoading={loading} onClick={refresh} />
        </HStack>
      </HStack>

      {error && (
        <VStack gap={2} hAlign="start">
          <ListNotice error>{`Can't load project ${projectName}: ${error}`}</ListNotice>
          <Button label="Retry" size="sm" variant="secondary" onClick={refresh} />
        </VStack>
      )}

      {!overview && !error && (
        <Text role="status" type="supporting" color="secondary">Loading project…</Text>
      )}

      {overview && draft && (
        <>
          <Card>
            <VStack gap={3}>
              <VStack gap={1}>
                <Heading level={3}>Shared instructions</Heading>
                <Text type="supporting" color="secondary">
                  Given to every chat in this project, like a CLAUDE.md for the whole project.
                </Text>
                <TextArea
                  label="Shared instructions"
                  isLabelHidden
                  placeholder="Conventions, constraints, where things live…"
                  rows={5}
                  width="100%"
                  value={draft.instructions}
                  isReadOnly={savingSettings}
                  onChange={instructions => setDraft({...draft, instructions})}
                />
              </VStack>

              <VStack gap={2}>
                <Heading level={3}>Pinned files</Heading>
                {draft.pinned.length === 0 ? (
                  <Text type="supporting" color="secondary">
                    No pinned files. Type the path of a file every chat should know about.
                  </Text>
                ) : (
                  <List edge="flush" density="compact" hasDividers>
                    {draft.pinned.map((pin, index) => (
                      <ListItem
                        key={pin.path}
                        label={pin.note ? `${pin.path} · ${pin.note}` : pin.path}
                        endContent={
                          <Button
                            label="Remove"
                            size="sm"
                            variant="ghost"
                            isDisabled={savingSettings}
                            onClick={() => setDraft({...draft, pinned: removePinnedFile(draft.pinned, index)})}
                          />
                        }
                      />
                    ))}
                  </List>
                )}
                <HStack gap={2} align="end" wrap="wrap">
                  <StackItem size="fill">
                    <TextInput
                      label="File path"
                      placeholder="src/main.ts"
                      value={newPinPath}
                      isReadOnly={savingSettings}
                      width="100%"
                      onChange={setNewPinPath}
                      onEnter={handleAddPin}
                    />
                  </StackItem>
                  <StackItem size="fill">
                    <TextInput
                      label="Why it matters (optional)"
                      placeholder="Why it matters (optional)"
                      value={newPinNote}
                      isReadOnly={savingSettings}
                      width="100%"
                      onChange={setNewPinNote}
                      onEnter={handleAddPin}
                    />
                  </StackItem>
                  <Button
                    label="Add pin"
                    size="sm"
                    variant="secondary"
                    isDisabled={savingSettings || !newPinPath.trim()}
                    onClick={handleAddPin}
                  />
                </HStack>
              </VStack>

              <VStack gap={1}>
                <Heading level={3}>Digest model</Heading>
                <Text type="supporting" color="secondary">
                  Model or role that writes session digests. Empty uses omp’s smol role.
                </Text>
                <TextInput
                  label="Digest model"
                  isLabelHidden
                  placeholder="@smol"
                  value={draft.digestModel ?? ''}
                  isReadOnly={savingSettings}
                  width="100%"
                  onChange={value => setDraft({...draft, digestModel: value || null})}
                />
              </VStack>

              <HStack gap={2} align="center" justify="between" wrap="wrap">
                <ListNotice error={!!settingsError || !!conflict}>{statusText}</ListNotice>
                <HStack gap={2}>
                  <Button
                    label="Revert"
                    size="sm"
                    variant="ghost"
                    isDisabled={!dirty || savingSettings}
                    onClick={handleRevertSettings}
                  />
                  <Button
                    label={savingSettings ? 'Saving…' : 'Save'}
                    size="sm"
                    variant="primary"
                    isLoading={savingSettings}
                    isDisabled={!dirty || savingSettings || conflict}
                    onClick={handleSaveSettings}
                  />
                </HStack>
              </HStack>
            </VStack>
          </Card>

          <Card>
            <VStack gap={2}>
              <HStack gap={2} align="center">
                <Heading level={3}>Sessions</Heading>
                <Badge label={overview.sessions.length} />
              </HStack>
              <Text type="supporting" color="secondary">
                Each session’s digest is shared with new chats in this project. Turn a session off to keep it out.
              </Text>
              {overview.sessions.length === 0 ? (
                <Text color="secondary">No sessions in this project yet.</Text>
              ) : (
                <List edge="flush" density="compact" hasDividers>
                  {overview.sessions.map(session => {
                    const title = session.title?.trim() || 'Untitled session';
                    const status = digestStatusText(session);
                    return (
                      <ListItem
                        key={session.id}
                        label={
                          <VStack gap={0.5}>
                            <Text weight="semibold">{title}</Text>
                            <Text type="supporting" color="secondary"
                              style={status.tone === 'warn' ? {color: 'var(--color-text-warning)'} : undefined}>
                              {formatProjectSessionMeta(session, now, status)}
                            </Text>
                            {session.digestSummary && (
                              <Text type="supporting" color="secondary">{session.digestSummary}</Text>
                            )}
                            {session.digestDecisions.map((decision, idx) => (
                              <Text key={idx} type="supporting" color="secondary">• {decision}</Text>
                            ))}
                          </VStack>
                        }
                        endContent={
                          <HStack gap={2} align="center" wrap="wrap">
                            <CheckboxInput
                              label="In context"
                              size="sm"
                              value={!session.excluded}
                              isDisabled={togglingSessionId === session.id}
                              onChange={included => void handleToggleExcluded(session.id, included)}
                            />
                            <Button label="Open" size="sm" variant="ghost" onClick={() => onSelectSession(session.id)} />
                          </HStack>
                        }
                      />
                    );
                  })}
                </List>
              )}
            </VStack>
          </Card>

          <Card>
            <VStack gap={2}>
              <Heading level={3}>Delete project</Heading>
              <Text type="supporting" color="secondary">{deleteProjectDescription(sessionsCount)}</Text>
              <HStack gap={2} hAlign="end" wrap="wrap">
                <Button label="Delete project" size="sm" variant="secondary"
                  onClick={() => setAction({kind: 'delete', project: projectName})} />
              </HStack>
            </VStack>
          </Card>
        </>
      )}

      {dialog}
    </VStack>
  );
}
