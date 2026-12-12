import {useCallback, useId, useRef, useState} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {VStack} from '@astryxdesign/core/Layout';
import {Heading, Text} from '@astryxdesign/core/Text';
import {AccountsPanel} from './AccountsPanel';
import {ModelRoles} from './PreferencesPanel';
import {Feedback, ResourceStatus, Screen, splitSelectors, useApplyModel, useDomainResource, type PollTarget, type SessionTarget} from './domainScreenControls';
import type {CustomProvider, HarnessDefault, ModelOverride, ModelSettings, ModelSettingsChange} from '../shared/domainScreens';

const loadCatalog = () => window.omgui.modelsCatalog();
const loadSettings = () => window.omgui.modelsSettings();
const settingsStamp = () => window.omgui.modelsSettingsStamp();

function CurrentSelection({session, screen, error, notice}: {
  session: string; screen: PollTarget; error?: string; notice?: string;
}) {
  const read = useCallback(() => window.omgui.sessionControls(session, 'omp', false), [session]);
  const active = useDomainResource(read, screen);
  return <>
    {active.value && <Text type="supporting">Current selection: {active.value.role ? `@${active.value.role}` : active.value.model ?? 'omp default'}</Text>}
    <Feedback error={error ?? active.error} notice={notice} />
  </>;
}

function Catalog(target: SessionTarget & {screen: PollTarget}) {
  const resource = useDomainResource(loadCatalog, target.screen);
  const session = target.harness === 'omp' ? target.session : null;
  const apply = useApplyModel(target);
  const [search, setSearch] = useState('');
  const query = search.trim().toLowerCase();
  const terms = query.split(/\s+/);
  const matches = (name: string) => terms.every(term => name.toLowerCase().includes(term));
  const models = resource.value ? query ? resource.value.models.filter(model => matches(`${model.name} ${model.selector} ${model.provider}`)) : resource.value.models : [];
  const roles = resource.value ? query ? resource.value.roles.filter(role => matches(`${role.role} ${role.selector}`)) : resource.value.roles : [];
  return <>
    <VStack className="preferences-actions" gap={2}>
      <label>Search catalog<input type="search" value={search} onChange={event => setSearch(event.currentTarget.value)} /></label>
      <Button label="Refresh catalog" variant="ghost" size="sm" onClick={resource.reload} />
    </VStack>
    {!apply.enabled && <Text type="supporting">Select an omp session or choose omp for a new session to use a model from this catalog.</Text>}
    {session ? <CurrentSelection key={session} session={session} screen={target.screen} error={apply.error} notice={apply.notice} />
      : <Feedback error={apply.error} notice={apply.notice} />}
    <ResourceStatus error={resource.error} reload={resource.reload} loading={!resource.value} />
    {resource.value && (models.length || roles.length ? <ul className="preferences-list" aria-label="Available models and roles">
      {roles.map(role => <li key={`@${role.role}`}>
        <Text as="p">@{role.role} · {role.selector}</Text>
        <Button label={`Use @${role.role}`} variant="secondary" size="sm" isDisabled={!apply.enabled || apply.busy} onClick={() => void apply.apply('role', role.role)} />
      </li>)}
      {models.map(model => <li key={model.selector}>
        <VStack gap={0}><Text as="p">{model.name}</Text><Text type="supporting" as="p">{model.provider} · {model.selector}</Text></VStack>
        <Button label={`Use ${model.selector}`} variant="secondary" size="sm" isDisabled={!apply.enabled || apply.busy} onClick={() => void apply.apply('model', model.selector)} />
      </li>)}
    </ul> : <Text as="p" role="status">{search.trim() ? 'No matching models or roles.' : 'No models are available. Check provider accounts.'}</Text>)}
  </>;
}

function Overrides({settings, busy, change}: {settings: ModelSettings; busy: boolean; change: EditModel}) {
  const [draft, setDraft] = useState<ModelOverride & {revision: string; existing: boolean}>();
  const selectorsId = useId();
  return <VStack gap={2}>
    <Heading level={3}>Model overrides</Heading>
    <ul className="preferences-list">{settings.overrides.map(item => <li key={item.selector}>
      <Text as="p">{item.selector}</Text>
      <Button label={`Edit ${item.selector}`} size="sm" variant="secondary" isDisabled={busy} onClick={() => setDraft({...item, revision: settings.revision, existing: true})} />
    </li>)}</ul>
    <Button label="Add override" size="sm" variant="secondary" isDisabled={busy}
      onClick={() => setDraft({selector: '', fields: {}, revision: settings.revision, existing: false})} />
    {draft && <form className="preferences-fields" onSubmit={event => {
      event.preventDefault();
      const {selector, fields, revision} = draft;
      void change({kind: 'override', value: {selector, fields}}, revision).then(saved => {if (saved) setDraft(undefined);});
    }}>
      <label>Model selector<input list={selectorsId} value={draft.selector} required disabled={busy || draft.existing} onChange={event => setDraft({...draft, selector: event.currentTarget.value})} /></label>
      <datalist id={selectorsId}>{settings.models.map(model => <option key={model.selector} value={model.selector} />)}</datalist>
      {settings.overrideFields.map(({key, kind}) => {
        const field = draft.fields[key];
        const update = (value?: string | number | boolean) => {
          const fields = {...draft.fields};
          if (value === undefined) delete fields[key];
          else fields[key] = value;
          setDraft({...draft, fields});
        };
        return <label key={key}>{key}{kind === 'flag'
          ? <select value={field === undefined ? '' : String(field)} disabled={busy} onChange={event => update(event.currentTarget.value ? event.currentTarget.value === 'true' : undefined)}>
            <option value="">Default</option><option value="true">On</option><option value="false">Off</option>
          </select>
          : <input type={kind === 'count' ? 'number' : 'text'} min={0} value={typeof field === 'boolean' ? '' : field ?? ''} disabled={busy}
            onChange={event => update(event.currentTarget.value === '' ? undefined : kind === 'count' ? event.currentTarget.valueAsNumber : event.currentTarget.value)} />}</label>;
      })}
      <VStack className="preferences-actions" gap={2}>
        <Button label="Save override" type="submit" isDisabled={busy || !draft.selector.trim()} />
        {draft.existing && <Button label="Remove override" type="button" variant="secondary" isDisabled={busy}
          onClick={() => void change({kind: 'removeOverride', id: draft.selector}, draft.revision).then(saved => {if (saved) setDraft(undefined);})} />}
        <Button label="Cancel" type="button" variant="ghost" isDisabled={busy} onClick={() => setDraft(undefined)} />
      </VStack>
    </form>}
  </VStack>;
}

type EditModel = (change: ModelSettingsChange, revision?: string) => Promise<boolean>;
function Providers({settings, busy, change}: {settings: ModelSettings; busy: boolean; change: EditModel}) {
  const [draft, setDraft] = useState<{value: CustomProvider; ids: string; existing: boolean; revision: string}>();
  return <VStack gap={2}>
    <Heading level={3}>Providers</Heading>
    <Text type="supporting">Enabled providers and custom endpoints. Use Accounts to manage sign-in and credentials.</Text>
    <ul className="preferences-list">{settings.providers.map(provider => <li key={provider.id}>
      <label><input type="checkbox" checked={provider.enabled} disabled={busy}
        onChange={event => void change({kind: 'provider', id: provider.id, enabled: event.currentTarget.checked})} /> {provider.name}</label>
    </li>)}</ul>
    <Heading level={3}>Custom providers</Heading>
    <ul className="preferences-list">{settings.customProviders.map(value => <li key={value.id}>
      <Text as="p">{value.id}</Text>
      <Button label={`Edit ${value.id}`} variant="secondary" size="sm" isDisabled={busy}
        onClick={() => setDraft({value, ids: value.models.join(', '), existing: true, revision: settings.revision})} />
    </li>)}</ul>
    <Button label="Add custom provider" size="sm" variant="secondary" isDisabled={busy}
      onClick={() => setDraft({value: {id: '', api: '', baseUrl: '', models: []}, ids: '', existing: false, revision: settings.revision})} />
    {draft && <form className="preferences-fields" onSubmit={event => {
      event.preventDefault();
      void change({kind: 'customProvider', value: {...draft.value, models: splitSelectors(draft.ids)}}, draft.revision).then(saved => {if (saved) setDraft(undefined);});
    }}>
      <label>Provider ID<input value={draft.value.id} required disabled={busy || draft.existing} onChange={event => setDraft({...draft, value: {...draft.value, id: event.currentTarget.value}})} /></label>
      <label>Base URL<input type="url" value={draft.value.baseUrl} disabled={busy} onChange={event => setDraft({...draft, value: {...draft.value, baseUrl: event.currentTarget.value}})} /></label>
      <label>API<select value={draft.value.api} disabled={busy} onChange={event => setDraft({...draft, value: {...draft.value, api: event.currentTarget.value}})}>
        <option value="">Default</option>
        {draft.value.api && !settings.apis.includes(draft.value.api) && <option value={draft.value.api}>{draft.value.api}</option>}
        {settings.apis.map(api => <option key={api}>{api}</option>)}
      </select></label>
      <label>Model IDs<textarea value={draft.ids} disabled={busy} onChange={event => setDraft({...draft, ids: event.currentTarget.value})} /></label>
      <VStack className="preferences-actions" gap={2}>
        <Button label="Save provider" type="submit" isDisabled={busy || !draft.value.id.trim()} />
        {draft.existing && <Button label="Remove provider…" type="button" variant="secondary" isDisabled={busy}
          onClick={() => void change({kind: 'removeCustomProvider', id: draft.value.id}, draft.revision).then(saved => {if (saved) setDraft(undefined);})} />}
        <Button label="Cancel" type="button" variant="ghost" isDisabled={busy} onClick={() => setDraft(undefined)} />
      </VStack>
    </form>}
  </VStack>;
}

function HarnessForm({item, busy, change, revision}: {item: HarnessDefault; busy: boolean; change: EditModel; revision: string}) {
  const [draft, setDraft] = useState<{model: string; effort: string; revision: string; beforeModel: string; beforeEffort: string}>();
  const value = draft ?? item;
  return <form className="preferences-fields" onSubmit={event => {
    event.preventDefault();
    if (draft) {
      const {revision: baseline, ...fields} = draft;
      void change({kind: 'harness', id: item.harness, ...fields}, baseline).then(saved => {if (saved) setDraft(undefined);});
    }
  }}>
    <Heading level={4}>{item.name}</Heading>
    {item.configPath && <Text type="supporting">{item.configPath}</Text>}
    <label>Model<input value={value.model} disabled={busy}
      onChange={event => setDraft({...draft ?? {effort: item.effort, revision, beforeModel: item.model, beforeEffort: item.effort}, model: event.currentTarget.value})} /></label>
    <label>Thinking level<select value={value.effort} disabled={busy}
      onChange={event => setDraft({...draft ?? {model: item.model, revision, beforeModel: item.model, beforeEffort: item.effort}, effort: event.currentTarget.value})}>
      <option value="">Default</option>
      {value.effort && !item.efforts.includes(value.effort) && <option value={value.effort}>{value.effort}</option>}
      {item.efforts.map(effort => <option key={effort}>{effort}</option>)}
    </select></label>
    <Button label={`Save ${item.name} defaults`} type="submit" size="sm" isDisabled={busy || !draft} />
    {draft && <Button label="Discard changes" type="button" variant="ghost" size="sm" isDisabled={busy} onClick={() => setDraft(undefined)} />}
  </form>;
}

function Settings({screen}: {screen: PollTarget}) {
  const resource = useDomainResource(loadSettings, screen, settingsStamp);
  const [busy, setBusy] = useState(false);
  const [message, setMessage] = useState<{error?: string; notice?: string}>({});
  const settings = resource.value;
  const change: EditModel = async (action, revision = settings?.revision) => {
    if (!revision || busy) return false;
    setBusy(true);
    setMessage({});
    try {
      const saved = await window.omgui.modelsEdit(revision, action);
      if (!saved) return false;
      resource.setValue(saved);
      setMessage({notice: 'Model settings saved.'});
      return true;
    } catch (cause) { setMessage({error: String(cause)}); return false; }
    finally { setBusy(false); }
  };
  return <>
    <ModelRoles settings={settings} />
    <ResourceStatus error={resource.error} reload={resource.reload} loading={!settings} />
    {settings && <VStack gap={4}>
      <Feedback {...message} />
      <Providers {...{settings, busy, change}} />
      <VStack gap={2}>
        <Heading level={3}>Enabled models</Heading>
        {settings.models.length === 0 && <Text type="supporting">No models reported by omp.</Text>}
        <ul className="preferences-list">{settings.models.map(model => <li key={model.selector}>
          <label><input type="checkbox" checked={model.enabled} disabled={busy}
            onChange={event => void change({kind: 'model', id: model.selector, enabled: event.currentTarget.checked})} /> {model.selector}</label>
        </li>)}</ul>
      </VStack>
      <Overrides {...{settings, busy, change}} />
      {settings.harnesses.length > 0 && <VStack gap={3}>
        <Heading level={3}>Harness defaults</Heading>{settings.harnesses.map(item => <HarnessForm key={item.harness} revision={settings.revision} {...{item, busy, change}} />)}
      </VStack>}
      <Button label="Reload model settings" variant="ghost" size="sm" isDisabled={busy} onClick={resource.reload} />
    </VStack>}
  </>;
}

export function ModelsScreen({session, harness, project, onOpenAccounts, isDetached}: SessionTarget & {onOpenAccounts: () => void; isDetached: boolean}) {
  const screen = useRef<HTMLElement>(null);
  const [page, setPage] = useState<'Catalog' | 'Model settings' | 'Accounts'>('Catalog');
  return <Screen title="Models" ref={screen}>
    <VStack className="preferences-actions" gap={2} role="group" aria-label="Models sections">
      <Button label="Catalog" variant={page === 'Catalog' ? 'secondary' : 'ghost'} aria-pressed={page === 'Catalog'} onClick={() => setPage('Catalog')} size="sm" />
      <Button label="Model settings" variant={page === 'Model settings' ? 'secondary' : 'ghost'} aria-pressed={page === 'Model settings'} onClick={() => setPage('Model settings')} size="sm" />
      <Button label="Accounts…" variant={page === 'Accounts' ? 'secondary' : 'ghost'} aria-pressed={isDetached ? page === 'Accounts' : undefined}
        size="sm" onClick={() => isDetached ? setPage('Accounts') : onOpenAccounts()} />
    </VStack>
    {page === 'Catalog' ? <Catalog {...{session, harness, project, screen}} /> : page === 'Model settings' ? <Settings screen={screen} />
      : <AccountsPanel />}
  </Screen>;
}
