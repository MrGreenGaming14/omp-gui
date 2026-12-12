import {useCallback, useEffect, useId, useLayoutEffect, useRef, useState, type FormEvent, type ReactNode, type RefObject} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {Dialog, DialogHeader} from '@astryxdesign/core/Dialog';
import {HStack, VStack} from '@astryxdesign/core/Layout';
import {SegmentedControl, SegmentedControlItem} from '@astryxdesign/core/SegmentedControl';
import {Switch} from '@astryxdesign/core/Switch';
import {Heading, Text} from '@astryxdesign/core/Text';
import {AccountsPanel} from './AccountsPanel';
import {AgentDefinitionsScreen} from './AgentDefinitionsScreen';
import {publishGlowSettings} from './composerGlowSettings';
import {splitSelectors, useDomainResource} from './domainScreenControls';
import {remoteFeed} from './remoteFeed';
import {ThemeAppearance} from './ThemeAppearance';
import {ToolsPanel} from './ToolsPanel';
import type {ModelSettings} from '../shared/domainScreens';
import {CHAT_LINE_LENGTH_MAX, CHAT_LINE_LENGTH_MIN, CHAT_TEXT_SIZE_DEFAULT, CHAT_TEXT_SIZE_MAX, CHAT_TEXT_SIZE_MIN,
  CHAT_TEXT_SIZE_STEP, MAX_RULE_BYTES, parseInteropLimit, type BusySendMode, type ComposerGlowSettings, type DocumentKey, type DocumentRow,
  type DocumentTab, type InteropLimits, type RoleInventory, type PreferencesDocument, type PreferencesProject,
  type PreferencesSettings, type Selectors, type SettingEdit} from '../shared/preferences';
import './preferences.css';

const utf8 = new TextEncoder();
const settingsFeed = remoteFeed(() => window.omgui.preferencesSettings(), 'focus');
const rolesFeed = remoteFeed(() => window.omgui.preferencesModelRoles());
let chosenProject: PreferencesProject | null = null;

function applyPreferences(settings: PreferencesSettings) {
  const {reduceMotion, chatLineLength, chatTextSize} = settings;
  const root = document.documentElement;
  if (reduceMotion === null) delete root.dataset.omguiReduceMotion;
  else root.dataset.omguiReduceMotion = String(reduceMotion);
  if (chatLineLength === null) root.style.removeProperty('--omgui-chat-width');
  else root.style.setProperty('--omgui-chat-width', `${chatLineLength}ch`);
  if (chatTextSize === CHAT_TEXT_SIZE_DEFAULT) root.style.removeProperty('--omgui-chat-text-scale');
  else root.style.setProperty('--omgui-chat-text-scale', String(chatTextSize / 100));
  publishGlowSettings(settings.composerGlow, settings.reduceMotion);
}

export function useDesktopPreferences() {
  const [busyMessageMode, setBusyMessageMode] = useState<BusySendMode>('queue');
  // A failed read leaves preferences unchanged. The Settings panel shows the error.
  useEffect(() => settingsFeed.subscribe(settings => {
    applyPreferences(settings);
    setBusyMessageMode(settings.busyMessageMode);
  }), []);
  return busyMessageMode;
}

function LoadState({error, reload}: {error?: string; reload: () => void}) {
  if (!error) return <p role="status">Loading…</p>;
  return <><p className="preferences-error" role="alert">{error}</p><Button label="Retry" size="sm" onClick={reload} /></>;
}

function Actions({children}: {children: ReactNode}) {
  return <div className="preferences-actions">{children}</div>;
}

function Notice({message, error}: {message?: string; error?: string}) {
  return <>{error && <p className="preferences-error" role="alert">{error}</p>}{message && <p role="status">{message}</p>}</>;
}

const names: Record<DocumentTab, string> = {rules: 'Rules', agents: 'Agents', skills: 'Skills'};
const descriptions: Record<DocumentTab, string> = {
  rules: 'Edit instruction files and rules used by omp and supported harnesses. Which files are loaded depends on the harness.',
  agents: 'Agent definitions available in omp’s global and project agents folders.',
  skills: 'Skills available in omp’s global and project skills folders.',
};
const scopeName: Record<DocumentKey['scope'], string> = {global: 'All projects', project: 'This project'};

export interface ChatRulesContext {
  harness?: string | null;
  project?: string | null;
  remote: boolean;
}

function ChatRulesSummary({harness, project, remote}: ChatRulesContext) {
  return <VStack gap={1}>
    <Heading level={3}>Instructions for this chat</Heading>
    {project && <Text type="supporting">Project: {project}</Text>}
    <Text as="p" type="supporting">
      {remote
        ? 'This chat runs on another machine. The files below are local and do not show the rules for the remote chat.'
        : harness === 'omp'
          ? 'omp discovers instructions in its agent folder and the working directory. OMGUI does not receive a list of the files omp actually loaded.'
          : 'The harness and the App rules setting in Settings → Interop determine which instructions apply. This list is not a record of what was sent to the model.'}
    </Text>
    {!remote && <Text as="p" type="supporting">
      Rules are instructions, not tool permissions or Chat mode. To inspect editable project rules, choose this chat’s working folder below.
    </Text>}
  </VStack>;
}

function RuleEditor({document, documentKey, path, project, onSaved, onBack}: {
  document: PreferencesDocument; documentKey: DocumentKey; path: string; project: string | null;
  onSaved: (document: PreferencesDocument) => void; onBack: () => void;
}) {
  // DOM textareas normalize newlines. Compare like with like; native preserves CRLF on disk.
  const original = document.text.replace(/\r\n?/g, '\n');
  const [draft, setDraft] = useState<PreferencesDocument>();
  const text = draft?.text ?? original;
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string>();
  const [notice, setNotice] = useState<string>();
  const dirty = draft !== undefined;
  const tooLarge = text.length > MAX_RULE_BYTES || utf8.encode(text).length > MAX_RULE_BYTES;
  const revision = draft ? draft.revision : document.revision;
  const canSave = !busy && !tooLarge && dirty && (revision !== null || !!text.trim());

  async function edit(next: string | null) {
    if (busy) return;
    setBusy(true);
    setError(undefined);
    setNotice(undefined);
    try {
      const saved = await window.omgui.preferencesEditRule(project, {key: documentKey, revision, text: next});
      if (saved) {
        onSaved(saved);
        setDraft(undefined);
        setNotice(next === null ? 'Rule deleted.' : 'Rule saved.');
      }
    } catch (cause) {
      setError(String(cause));
    } finally {
      setBusy(false);
    }
  }

  return <form className="preferences-fields" onSubmit={event => {event.preventDefault(); if (canSave) void edit(text);}}>
    <Text type="supporting" className="preferences-path">{path}</Text>
    <label>Rule Markdown
      <textarea autoFocus spellCheck={false} className="preferences-code" value={text} disabled={busy}
        onChange={event => {
          const text = event.currentTarget.value;
          setDraft(text === original ? undefined : {revision, text});
        }} />
    </label>
    <Notice error={tooLarge ? 'Rule text must be at most 256 KiB.' : error} message={notice} />
    <Actions>
      <Button type="submit" variant="primary" label="Save rule" isDisabled={!canSave} />
      {document.revision && <Button type="button" variant="secondary" label="Delete rule" isDisabled={busy || dirty} onClick={() => void edit(null)} />}
      {dirty && <Button type="button" variant="ghost" label="Discard changes" isDisabled={busy} onClick={() => setDraft(undefined)} />}
      <Button type="button" variant="ghost" label="Back to rules" isDisabled={busy || dirty} onClick={onBack} />
    </Actions>
  </form>;
}

function OpenDocument({selection, project, onChanged, onBack}: {
  selection: DocumentRow; project: string | null; onChanged: () => void; onBack: () => void;
}) {
  const {key, path} = selection;
  const fetch = useCallback(() => window.omgui.preferencesReadDocument(project, key), [project, key]);
  const {value, setValue, error, reload} = useDomainResource(fetch);
  const editable = key.kind === 'rules' || key.kind === 'instructions';
  return <>
    <Heading level={3}>{key.name}</Heading>
    {!value ? <><LoadState error={error} reload={reload} /><Button size="sm" label="Back to documents" onClick={onBack} /></>
      : editable ? <RuleEditor document={value} documentKey={key} path={path} project={project} onBack={onBack}
          onSaved={saved => {setValue(saved); onChanged();}} />
      : <>
        <Text type="supporting" className="preferences-path">{path}</Text>
        {value.revision === null ? <p>This document no longer exists.</p> : <pre className="preferences-code">{value.text}</pre>}
        <Button size="sm" label="Back to documents" onClick={onBack} />
      </>}
  </>;
}

function NewRule({project, onSelect, onBack}: {
  project: PreferencesProject | null; onSelect: (row: DocumentRow) => void; onBack: () => void;
}) {
  const [name, setName] = useState('');
  const [scope, setScope] = useState<DocumentKey['scope']>(project ? 'project' : 'global');
  const valid = /^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$/.test(name);
  function open(event: FormEvent<HTMLFormElement>) {
    event.preventDefault();
    if (!valid) return;
    const filename = `${name}.md`;
    const prefix = scope === 'global' ? '~/.omp/agent/rules' : '.omp/rules';
    onSelect({key: {kind: 'rules', scope, name: filename}, path: `${prefix}/${filename}`, exists: false});
  }
  return <form onSubmit={open} className="preferences-fields">
    <label>Rule name<input autoFocus autoComplete="off" value={name} maxLength={64}
      onChange={event => setName(event.currentTarget.value)} /></label>
    <label>Scope<select value={scope} onChange={event => setScope(event.currentTarget.value === 'project' ? 'project' : 'global')}>
      <option value="global">All projects</option>
      {project && <option value="project">This project</option>}
    </select></label>
    <Actions><Button type="submit" variant="primary" label="Edit rule" isDisabled={!valid} />
      <Button label="Cancel" variant="ghost" onClick={onBack} /></Actions>
  </form>;
}

function DocumentConfigs({tab, chatRules}: {tab: DocumentTab; chatRules?: ChatRulesContext}) {
  // A Configs folder chosen earlier may belong to a different chat.
  const [project, setProject] = useState(chatRules ? null : chosenProject);
  const [picking, setPicking] = useState(false);
  const [pickError, setPickError] = useState<string>();
  const [selection, setSelection] = useState<DocumentRow>();
  const [creating, setCreating] = useState(false);
  const fetch = useCallback(() => window.omgui.preferencesDocuments(project?.token ?? null, tab), [project, tab]);
  const {value, error, reload} = useDomainResource(fetch);
  async function chooseProject() {
    setPicking(true);
    setPickError(undefined);
    try {
      const next = await window.omgui.preferencesChooseProject();
      if (next) {
        chosenProject = next;
        setProject(next);
      }
    } catch (cause) {
      setPickError(String(cause));
    } finally {
      setPicking(false);
    }
  }
  const listing = !selection && !creating;
  return <>
    {chatRules && <ChatRulesSummary {...chatRules} />}
    <Heading level={2}>{names[tab]}</Heading>
    <Text type="supporting">{descriptions[tab]}</Text>
    {selection ? <OpenDocument selection={selection} project={project?.token ?? null} onChanged={reload} onBack={() => setSelection(undefined)} />
      : creating ? <NewRule project={project} onSelect={row => {setCreating(false); setSelection(row);}} onBack={() => setCreating(false)} />
      : null}
    {listing && <>
      <Actions>
        {project && <Button variant="ghost" size="sm" label="Show global files only" isDisabled={picking}
          onClick={() => {chosenProject = null; setProject(null);}} />}
        <Button variant="secondary" size="sm" label={project ? 'Change project folder…' : 'Choose project folder…'} isDisabled={picking} onClick={() => void chooseProject()} />
        {tab === 'rules' && <Button variant="secondary" size="sm" label="New rule" isDisabled={picking} onClick={() => setCreating(true)} />}
        <Button variant="ghost" size="sm" label="Refresh" isDisabled={picking} onClick={reload} />
      </Actions>
      <Text type="supporting" className="preferences-path">{project?.label ?? 'Choose a folder to include project files.'}</Text>
      <Notice error={pickError} />
      {!value || error ? <LoadState error={error} reload={reload} /> : value.length === 0 ? <p>No {tab} found.</p>
        : <ul className="preferences-list">{value.map(row => <li key={`${row.key.scope}:${row.key.kind}:${row.key.name}`}>
          <div><strong>{row.key.name}</strong><p>{scopeName[row.key.scope]} · {row.path}
            {row.key.name.endsWith('.md.disabled') ? ' · Disabled' : ''}</p></div>
          <Button size="sm" variant="secondary" label={row.exists ? `Open ${row.key.name}` : `Create ${row.key.name}`}
            isDisabled={picking} onClick={() => setSelection(row)} />
        </li>)}</ul>}
    </>}
  </>;
}

const emptySelectors: Selectors = {candidates: [], fallbacks: []};

function newRoleDraft(target: string) {
  return {target, before: emptySelectors, candidates: '', fallbacks: ''};
}

export function ModelRoles({settings}: {settings?: ModelSettings}) {
  const [value, setValue] = useState<RoleInventory>();
  const [error, setError] = useState<string>();
  useEffect(() => rolesFeed.subscribe(setValue, setError), []);
  // A read shared on mount may predate a new settings snapshot, even at equal revisions.
  const lastSettings = useRef(settings);
  useEffect(() => {
    if (settings !== lastSettings.current) {
      lastSettings.current = settings;
      void rolesFeed.refresh();
    }
  }, [settings]);
  const [role, setRole] = useState('default');
  const [creating, setCreating] = useState(false);
  const [draft, setDraft] = useState<{target: string; before: Selectors; candidates: string; fallbacks: string}>();
  const [busy, setBusy] = useState(false);
  const [notice, setNotice] = useState<string>();
  const [saveError, setSaveError] = useState<string>();
  const selected = value?.roles.find(item => item.role === role);
  const moved = draft && draft.target !== value?.target;
  const before = selected && 'error' in selected ? undefined
    : selected && !creating ? {candidates: selected.candidates, fallbacks: selected.fallbacks} : emptySelectors;
  const fields = draft ?? (value && before && {target: value.target, before, candidates: before.candidates.join(', '), fallbacks: before.fallbacks.join(', ')});
  const canSave = draft && before && !busy && !moved && /^[A-Za-z0-9_-]{1,64}$/.test(role)
    && (!creating || !!draft.candidates || !!draft.fallbacks);

  function resetDraft(next?: typeof draft) {
    setDraft(next);
    setNotice(undefined);
    setSaveError(undefined);
  }
  function select(next: string, custom: boolean) {
    setRole(next);
    setCreating(custom);
    resetDraft(custom && value ? newRoleDraft(value.target) : undefined);
  }
  async function save(event: FormEvent<HTMLFormElement>) {
    event.preventDefault();
    if (!canSave) return;
    setBusy(true);
    setNotice(undefined);
    setSaveError(undefined);
    try {
      const after = {candidates: splitSelectors(draft.candidates), fallbacks: splitSelectors(draft.fallbacks)};
      await window.omgui.preferencesEditModelRole({target: draft.target, role, before: draft.before, after});
      setValue(undefined);
      void rolesFeed.refresh();
      setNotice('Model role saved.');
      setDraft(undefined);
      setCreating(false);
    } catch (cause) {
      setSaveError(String(cause));
    } finally {
      setBusy(false);
    }
  }
  return <>
    <Heading level={2}>Model roles</Heading>
    <Text type="supporting">Configure ordered model selectors and fallback chains in omp’s global config. An empty field removes that override.</Text>
    {!value || error ? <LoadState error={error} reload={rolesFeed.refresh} /> : <form className="preferences-fields" onSubmit={save}>
      <label>Role
        {creating ? <input value={role} maxLength={64} autoFocus autoComplete="off" disabled={busy} onChange={e => {
          setRole(e.currentTarget.value);
          if (!draft) setDraft(newRoleDraft(value.target));
        }} />
          : <select value={role} disabled={busy} onChange={e => select(e.currentTarget.value, false)}>
            {!selected && <option value={role}>{role}</option>}
            {value.roles.map(item => <option key={item.role} value={item.role}>{item.role}{'error' in item && ' (invalid)'}</option>)}
          </select>}
      </label>
      {selected && 'error' in selected && <Notice error={selected.error} />}
      {moved && <Notice error="The omp config location changed. Refresh before editing." />}
      {fields && <>
        <label>Model selectors<textarea value={fields.candidates} placeholder="provider/model:medium, @smol" disabled={busy}
          onChange={e => setDraft({...fields, candidates: e.currentTarget.value})} /></label>
        <label>Fallback chain<textarea value={fields.fallbacks} placeholder="provider/fallback, @default" disabled={busy}
          onChange={e => setDraft({...fields, fallbacks: e.currentTarget.value})} /></label>
      </>}
      <Notice error={saveError} message={notice} />
      <Actions>
        <Button type="submit" variant="primary" label="Save model role" isDisabled={!canSave} />
        <Button type="button" variant="secondary" label={creating ? 'Cancel new role' : 'New role'} isDisabled={busy}
          onClick={() => select(creating ? 'default' : '', !creating)} />
        <Button type="button" variant="ghost" label="Refresh" isDisabled={busy} onClick={() => {resetDraft(); void rolesFeed.refresh();}} />
      </Actions>
    </form>}
  </>;
}

function Tools() {
  return <ToolsPanel />;
}

const settingsGroups = [
  {label: 'Application', items: ['General', 'Appearance']},
  {label: 'Connections', items: ['Accounts', 'Interop']},
] as const;
export type SettingsTab = typeof settingsGroups[number]['items'][number];

/** Runs `proceed` at once when nothing is pending; otherwise asks first and runs it only after Apply or Discard. */
export type SettingsLeaveGuard = (proceed: () => void) => void;

type SaveOptions = {field?: string; saved?: string; onSaved?: () => void};

function useSettingsEditor() {
  const [value, setValue] = useState<PreferencesSettings>();
  const [error, setError] = useState<string>();
  useEffect(() => settingsFeed.subscribe(setValue, setError), []);
  const [busy, setBusy] = useState(false);
  const [feedback, setFeedback] = useState<{field?: string; notice?: string; error?: string}>({});

  async function save(edit: SettingEdit, {field, saved = 'Setting saved.', onSaved}: SaveOptions = {}) {
    if (busy) return;
    setBusy(true);
    setFeedback({field});
    try {
      const started = settingsFeed.version;
      const next = await window.omgui.preferencesEditSetting(edit);
      if (next) {
        void settingsFeed.commit(started, next);
        setFeedback({field, notice: saved});
        if (edit.kind === 'defaultHarness') window.dispatchEvent(new Event('omgui-default-harness-changed'));
        onSaved?.();
      }
    } catch (cause) {
      setFeedback({field, error: String(cause)});
    } finally {
      setBusy(false);
    }
  }

  return {value, error, reload: settingsFeed.refresh, busy, notice: feedback.notice, saveError: feedback.error, field: feedback.field, save};
}

const reduceMotionNames = {system: 'Follow system', true: 'Always reduce', false: 'Don’t reduce'} as const;
const textSizes = Array.from({length: (CHAT_TEXT_SIZE_MAX - CHAT_TEXT_SIZE_MIN) / CHAT_TEXT_SIZE_STEP + 1},
  (_, index) => CHAT_TEXT_SIZE_MIN + index * CHAT_TEXT_SIZE_STEP);

/** Saved or failed feedback for one field. The status region stays mounted so screen readers announce each save. */
function FieldFeedback({statusId, errorId, label, show, notice, error}: {
  statusId: string; errorId: string; label: string; show: boolean; notice?: string; error?: string;
}) {
  return <>
    {show && error && <p id={errorId} className="preferences-error" role="alert">Couldn’t save {label}. {error}</p>}
    <p id={statusId} className="preferences-field-status" role="status">{show && notice}</p>
  </>;
}

const glowSwitches = [
  ['enabled', 'Enable composer glow'],
  ['working', 'While the agent is working'],
  ['voice', 'During voice chat'],
  ['waiting', 'While waiting for your input'],
] as const;

function ComposerGlowControls({glow, busy, save, notice, error}: {
  glow: ComposerGlowSettings; busy: boolean; save: SaveSetting; notice?: string; error?: string;
}) {
  const headingId = useId();
  const statusId = useId();
  const errorId = useId();
  const update = (patch: Partial<ComposerGlowSettings>) => void save({kind: 'composerGlow', value: {...glow, ...patch}},
    {field: 'composerGlow', saved: 'Composer glow saved.'});

  return <VStack as="section" gap={3} width="100%" className="preferences-group preferences-groups"
    aria-labelledby={headingId} aria-busy={busy} aria-describedby={error ? errorId : statusId}>
    <Heading level={3} id={headingId}>Composer glow</Heading>
    <VStack gap={2}>
      {glowSwitches.map(([key, label]) => (
        <VStack key={key} className="preferences-switch-row">
          <Switch label={label} value={glow[key]} isDisabled={busy || (key !== 'enabled' && !glow.enabled)}
            size="sm" labelPosition="start" labelSpacing="spread" width="100%"
            onChange={checked => update({[key]: checked})} />
        </VStack>
      ))}
    </VStack>
    <fieldset className="preferences-fields" disabled={busy || !glow.enabled} aria-label="Glow options">
      <label>Voice source<select value={glow.source} disabled={!glow.voice}
        onChange={event => update({source: event.currentTarget.value as ComposerGlowSettings['source']})}>
        <option value="microphone">Microphone</option>
        <option value="speech">AI speech</option>
        <option value="both">Both</option>
      </select></label>
      <label>Glow palette<select value={glow.palette}
        onChange={event => update({palette: event.currentTarget.value as ComposerGlowSettings['palette']})}>
        <option value="lime">Lime · Blue · Lavender</option>
        <option value="sunset">Lavender · Teal · Orange</option>
        <option value="white">White</option>
        <option value="custom">Custom</option>
      </select></label>
      {glow.palette === 'custom' && <HStack gap={2} width="100%" className="preferences-glow-colors">
        {glow.colors.map((color, index) => (
          <label key={index}>Color {index + 1}
            <input type="color" defaultValue={color} ref={input => {
              if (!input) return;
              // React's onChange also fires during a drag. Save only the native picker commit.
              input.value = color;
              const commit = () => {
                const colors: ComposerGlowSettings['colors'] = [...glow.colors];
                colors[index] = input.value;
                update({colors});
              };
              input.addEventListener('change', commit);
              return () => input.removeEventListener('change', commit);
            }} />
          </label>
        ))}
      </HStack>}
    </fieldset>
    <FieldFeedback statusId={statusId} errorId={errorId} label="composer glow" show notice={notice} error={error} />
  </VStack>;
}

/** Appearance preferences and live theme controls for both Settings modal and standalone tile. */
export function AppearanceSettings({leaveGuard}: {leaveGuard?: RefObject<SettingsLeaveGuard | null>} = {}) {
  const {value, error, reload, busy, notice, saveError, field, save} = useSettingsEditor();
  const [lengthDraft, setLengthDraft] = useState<string>();
  const [leaving, setLeaving] = useState<(() => void) | null>(null);
  const textSizeRef = useRef<HTMLSelectElement>(null);
  const lengthRef = useRef<HTMLInputElement>(null);
  const motionStatusId = useId();
  const motionErrorId = useId();
  const textSizeHelpId = useId();
  const textSizeStatusId = useId();
  const textSizeErrorId = useId();
  const lengthHelpId = useId();
  const lengthPendingId = useId();
  const lengthStatusId = useId();
  const lengthErrorId = useId();

  const savedLength = value?.chatLineLength ?? null;
  const length = lengthDraft ?? savedLength?.toString() ?? '';
  const lengthValue = length === '' ? null : Number(length);
  const validLength = lengthValue === null || /^\d+$/.test(length) && lengthValue >= CHAT_LINE_LENGTH_MIN && lengthValue <= CHAT_LINE_LENGTH_MAX;
  const lengthPending = value !== undefined && lengthDraft !== undefined && (!validLength || lengthValue !== savedLength);

  // Settings asks before Close, Escape, backdrop, a subpage switch or a workspace route drops an unapplied width.
  useLayoutEffect(() => {
    if (!leaveGuard) return;
    leaveGuard.current = proceed => {
      if (lengthPending) setLeaving(current => current ?? proceed);
      else proceed();
    };
    return () => { leaveGuard.current = null; };
  }, [leaveGuard, lengthPending]);

  useEffect(() => {
    // A direct Apply may already be in flight when the user asks to leave.
    if (leaving && !lengthPending) {
      setLeaving(null);
      leaving();
    }
  }, [leaving, lengthPending]);

  if (!value) {
    return <div className="preferences-panel appearance-settings"><LoadState error={error} reload={reload} /></div>;
  }
  const lengthName = lengthValue === null ? 'theme default' : String(lengthValue);
  const lengthSaved = lengthValue === null ? 'Chat line length reset to theme default.' : `Chat line length applied: ${lengthValue}.`;
  const applyLength = (onSaved?: () => void) => void save({kind: 'chatLineLength', value: lengthValue},
    {field: 'chatLineLength', saved: lengthSaved, onSaved: () => { setLengthDraft(undefined); onSaved?.(); }});
  const continueEditing = () => {
    setLeaving(null);
    // Let the nested dialog leave the top layer and restore its opener first.
    requestAnimationFrame(() => lengthRef.current?.focus());
  };

  return <div className="preferences-panel appearance-settings">
    <div className="preferences-content">
      <Heading level={2}>Appearance</Heading>
      <ThemeAppearance />
      <div className="preferences-fields" aria-busy={busy}>
        <div className="preferences-fields">
          <label>Reduce motion<select value={value.reduceMotion === null ? 'system' : String(value.reduceMotion)}
            aria-disabled={busy} aria-describedby={field === 'reduceMotion' && saveError ? motionErrorId : motionStatusId}
            onChange={event => {
              const choice = event.currentTarget.value as keyof typeof reduceMotionNames;
              void save({kind: 'reduceMotion', value: choice === 'system' ? null : choice === 'true'},
                {field: 'reduceMotion', saved: `Reduce motion saved: ${reduceMotionNames[choice]}.`});
            }}>
            <option value="system">{reduceMotionNames.system}</option><option value="true">{reduceMotionNames.true}</option>
            <option value="false">{reduceMotionNames.false}</option>
          </select></label>
          <FieldFeedback statusId={motionStatusId} errorId={motionErrorId} label="reduce motion"
            show={field === 'reduceMotion'} notice={notice} error={saveError} />
        </div>
        <div className="preferences-fields">
          <label>Text size<select ref={textSizeRef} value={String(value.chatTextSize)}
            aria-disabled={busy} aria-describedby={`${textSizeHelpId} ${field === 'chatTextSize' && saveError ? textSizeErrorId : textSizeStatusId}`}
            onChange={event => {
              const size = Number(event.currentTarget.value);
              void save({kind: 'chatTextSize', value: size}, {field: 'chatTextSize', saved: `Text size saved: ${size}%.`});
            }}>
            {textSizes.map(size => <option key={size} value={size}>
              {size === CHAT_TEXT_SIZE_DEFAULT ? `${size}% (default)` : `${size}%`}
            </option>)}
          </select></label>
          <Text as="p" id={textSizeHelpId} type="supporting">Scales chat and composer text in this app only.</Text>
          <Actions><Button type="button" size="sm" variant="ghost" label="Reset text size"
            isDisabled={busy || value.chatTextSize === CHAT_TEXT_SIZE_DEFAULT}
            onClick={event => {
              const reset = event.currentTarget;
              void save({kind: 'chatTextSize', value: CHAT_TEXT_SIZE_DEFAULT}, {
                field: 'chatTextSize', saved: `Text size reset to ${CHAT_TEXT_SIZE_DEFAULT}%.`, onSaved: () => {
                  const active = reset.ownerDocument.activeElement;
                  if (active === reset || active === reset.ownerDocument.body) textSizeRef.current?.focus();
                },
              });
            }} /></Actions>
          <FieldFeedback statusId={textSizeStatusId} errorId={textSizeErrorId} label="text size"
            show={field === 'chatTextSize'} notice={notice} error={saveError} />
        </div>
        <form className="preferences-fields" onSubmit={event => {
          event.preventDefault();
          if (lengthPending && validLength) applyLength();
        }}>
          <label>Chat line length<input ref={lengthRef} inputMode="numeric" value={length} placeholder="Theme default" readOnly={busy}
            onChange={event => setLengthDraft(event.currentTarget.value)} aria-invalid={!validLength}
            aria-describedby={`${lengthHelpId} ${lengthPendingId} ${field === 'chatLineLength' && saveError ? lengthErrorId : lengthStatusId}`} /></label>
          <Text as="p" id={lengthHelpId} type="supporting">Approximate characters per line ({CHAT_LINE_LENGTH_MIN}–{CHAT_LINE_LENGTH_MAX}). Leave empty for the theme default.</Text>
          <p id={lengthPendingId} className={`preferences-field-status ${validLength ? 'preferences-pending' : 'preferences-error'}`}
            role="status">{lengthPending ? (validLength
              ? 'Unapplied change. Select Apply line length to save it.'
              : `Not applied. Enter a whole number from ${CHAT_LINE_LENGTH_MIN} to ${CHAT_LINE_LENGTH_MAX}, or leave it empty.`) : null}</p>
          <Actions><Button type="submit" size="sm" variant="primary" label="Apply line length" isDisabled={busy || !validLength || lengthValue === savedLength} />
            <Button type="button" size="sm" variant="ghost" label="Reset line length" isDisabled={busy || lengthValue === null && savedLength === null}
              onClick={() => void save({kind: 'chatLineLength', value: null},
                {field: 'chatLineLength', saved: 'Chat line length reset to theme default.', onSaved: () => setLengthDraft(undefined)})} /></Actions>
          <FieldFeedback statusId={lengthStatusId} errorId={lengthErrorId} label="chat line length"
            show={field === 'chatLineLength'} notice={notice} error={saveError} />
        </form>
      </div>
      <ComposerGlowControls glow={value.composerGlow} busy={busy} save={save}
        notice={field === 'composerGlow' ? notice : undefined} error={field === 'composerGlow' ? saveError : undefined} />
    </div>
    {leaving && lengthPending && <Dialog aria-label="Apply chat line length?" isOpen purpose="form" width="min(90vw, 28rem)"
      onOpenChange={open => { if (!open && !busy) continueEditing(); }}>
      <VStack gap={3}>
        <DialogHeader title="Apply chat line length?" />
        <Text as="p">{validLength
          ? `Chat line length has an unapplied change: ${lengthName}.`
          : `Chat line length “${length}” isn’t valid. Enter a whole number from ${CHAT_LINE_LENGTH_MIN} to ${CHAT_LINE_LENGTH_MAX}, or leave it empty.`}</Text>
        <Text as="p" type="supporting">Discard keeps the saved line length. Other saved settings don’t change.</Text>
        {field === 'chatLineLength' && saveError &&
          <p className="preferences-error" role="alert">Couldn’t apply chat line length. {saveError}</p>}
        <HStack gap={2} hAlign="end">
          <Button label="Continue editing" variant="ghost" isDisabled={busy} onClick={continueEditing} />
          <Button label="Discard" variant="secondary" isDisabled={busy} onClick={() => {
            setLengthDraft(undefined);
            setLeaving(null);
            leaving();
          }} />
          <Button label="Apply" variant="primary" isLoading={busy} isDisabled={busy || !validLength}
            onClick={() => applyLength(() => {
              setLeaving(null);
              leaving();
            })} />
        </HStack>
      </VStack>
    </Dialog>}
  </div>;
}

const interopLimitFields = [
  ['depth', 'Maximum delegation depth'],
  ['children', 'Maximum live delegated children per parent'],
  ['live', 'Maximum live delegated sessions'],
] as const;

type SaveSetting = (edit: SettingEdit, options?: SaveOptions) => Promise<void>;

function InteropControls({value, busy, save}: {
  value: PreferencesSettings; busy: boolean; save: SaveSetting;
}) {
  const [draft, setDraft] = useState<Partial<InteropLimits>>({});
  const limits = {...value.interopLimits, ...draft};
  const depth = parseInteropLimit(limits.depth);
  const children = parseInteropLimit(limits.children);
  const live = parseInteropLimit(limits.live);
  const invalid = depth === null || children === null || live === null;
  const changed = depth !== value.interopLimits.depth || children !== value.interopLimits.children || live !== value.interopLimits.live;
  const disabled = busy || !value.interopEnabled;
  return <>
    <VStack as="section" gap={3} className="preferences-group">
      <Heading level={3}>Delegation</Heading>
      <Switch label="Enable session interop"
        description="Adds tools to new sessions. Turning this off also blocks tool calls from existing sessions."
        value={value.interopEnabled} isDisabled={busy} size="sm" labelPosition="start" labelSpacing="spread" width="100%"
        onChange={checked => void save({kind: 'interopEnabled', value: checked})} />
      <Text as="p" type="supporting">Targets must also enforce the granted access and be available on this device.</Text>
      {value.harnesses.map(harness => (
        <VStack key={harness.id} gap={1} className="preferences-switch-row">
          <Text as="p" type="label">{harness.label}</Text>
          {harness.interopRestriction ? <Text as="p" type="supporting">{harness.interopRestriction}</Text> : <>
            <Switch label={`Inject session tools for ${harness.label}`} value={harness.interopInject === true}
              description={harness.interopInject === null ? 'This harness does not accept app session tools.' : undefined}
              isDisabled={disabled || harness.interopInject === null} size="sm" labelPosition="start" labelSpacing="spread" width="100%"
              onChange={checked => void save({kind: 'interopHarness', harness: harness.id, injection: true, value: checked})} />
            {harness.interopCallerMode !== null && <Switch label={`Use ${harness.label} permissions for delegation`}
              description={`When off, delegation is read-only. When on, ${harness.label} can start other sessions with up to Full access, allowing them to edit files and run commands without asking.`}
              value={harness.interopCallerMode} isDisabled={disabled} size="sm" labelPosition="start" labelSpacing="spread" width="100%"
              onChange={checked => void save({kind: 'interopCallerMode', harness: harness.id, value: checked})} />}
            <Switch label={`Allow ${harness.label} as a delegation target`} value={harness.interopTarget === true}
              description={harness.interopTarget === null ? 'Unavailable: enforcement of delegated access has not been verified.' : undefined}
              isDisabled={disabled || harness.interopTarget === null} size="sm" labelPosition="start" labelSpacing="spread" width="100%"
              onChange={checked => void save({kind: 'interopHarness', harness: harness.id, injection: false, value: checked})} />
          </>}
        </VStack>
      ))}
    </VStack>
    <VStack as="section" gap={3} className="preferences-group">
      <Heading level={3}>Delegation limits</Heading>
      <Text as="p" type="supporting">
        These limits apply to app-owned delegation, not native omp task workers. Zero blocks new work at that limit.
      </Text>
      <form className="preferences-fields" onSubmit={event => {
        event.preventDefault();
        if (!disabled && changed && depth !== null && children !== null && live !== null) {
          void save({kind: 'interopLimits', value: {depth, children, live}}, {onSaved: () => setDraft({})});
        }
      }}>
        {interopLimitFields.map(([field, label]) => (
          <label key={field}>{label}<input inputMode="numeric" value={limits[field]} disabled={disabled}
            aria-invalid={parseInteropLimit(limits[field]) === null}
            onChange={event => {
              const text = event.currentTarget.value;
              setDraft(current => ({...current, [field]: text}));
            }} /></label>
        ))}
        {invalid && <Text as="p" type="supporting">Each limit must be a non-negative whole number in range.</Text>}
        <Actions><Button type="submit" size="sm" variant="primary" label="Save limits" isDisabled={disabled || invalid || !changed} /></Actions>
      </form>
    </VStack>
  </>;
}

function WindowSettings() {
  const [enabled, setEnabled] = useState<boolean>();
  const [saving, setSaving] = useState(false);
  const [error, setError] = useState<string>();
  useEffect(() => {
    void window.omgui.backgroundMode().then(setEnabled, cause => setError(String(cause)));
  }, []);
  async function change(next: boolean) {
    setSaving(true);
    setError(undefined);
    try {
      await window.omgui.setBackgroundMode(next);
      setEnabled(next);
    } catch (cause) {
      setError(String(cause));
    } finally {
      setSaving(false);
    }
  }
  return <VStack as="section" gap={3} className="preferences-group">
    <Heading level={3}>Window</Heading>
    <Switch label="Keep running in the background when I close the window"
      description="Keep agents and jobs running after the last window closes. Launch the app again to reopen it, or use the tray menu if available."
      value={enabled ?? false} isDisabled={enabled === undefined || saving} size="sm"
      labelPosition="start" labelSpacing="spread" width="100%" onChange={next => void change(next)} />
    <VStack className="preferences-setting-row">
      <Text as="p" type="supporting">Quit stops all work and closes every window.</Text>
      <Button size="sm" label="Quit app" isDisabled={saving}
        onClick={() => void window.omgui.quitApp().catch(cause => setError(String(cause)))} />
    </VStack>
    <Notice error={error} />
  </VStack>;
}

function FastRefreshSettings({busy}: {busy: boolean}) {
  const refresh = window.omgui.fastRefresh;
  const [switching, setSwitching] = useState(false);
  const [error, setError] = useState<string>();
  if (!refresh) return null;
  const toggle = async () => {
    setSwitching(true);
    setError(undefined);
    try {
      await refresh.toggle();
    } catch (cause) {
      setError(String(cause));
    } finally {
      setSwitching(false);
    }
  };
  return <VStack as="section" gap={3} className="preferences-group">
    <Heading level={3}>Developer</Heading>
    <VStack className="preferences-setting-row">
      <VStack gap={1} className="preferences-setting-copy">
        <Text as="p" type="label">Fast Refresh is {refresh.enabled ? 'on' : 'off'}</Text>
        <Text as="p" type="supporting">
          {refresh.enabled ? 'UI changes appear when you save. Turn off to return to the last bundled UI.'
            : 'Update the UI when you save CSS or React files in this checkout. Stays on until you quit.'}
        </Text>
      </VStack>
      <Button size="sm" label={refresh.enabled ? 'Disable Fast Refresh' : 'Enable Fast Refresh'}
        isDisabled={busy} isLoading={switching} onClick={() => void toggle()} />
    </VStack>
    <Notice error={error} />
  </VStack>;
}

function GeneralOrInteropSettings({tab}: {tab: Exclude<SettingsTab, 'Appearance' | 'Accounts'>}) {
  const {value, error, reload, busy, notice, saveError, save} = useSettingsEditor();
  const defaultHarnessId = useId();
  const defaultHarnessHelpId = useId();
  const busyModeLabelId = useId();
  const busyModeHelpId = useId();
  if (!value) return <LoadState error={error} reload={reload} />;

  const appRuleHarnesses = value.harnesses.filter(
    (harness): harness is typeof harness & {appRules: boolean} => harness.appRules !== null,
  );

  return <>
    <Heading level={2}>{tab}</Heading>
    <Text as="p" type="supporting">
      {tab === 'General'
        ? 'Window behavior, default harness and message delivery.'
        : 'Cross-harness delegation and app-managed rules.'}
    </Text>
    <VStack gap={3} width="100%" className="preferences-groups" aria-busy={busy}>
      {tab === 'General' ? <>
        <WindowSettings />
        <VStack as="section" gap={3} className="preferences-group">
          <Heading level={3}>Sessions</Heading>
          <VStack className="preferences-setting-row">
            <VStack gap={1} className="preferences-setting-copy">
              <label htmlFor={defaultHarnessId}>Default harness</label>
              <Text as="p" id={defaultHarnessHelpId} type="supporting">
                Used when opening the new-session picker if that harness is available.
              </Text>
            </VStack>
            <VStack className="preferences-setting-control">
              <select id={defaultHarnessId} aria-describedby={defaultHarnessHelpId}
                value={value.defaultHarness} disabled={busy}
                onChange={event => void save({kind: 'defaultHarness', value: event.currentTarget.value})}>
                {!value.harnesses.some(h => h.id === value.defaultHarness) &&
                  <option value={value.defaultHarness}>{value.defaultHarness}</option>}
                {value.harnesses.map(h => <option key={h.id} value={h.id}>{h.label}</option>)}
              </select>
            </VStack>
          </VStack>
        </VStack>
        <VStack as="section" gap={3} className="preferences-group">
          <Heading level={3}>Composer</Heading>
          <VStack className="preferences-setting-row">
            <VStack gap={1} className="preferences-setting-copy">
              <Text as="p" id={busyModeLabelId} type="label">Messages while busy</Text>
              <Text as="p" id={busyModeHelpId} type="supporting">
                Queue sends messages in order after the current turn ends. Steer adds a message to the current turn at the next available step, such as after a tool finishes. If Steer is unavailable, the message stays in your draft. Ctrl+Enter uses the other mode for one message.
              </Text>
            </VStack>
            <VStack className="preferences-setting-control">
              <SegmentedControl label="Messages while busy" aria-labelledby={busyModeLabelId}
                aria-describedby={busyModeHelpId} value={value.busyMessageMode} size="sm" isDisabled={busy}
                onChange={mode => {
                  if (mode === 'queue' || mode === 'steer') void save({kind: 'busyMessageMode', value: mode});
                }}>
                <SegmentedControlItem value="queue" label="Queue" />
                <SegmentedControlItem value="steer" label="Steer" />
              </SegmentedControl>
            </VStack>
          </VStack>
        </VStack>
        <FastRefreshSettings busy={busy} />
      </> : <>
        <InteropControls value={value} busy={busy} save={save} />
        <VStack as="section" gap={3} className="preferences-group">
          <Heading level={3}>App rules</Heading>
          <Text as="p" type="supporting">Let the app provide rules to harnesses without native rules integration.</Text>
          {appRuleHarnesses.length > 0 && (
            <VStack gap={2} className="preferences-switch-list">
              {appRuleHarnesses.map(harness => (
                <VStack key={harness.id} className="preferences-switch-row">
                  <Switch
                    label={harness.label}
                    value={harness.appRules}
                    isDisabled={busy}
                    size="sm"
                    labelPosition="start"
                    labelSpacing="spread"
                    width="100%"
                    onChange={checked => void save({kind: 'appRules', harness: harness.id, value: checked})}
                  />
                </VStack>
              ))}
            </VStack>
          )}
        </VStack>
      </>}
    </VStack>
    <Notice message={notice} error={saveError} />
  </>;
}

function Settings({tab, appearanceGuard}: {tab: SettingsTab; appearanceGuard: RefObject<SettingsLeaveGuard | null>}) {
  if (tab === 'Appearance') return <AppearanceSettings leaveGuard={appearanceGuard} />;
  if (tab === 'Accounts') return <AccountsPanel />;
  return <GeneralOrInteropSettings tab={tab} />;
}

const configsGroups = [
  {label: 'Models', items: ['Model roles']},
  {label: 'Files', items: ['Rules', 'Agents', 'Skills']},
  {label: 'Integrations', items: ['Tools & MCP']},
] as const;
type ConfigsTab = typeof configsGroups[number]['items'][number];

function NavGroup<T extends string>({label, items, active, onSelect}: {
  label: string; items: readonly T[]; active: T; onSelect: (tab: T) => void;
}) {
  const labelId = useId();
  return (
    <VStack gap={1} role="group" aria-labelledby={labelId} className="preferences-nav-group">
      <Text as="p" id={labelId} type="supporting" color="secondary" className="preferences-nav-label">{label}</Text>
      {items.map(tab => {
        const current = tab === active;
        return (
          <Button
            key={tab}
            label={tab}
            size="sm"
            variant={current ? 'secondary' : 'ghost'}
            className="preferences-nav-item"
            aria-current={current ? 'page' : undefined}
            onClick={() => onSelect(tab)}
          />
        );
      })}
    </VStack>
  );
}

export function PreferencesPanel({page, initialConfig = 'Model roles', initialSettings = 'General', leaveRef, chatRules}: {
  page: 'Configs' | 'Settings'; initialConfig?: ConfigsTab; initialSettings?: SettingsTab; chatRules?: ChatRulesContext;
  /** Settings registers here so routes that replace it can ask before dropping unapplied input. */
  leaveRef?: RefObject<SettingsLeaveGuard | null>;
}) {
  const [config, setConfig] = useState<ConfigsTab>(initialConfig);
  const [settings, setSettings] = useState<SettingsTab>(initialSettings);
  const contentRef = useRef<HTMLElement>(null);
  const appearanceGuard = useRef<SettingsLeaveGuard | null>(null);
  const activeTab = page === 'Settings' ? settings : config;
  const leave = useCallback<SettingsLeaveGuard>(proceed => {
    const guard = appearanceGuard.current;
    if (guard) guard(proceed);
    else proceed();
  }, []);

  useEffect(() => {
    if (!leaveRef || page !== 'Settings') return;
    leaveRef.current = leave;
    return () => { leaveRef.current = null; };
  }, [leaveRef, leave, page]);

  // Every tab shares this one scroller; start each tab at its top before the browser paints the
  // new content at the previous tab's offset (tab changes can also commit after an async Apply).
  useLayoutEffect(() => {
    contentRef.current?.scrollTo({top: 0, left: 0, behavior: 'instant'});
  }, [page, activeTab]);

  const selectSettings = (tab: SettingsTab) => {
    if (tab !== settings) leave(() => setSettings(tab));
  };

  return <VStack gap={0} className="preferences-panel preferences-shell">
    <nav className="preferences-nav" aria-label={`${page} sections`}>
      {page === 'Configs'
        ? configsGroups.map(group => <NavGroup<ConfigsTab> key={group.label} label={group.label} items={group.items} active={config} onSelect={setConfig} />)
        : settingsGroups.map(group => <NavGroup<SettingsTab> key={group.label} label={group.label} items={group.items} active={settings} onSelect={selectSettings} />)}
    </nav>
    <section ref={contentRef} className="preferences-content" aria-label={activeTab} tabIndex={0}>
      {page === 'Settings' ? <Settings tab={settings} appearanceGuard={appearanceGuard} /> : config === 'Model roles' ? <ModelRoles /> : config === 'Tools & MCP' ? <Tools />
        : config === 'Agents' ? <AgentDefinitionsScreen session={null} embedded />
        : <DocumentConfigs key={config} tab={config === 'Rules' ? 'rules' : 'skills'} chatRules={config === 'Rules' ? chatRules : undefined} />}
    </section>
  </VStack>;
}
