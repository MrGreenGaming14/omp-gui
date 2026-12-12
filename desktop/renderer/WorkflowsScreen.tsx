import {useMemo, useRef, useState} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {VStack} from '@astryxdesign/core/Layout';
import {Heading, Text} from '@astryxdesign/core/Text';
import type {ManagedRules, Workflow, WorkflowChange} from '../shared/domainScreens';
import {Feedback, ModelSelectors, POLL_MS, ResourceStatus, Screen, splitSelectors, useApplyModel, useDomainResource, type SessionTarget} from './domainScreenControls';

const loadWorkflows = (_isCurrent: () => boolean, revision: string | null) => window.omgui.workflowDefinitions(revision);
const loadCatalog = () => window.omgui.modelsCatalog();
const emptyRules: ManagedRules = {kind: 'managed', name: '', description: '', allowed: [], disallowed: [], notes: '', routing: [], steps: [], blocks: []};
const emptyWorkflow: Workflow = {role: '', models: [], rules: emptyRules};

type RoutingReader = (isCurrent: () => boolean) => Promise<Map<string, boolean> | undefined> | undefined;
function routingReader(session: string | null, pending: Set<string | null>): RoutingReader {
  // Only reuse this session's projection after native validation, and never
  // extend its lifetime on a hit. The next regular poll reads the files again.
  let recent: {stamp: string; enabled: Map<string, boolean>; until: number} | undefined;
  let expiry: number | undefined;
  async function read(isCurrent: () => boolean) {
    const now = performance.now();
    const previous = recent && now < recent.until ? recent : undefined;
    const listing = await window.omgui.workflowAgents(session, previous?.stamp ?? null);
    if (!isCurrent()) return;
    if (!listing) return previous?.enabled;
    const enabled = new Map<string, boolean>();
    for (const agent of listing.agents) enabled.set(agent.name, !!enabled.get(agent.name) || agent.enabled);
    recent = listing.stamp ? {stamp: listing.stamp, enabled, until: now + POLL_MS} : undefined;
    // A form left on raw Markdown stops polling; release even the compact map.
    window.clearTimeout(expiry);
    if (recent) expiry = window.setTimeout(() => { recent = undefined; }, POLL_MS);
    return enabled;
  }
  return (isCurrent: () => boolean) => {
    if (pending.has(session)) return;
    pending.add(session);
    return read(isCurrent).finally(() => pending.delete(session));
  };
}

type Access = 'allow' | 'disallow' | '';
function ManagedFields({rules, loadAgents, update}: {
  rules: ManagedRules;
  loadAgents: RoutingReader;
  update: (value: ManagedRules) => void;
}) {
  const routing = useRef<HTMLFieldSetElement>(null);
  const {value: agents, error, reload} = useDomainResource(loadAgents, routing);
  const rows = useMemo(() => {
    // Keep listing order, then any names still referenced by the draft.
    const access = new Map<string, Access>();
    if (agents) for (const name of agents.keys()) access.set(name, '');
    for (const name of rules.allowed) access.set(name, 'allow');
    for (const name of rules.disallowed) if (access.get(name) !== 'allow') access.set(name, 'disallow');
    const notes = new Map<string, string>();
    for (const {agent, note} of rules.routing) if (!notes.has(agent)) notes.set(agent, note);
    return Array.from(access, ([agent, value]) => ({agent, access: value, note: notes.get(agent) ?? ''}));
  }, [agents, rules.allowed, rules.disallowed, rules.routing]);
  function setAccess(agent: string, access: Access) {
    const allowed = rules.allowed.filter(name => name !== agent);
    const disallowed = rules.disallowed.filter(name => name !== agent);
    if (access === 'allow') allowed.push(agent);
    if (access === 'disallow') disallowed.push(agent);
    update({...rules, allowed, disallowed, routing: access === 'allow' ? rules.routing : rules.routing.filter(note => note.agent !== agent)});
  }
  function moveStep(index: number, to: number) {
    const steps = [...rules.steps];
    [steps[index], steps[to]] = [steps[to], steps[index]];
    update({...rules, steps});
  }
  return <>
    <ResourceStatus error={error} reload={reload} loading={!agents} />
    <label>Name<input value={rules.name} required onChange={event => update({...rules, name: event.currentTarget.value})} /></label>
    <label>Description<input value={rules.description} onChange={event => update({...rules, description: event.currentTarget.value})} /></label>
    <fieldset ref={routing}>
      <legend>Agent routing</legend>
      {!rows.length && <Text type="supporting">No agent definitions to route to.</Text>}
      <VStack gap={2}>{rows.map(({agent, access, note}) =>
        <VStack gap={1} key={agent}>
          <label>{agent}{!agents?.get(agent) && ' (disabled or unavailable)'}
            <select value={access} onChange={event => {
              const next = event.currentTarget.value;
              if (next === 'allow' || next === 'disallow' || next === '') setAccess(agent, next);
            }}>
              <option value="">Not set</option><option value="allow">Allow</option><option value="disallow">Disallow</option>
            </select></label>
          {access === 'allow' && <label>Routing note for {agent}<input value={note} placeholder="When to use this agent" onChange={event => {
            const value = event.currentTarget.value;
            const routing = rules.routing.filter(row => row.agent !== agent);
            if (value.trim()) routing.push({agent, note: value});
            update({...rules, routing});
          }} /></label>}
        </VStack>
      )}</VStack>
    </fieldset>
    <fieldset>
      <legend>Steps</legend>
      <VStack gap={2}>{rules.steps.map((step, index) => <VStack key={index} gap={1}>
        <label>Step {index + 1}<input value={step} onChange={event => update({...rules, steps: rules.steps.map((value, at) => at === index ? event.currentTarget.value : value)})} /></label>
        <VStack className="preferences-actions" gap={2}>
          <Button label={`Move step ${index + 1} up`} size="sm" type="button" variant="ghost" isDisabled={index === 0} onClick={() => moveStep(index, index - 1)} />
          <Button label={`Move step ${index + 1} down`} size="sm" type="button" variant="ghost" isDisabled={index + 1 === rules.steps.length} onClick={() => moveStep(index, index + 1)} />
          <Button label={`Remove step ${index + 1}`} size="sm" type="button" variant="ghost" onClick={() => update({...rules, steps: rules.steps.filter((_, at) => at !== index)})} />
        </VStack>
      </VStack>)}</VStack>
      <Button label="Add step" type="button" size="sm" variant="secondary" onClick={() => update({...rules, steps: [...rules.steps, '']})} />
    </fieldset>
    <fieldset>
      <legend>Rule blocks</legend>
      <VStack gap={2}>{rules.blocks.map((block, index) => <VStack key={index} gap={1}>
        <label>Block {index + 1} heading<input value={block.heading} onChange={event => update({...rules,
          blocks: rules.blocks.map((value, at) => at === index ? {...value, heading: event.currentTarget.value} : value)})} /></label>
        <label>Block {index + 1} Markdown<textarea value={block.text} onChange={event => update({...rules,
          blocks: rules.blocks.map((value, at) => at === index ? {...value, text: event.currentTarget.value} : value)})} /></label>
        <Button label={`Remove block ${index + 1}`} size="sm" type="button" variant="ghost" onClick={() => update({...rules, blocks: rules.blocks.filter((_, at) => index !== at)})} />
      </VStack>)}</VStack>
      <Button label="Add block" type="button" size="sm" variant="secondary" onClick={() => update({...rules, blocks: [...rules.blocks, {heading: '', text: ''}]})} />
    </fieldset>
    <label>Notes<textarea value={rules.notes} onChange={event => update({...rules, notes: event.currentTarget.value})} /></label>
  </>;
}

function copyWorkflow(workflow: Workflow): Workflow {
  const {rules, models, role} = workflow;
  switch (rules.kind) {
    case 'managed': return {role: '', models, rules: {...rules, name: `${rules.name} copy`}};
    case 'external': case 'handWritten': return {role: '', models, rules: {...emptyRules, name: `${role} copy`, notes: rules.text}};
    case 'none': return {role: '', models, rules: {...emptyRules, name: `${role} copy`}};
  }
}

export function WorkflowsScreen(target: SessionTarget) {
  const screen = useRef<HTMLElement>(null);
  const definitions = useDomainResource(loadWorkflows, screen);
  const catalog = useDomainResource(loadCatalog);
  const {session} = target;
  const [pendingAgents] = useState(() => new Set<string | null>());
  const loadAgents = useMemo(() => routingReader(session, pendingAgents), [session, pendingAgents]);
  const apply = useApplyModel(target);
  const [editor, setEditor] = useState<{revision: string; previousRole: string | null; draft: Workflow; models: string}>();
  const [busy, setBusy] = useState(false);
  const [feedback, setFeedback] = useState<{error?: string; notice?: string}>({});
  const data = definitions.value;
  const revision = editor?.revision ?? data?.revision;
  const previousRole = editor?.previousRole ?? null;
  const draft = editor?.draft ?? emptyWorkflow;
  const modelText = editor?.models ?? '';
  const conflict = data?.revision !== revision;
  function choose(workflow?: Workflow, copy = false, baseline = data?.revision) {
    const next = workflow && copy ? copyWorkflow(workflow) : workflow ?? emptyWorkflow;
    setFeedback({});
    setEditor(baseline ? {revision: baseline, previousRole: copy ? null : workflow?.role ?? null, draft: next, models: next.models.join(', ')} : undefined);
  }
  function update(next: Workflow, models = modelText) {
    if (!revision) return;
    setEditor({revision, previousRole, draft: next, models});
  }
  async function save(change: WorkflowChange) {
    if (busy || !data || !revision || conflict) return;
    setBusy(true);
    setFeedback({});
    try {
      const saved = await window.omgui.workflowEdit(revision, change);
      if (!saved) return;
      definitions.setValue(saved);
      let selected;
      if (change.kind === 'save') {
        const name = change.workflow.role.trim();
        selected = saved.workflows.find(row => row.role === name || !name && !data.workflows.some(old => old.role === row.role));
      }
      choose(selected, false, saved.revision);
      setFeedback({notice: change.kind === 'delete' ? 'Workflow deleted.' : 'Workflow saved.'});
    } catch (cause) { setFeedback({error: String(cause)}); }
    finally { setBusy(false); }
  }
  return <Screen title="Workflows" ref={screen}>
    <Text type="supporting">Route omp model roles to agents and persist their instructions in RULES.md. Choose Use role to apply a role to the current or next omp session.</Text>
    <ResourceStatus loading={!data} error={definitions.error} reload={definitions.reload} />
    {data && <>
      <VStack className="preferences-actions" gap={2}>
        <Button label="New workflow" variant="secondary" size="sm" isDisabled={busy} onClick={() => choose()} />
        <Button label="Refresh workflows" variant="ghost" size="sm" isDisabled={busy} onClick={definitions.reload} />
      </VStack>
      <ul className="preferences-list" aria-label="Workflows">{data.workflows.map(workflow => <li key={workflow.role}>
        <VStack gap={0}><Text as="p">{workflow.role}{workflow.rules.kind === 'managed' && ` · ${workflow.rules.name}`}</Text>
          <Text type="supporting">{workflow.models.join(', ') || 'No model selectors'}</Text></VStack>
        <VStack className="preferences-actions" gap={2}>
          <Button label={`Edit ${workflow.role}`} variant="secondary" size="sm" aria-pressed={previousRole === workflow.role} isDisabled={busy} onClick={() => choose(workflow)} />
          {workflow.rules.kind !== 'none' && <Button label={`Copy ${workflow.role}`} size="sm" variant="ghost" isDisabled={busy} onClick={() => choose(workflow, true)} />}
          {apply.enabled && <Button label={`Use role ${workflow.role}`} size="sm" variant="ghost" isDisabled={apply.busy} onClick={() => void apply.apply('role', workflow.role)} />}
        </VStack>
      </li>)}</ul>
      <Feedback error={apply.error} notice={apply.notice} />
      <Heading level={3}>{previousRole ? `Edit ${previousRole}` : 'New workflow'}</Heading>
      <Feedback error={feedback.error ?? (conflict ? 'Workflow files changed on disk. Reload the saved workflow before saving.' : undefined)} notice={feedback.notice} />
      {conflict && <Button label="Reload saved workflow" size="sm" onClick={() => choose(data.workflows.find(row => row.role === previousRole))} />}
      <form className="preferences-fields" onSubmit={event => {
        event.preventDefault();
        void save({kind: 'save', previousRole, workflow: {...draft, models: splitSelectors(modelText)}});
      }}>
        <fieldset disabled={busy} className="preferences-fields">
          <label>Role<input value={draft.role} maxLength={128} readOnly={draft.rules.kind === 'external'}
            placeholder={previousRole ? '' : 'Generated from the workflow name if blank'} onChange={event => update({...draft, role: event.currentTarget.value})} /></label>
          {draft.rules.kind === 'external' && <Text type="supporting">This workflow was edited outside Oh My GUI and cannot be renamed here.</Text>}
          <ModelSelectors catalog={catalog.value} value={modelText} placeholder="provider/model, @default" onChange={value => update(draft, value)} />
          {draft.rules.kind === 'managed' ?
            <ManagedFields rules={draft.rules} loadAgents={loadAgents} update={rules => update({...draft, rules})} />
            : draft.rules.kind === 'none' ? <Text type="supporting">No RULES.md section for this role.</Text>
            : <label>Rules Markdown<textarea rows={8} value={draft.rules.text} onChange={event => {
              if (draft.rules.kind === 'external' || draft.rules.kind === 'handWritten') update({...draft, rules: {...draft.rules, text: event.currentTarget.value}});
            }} /></label>}
        </fieldset>
        <VStack className="preferences-actions" gap={2}>
          <Button label="Save workflow" type="submit" isDisabled={busy || conflict || previousRole === 'default'} />
          {previousRole && previousRole !== 'default' && <Button label="Delete workflow…" type="button" variant="secondary" size="sm" isDisabled={busy || conflict}
            onClick={() => void save({kind: 'delete', role: previousRole})} />}
        </VStack>
      </form>
    </>}
  </Screen>;
}
