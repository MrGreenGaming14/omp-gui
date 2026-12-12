import {useCallback, useRef, useState} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {VStack} from '@astryxdesign/core/Layout';
import {Heading, Text} from '@astryxdesign/core/Text';
import type {AgentChange, AgentDraft, AgentRef} from '../shared/domainScreens';
import type {PreferencesProject} from '../shared/preferences';
import {Feedback, ModelSelectors, ResourceStatus, Screen, splitSelectors, useDomainResource, type PollTarget} from './domainScreenControls';

const blank: AgentDraft = {name: '', description: '', model: [], thinking: '', tools: [], spawns: [], body: ''};
const loadCatalog = () => window.omgui.modelsCatalog();
const reference = ({id, revision}: AgentRef): AgentRef => ({id, revision});
function selection(agent?: AgentRef, draft: AgentDraft = blank, copy = false) {
  return {base: copy ? null : agent ?? null, template: copy ? agent ?? null : null,
    draft: copy ? {...draft, name: `${draft.name.slice(0, 59)}-copy`} : draft};
}

function Checks({legend, choices, values, onChange}: {legend: string; choices: string[]; values: string[]; onChange: (values: string[]) => void}) {
  return <fieldset>
    <legend>{legend}</legend>
    <VStack gap={1}>{[...new Set([...choices, ...values])].map(name => <label key={name}>
      <input type="checkbox" checked={values.includes(name)} onChange={event => onChange(event.currentTarget.checked
        ? [...values, name] : values.filter(value => value !== name))} /> {name}
    </label>)}</VStack>
  </fieldset>;
}

export function AgentDefinitionsScreen({session, embedded}: {session: string | null; embedded?: boolean}) {
  const actions = useRef<HTMLElement>(null);
  const [project, setProject] = useState<PreferencesProject | null>(null);
  const [picking, setPicking] = useState(false);
  const [error, setError] = useState<string>();
  const [scope, setScope] = useState<'session' | 'user'>('session');
  async function chooseProject() {
    setPicking(true);
    setError(undefined);
    try {
      const answer = await window.omgui.preferencesChooseProject();
      if (answer) setProject(answer);
    } catch (cause) { setError(String(cause)); }
    finally { setPicking(false); }
  }
  return <Screen title="Agent Definitions" embedded={embedded}>
    <Text type="supporting">Edit structured omp agent definitions for new sessions. Running sessions keep the definitions they already loaded.</Text>
    <VStack ref={actions} className="preferences-actions" gap={2}>
      <Button label={project ? 'Change project folder…' : 'Choose project folder…'} variant="secondary" size="sm" isDisabled={picking} onClick={() => void chooseProject()} />
      {(project || session && scope === 'session') && <Button label="Show user agents only" size="sm" variant="ghost" isDisabled={picking}
        onClick={() => {setProject(null); setScope('user');}} />}
      {session && (project || scope === 'user') && <Button label="Use current session project" size="sm" variant="ghost" isDisabled={picking}
        onClick={() => {setProject(null); setScope('session');}} />}
    </VStack>
    {project && <Text as="p" type="supporting">{project.label}</Text>}
    <Feedback error={error} />
    <Definitions key={project ? `folder:${project.token}` : scope === 'session' && session ? `session:${session}` : 'user'}
      actions={actions} session={project || scope === 'user' ? null : session} projectToken={project?.token ?? null} />
  </Screen>;
}

function Definitions({actions, session, projectToken}: {actions: PollTarget; session: string | null; projectToken: string | null}) {
  const target = {session, projectToken};
  // The list already follows the mounted document. Wake deferred discovery on its first visible read.
  const [deferred] = useState(() => new Set<() => void>());
  const load = useCallback(() => {
    const request = window.omgui.agentDefinitions({session, projectToken});
    if (deferred.size) {
      for (const read of deferred) read();
      deferred.clear();
    }
    return request;
  }, [session, projectToken, deferred]);
  const tools = useCallback(() => window.omgui.agentDefinitionChoices({session, projectToken}), [session, projectToken]);
  const listing = useDomainResource(load, actions);
  const choices = useDomainResource(tools, actions, deferred);
  const catalog = useDomainResource(loadCatalog, actions, deferred);
  const [editor, setEditor] = useState(() => selection());
  const [modelText, setModelText] = useState('');
  const [busy, setBusy] = useState(false);
  const [feedback, setFeedback] = useState<{error?: string; notice?: string}>({});
  const agents = listing.value?.agents ?? [];
  const source = editor.base ?? editor.template;
  const selected = agents.find(agent => agent.id === source?.id);
  const current = editor.base && selected;
  const draft = editor.draft;
  const conflict = source !== null && selected?.revision !== source.revision;
  const clash = agents.find(agent => agent.id !== editor.base?.id && agent.name === draft.name.trim());
  const update = (changes: Partial<AgentDraft>) => setEditor({...editor, draft: {...draft, ...changes}});
  function show(next: typeof editor) {
    setEditor(next);
    setModelText(next.draft.model.join(', '));
    setFeedback({});
  }
  async function choose(agent?: AgentRef, copy = false) {
    if (busy) return;
    if (!agent) return show(selection());
    const ref = reference(agent);
    setBusy(true);
    try {
      show(selection(ref, await window.omgui.agentDefinitionDraft(target, ref), copy));
    } catch (cause) { setFeedback({error: String(cause)}); }
    finally { setBusy(false); }
  }
  async function save(change: AgentChange) {
    if (busy) return;
    setBusy(true);
    setFeedback({});
    try {
      const saved = await window.omgui.agentDefinitionEdit(target, change);
      if (!saved) return;
      listing.setValue(saved.listing);
      const row = saved.listing.agents.find(agent => agent.id === saved.selected);
      show(row && saved.draft ? selection(reference(row), saved.draft) : selection());
      setFeedback({notice: change.kind === 'delete' ? 'Agent deleted.' : change.kind === 'enabled'
        ? change.enabled ? 'Agent enabled.' : 'Agent disabled.' : 'Agent definition saved.'});
    } catch (cause) { setFeedback({error: String(cause)}); }
    finally { setBusy(false); }
  }
  return <>
    <ResourceStatus error={listing.error} reload={listing.reload} loading={!listing.value} />
    <ResourceStatus error={choices.error} reload={choices.reload} loading={!choices.value} />
    {listing.value && <VStack gap={2}>
      <VStack className="preferences-actions" gap={2}>
        <Button label="New agent" size="sm" variant="secondary" isDisabled={busy} onClick={() => choose()} />
        <Button label="Refresh agent list" size="sm" variant="ghost" isDisabled={busy} onClick={listing.reload} />
      </VStack>
      {listing.value.problems.length > 0 && <details><summary>Unreadable agent definitions ({listing.value.problems.length})</summary>
        <ul>{listing.value.problems.map(problem => <li key={problem}>{problem}</li>)}</ul>
      </details>}
      {agents.length === 0 && <Text as="p">No agents yet.</Text>}
      <ul className="preferences-list" aria-label="Agent definitions">{agents.map(agent => <li key={agent.id}>
        <VStack gap={0}><Text as="p">{agent.name}</Text><Text type="supporting">{agent.scope === 'user' ? 'User' : 'Project'}{agent.enabled ? '' : ' · Disabled'}</Text></VStack>
        <Button label={`Edit ${agent.name}`} variant="secondary" size="sm" aria-pressed={editor.base?.id === agent.id} isDisabled={busy} onClick={() => choose(agent)} />
      </li>)}</ul>
      <Heading level={3}>{current ? `Edit ${current.name}` : 'New agent'}</Heading>
      <Feedback error={feedback.error ?? (conflict ? 'This definition changed on disk. Reload it before saving.' : undefined)} notice={feedback.notice} />
      {conflict && <Button label="Reload definition" size="sm" isDisabled={busy} onClick={() => void choose(selected, !!editor.template)} />}
      <form className="preferences-fields" onSubmit={event => {
        event.preventDefault();
        if (conflict || !choices.value) return;
        void save({kind: 'save', base: editor.base, template: editor.template, replace: clash ? reference(clash) : null,
          draft: {...draft, model: splitSelectors(modelText)}});
      }}>
        <fieldset disabled={busy} className="preferences-fields">
          {!editor.base && <label>Template<select value={editor.template?.id ?? ''} onChange={event => choose(agents.find(agent => agent.id === event.currentTarget.value), true)}>
            <option value="">Blank</option>
            {agents.map(agent => <option key={agent.id} value={agent.id}>Copy of {agent.name} ({agent.scope})</option>)}
          </select></label>}
          <label>Name<input value={draft.name} required maxLength={64} onChange={event => update({name: event.currentTarget.value})} /></label>
          <label>Description<input value={draft.description} required onChange={event => update({description: event.currentTarget.value})} /></label>
          <ModelSelectors catalog={catalog.value} value={modelText} placeholder="omp default" onChange={setModelText} />
          <label>Thinking level<select value={draft.thinking} onChange={event => update({thinking: event.currentTarget.value})}>
            <option value="">Default</option>
            {draft.thinking && !choices.value?.thinking.includes(draft.thinking) && <option>{draft.thinking}</option>}
            {choices.value?.thinking.map(level => <option key={level}>{level}</option>)}
          </select></label>
          <Checks legend="Tools" choices={choices.value?.tools ?? []} values={draft.tools} onChange={values => update({tools: values})} />
          {choices.value?.toolNotice && <Text type="supporting">{choices.value.toolNotice}</Text>}
          {!draft.tools.length && <Text type="supporting">No tools selected: use omp’s default tools.</Text>}
          <Checks legend="May spawn" choices={agents.map(agent => agent.name).filter(name => name !== draft.name.trim())} values={draft.spawns} onChange={values => update({spawns: values})} />
          <label>Prompt<textarea rows={8} value={draft.body} onChange={event => update({body: event.currentTarget.value})} /></label>
        </fieldset>
        <VStack className="preferences-actions" gap={2}>
          <Button label={clash ? 'Replace agent…' : 'Save agent'} type="submit" isDisabled={busy || conflict || !choices.value} />
          {current && !conflict && editor.base && <>
            <Button label={current.enabled ? 'Disable agent' : 'Enable agent'} type="button" size="sm" variant="secondary" isDisabled={busy}
              onClick={() => void save({kind: 'enabled', base: reference(current), enabled: !current.enabled})} />
            <Button label="Delete agent…" type="button" size="sm" variant="secondary" isDisabled={busy} onClick={() => void save({kind: 'delete', base: reference(current)})} />
          </>}
        </VStack>
      </form>
    </VStack>}
  </>;
}
