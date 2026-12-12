import {Fragment, useCallback, useEffect, useMemo, useRef, useState, useSyncExternalStore, type FormEvent, type ReactNode} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {CheckboxInput} from '@astryxdesign/core/CheckboxInput';
import {SegmentedControl, SegmentedControlItem} from '@astryxdesign/core/SegmentedControl';
import {Stack} from '@astryxdesign/core/Stack';
import {Switch} from '@astryxdesign/core/Switch';
import {Heading, Text} from '@astryxdesign/core/Text';
import {TextInput} from '@astryxdesign/core/TextInput';
import {
  PLUGIN_HARNESSES, TOOLS_REFRESH_MS,
  type AuditRow, type Capability, type FormResult, type HostForm, type HostLimits, type HostPrompt, type ImportResult, type ImportRow, type ImportScan,
  type PluginAction, type PluginActionKind, type PluginDetails, type PluginHarness, type PluginListing, type PluginOutcome,
  type PluginPreview, type PluginRow, type ProviderStatus, type RemoteHostRow, type SandboxRunDetail, type SandboxSettings,
  type SandboxSnapshot, type ServerAction, type ServerForm, type ServerRow, type ToolId, type ToolRow, type ToolsSnapshot,
} from '../shared/tools';
import {
  CATALOG_PAGE, COLLAPSE_AT, COMPONENT_KINDS, NO_FILTERS, NO_OMP_MARKETPLACES, PREVIEW, addAllowedPath, actionFor,
  availabilityLabel, availabilityTone, choosesScope, detailKey, hit, hostSummary, hostTarget,
  installedLabel, narrowing, peerMatrix, pluginFacts, shownPlugins, sandboxEmptyText, sandboxRunSummary, serverStatus,
  shownGroups, shownServers, utc, type PluginFilters, type StateFilter, type Tone, type ToolsSection,
} from './toolsModel';
import './tools.css';

const HARNESS_LABELS: Record<PluginHarness, string> = {codex: 'Codex', claude: 'Claude Code', omp: 'omp', antigravity: 'Antigravity', opencode: 'OpenCode'};
const ACTION_LABELS: Record<PluginActionKind, string> = {
  addMarketplace: 'Add marketplace', install: 'Install', update: 'Update', remove: 'Remove', enable: 'Enable', disable: 'Disable',
};
const SECTIONS: [ToolsSection, string][] = [['builtin', 'Built in'], ['plugins', 'Plugins'], ['servers', 'MCP servers'], ['hosts', 'Remote hosts'], ['peers', 'Peers']];


interface Load<T> {value?: T; error?: string}

function toneClass(tone: Tone): string { return `tools-tone-${tone}`; }

function Alert({children}: {children: ReactNode}) {
  return <p className="tools-error" role="alert">{children}</p>;
}

function Note({children}: {children: ReactNode}) {
  return <p className="tools-note">{children}</p>;
}

function Card({title, count, actions, children}: {title: string; count?: number; actions?: ReactNode; children: ReactNode}) {
  return <Stack as="section" className="tools-card" style={{display: 'grid'}}>
    <header className="tools-card-head">
      <Heading level={3}>{title}{count === undefined ? '' : ` · ${count}`}</Heading>
      {actions && <Stack direction="horizontal" className="tools-actions">{actions}</Stack>}
    </header>
    {children}
  </Stack>;
}

/** Detail rows shown under a tool: provider availability with the reason it can't run. */
function ProviderDetails({details}: {details: ProviderStatus[]}) {
  if (!details.length) return null;
  return <ul className="tools-details">{details.map(detail => <li key={`${detail.kind}:${detail.label}`}>
    <Text as="span" type="inherit" color="inherit" className={toneClass(availabilityTone(detail.availability))}>{detail.label}</Text>
    <Text as="span" type="inherit" color="inherit">{availabilityLabel(detail.availability)} · {detail.detail}</Text>
  </li>)}</ul>;
}

// A write can outlive its form or project selection. Refresh the current Tools and Configs
// views, never the project captured by the button that started the write.
type RefreshBatch = Map<string, Promise<[ToolsSnapshot, HostPrompt[]]>>;
const toolsViews = new Set<(batch: RefreshBatch) => Promise<void>>();

// A focus or visibility change supersedes the pending poll.
function watchTools(load: (quiet: boolean) => Promise<void>, initial = true) {
  let timer: number | undefined;
  let generation = 0;
  async function refresh(quiet: boolean) {
    const current = ++generation;
    window.clearTimeout(timer);
    if (document.hidden) return;
    await load(quiet);
    if (current === generation && !document.hidden) schedule();
  }
  const schedule = () => { timer = window.setTimeout(() => void refresh(true), TOOLS_REFRESH_MS); };
  const reload = () => void refresh(false);
  window.addEventListener('focus', reload);
  document.addEventListener('visibilitychange', reload);
  if (initial) reload();
  else schedule();
  return () => {
    generation++;
    window.clearTimeout(timer);
    window.removeEventListener('focus', reload);
    document.removeEventListener('visibilitychange', reload);
  };
}

function useToolChange() {
  const pending = useRef(false);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string>();
  const [notice, setNotice] = useState<string>();

  async function run(operation: () => Promise<void>) {
    if (pending.current) return;
    pending.current = true;
    setBusy(true);
    setError(undefined);
    setNotice(undefined);
    try {
      // Start IPC in the input event. A declined review or invalid form keeps its draft.
      await operation();
    } catch (cause) {
      setError(String(cause));
    } finally {
      pending.current = false;
      setBusy(false);
    }
  }
  function change(commit: () => Promise<void | 'unchanged'>) {
    return run(async () => {
      if (await commit() === 'unchanged' || !toolsViews.size) return;
      // Never reuse a read started before this write, even if it is still in flight.
      const batch: RefreshBatch = new Map();
      await Promise.all(Array.from(toolsViews, refresh => refresh(batch)));
    });
  }
  return {busy, error, notice, setError, setNotice, run, change};
}

/** One tool with its per-project switch; toggling records the choice in the app config. */
function ToolRows({tools, onToggle, busy}: {tools: ToolRow[]; onToggle: (tools: ToolId[], enabled: boolean) => void; busy: boolean}) {
  const [all, setAll] = useState(false);
  const [expanded, setExpanded] = useState<Record<string, boolean>>({});
  const shown = all || tools.length <= COLLAPSE_AT ? tools : tools.slice(0, PREVIEW);
  return <>
    {shown.map(tool => <Stack className="tools-row" key={tool.name} style={{display: 'grid'}}>
      <CheckboxInput label={tool.name} size="sm" value={tool.enabled} isDisabled={busy}
        onChange={enabled => onToggle([{server: '', tool: tool.name}], enabled)} />
      <Text type="supporting" color="secondary" className="tools-row-copy">{tool.description}</Text>
      {tool.details.length > 0 && <Button size="sm" variant="ghost" label={expanded[tool.name] ? 'Hide status' : 'Status'}
        onClick={() => setExpanded(current => ({...current, [tool.name]: !current[tool.name]}))} />}
      {expanded[tool.name] && <ProviderDetails details={tool.details} />}
    </Stack>)}
    {tools.length > COLLAPSE_AT && <Button size="sm" variant="ghost" label={all ? 'Show fewer' : `Show all ${tools.length}`}
      onClick={() => setAll(!all)} />}
  </>;
}

function ServerTools({server, onToggle, busy}: {server: ServerRow; onToggle: (tools: ToolId[], enabled: boolean) => void; busy: boolean}) {
  const [all, setAll] = useState(false);
  const shown = all || server.tools.length <= COLLAPSE_AT ? server.tools : server.tools.slice(0, PREVIEW);
  return <>
    {shown.length === 0 && <Note>This server declares no tools.</Note>}
    {shown.map(tool => <Stack className="tools-row" key={tool.name} style={{display: 'grid'}}>
      <CheckboxInput label={tool.name} size="sm" value={tool.enabled} isDisabled={busy}
        onChange={enabled => onToggle([{server: server.name, tool: tool.name}], enabled)} />
      <Text type="supporting" color="secondary" className="tools-row-copy">{tool.description}</Text>
    </Stack>)}
    {server.tools.length > COLLAPSE_AT && <Button size="sm" variant="ghost" label={all ? 'Show fewer' : `Show all ${server.tools.length}`}
      onClick={() => setAll(!all)} />}
  </>;
}

/**
 * The sandbox tile and the Tools page's Sandbox card read one shared snapshot, so opening both
 * tiles probes the providers once and a recheck in either place updates both.
 */
let sandboxState: Load<SandboxSnapshot> = {};
let sandboxPending: Promise<void> | undefined;
const sandboxListeners = new Set<() => void>();
let stopSandbox: () => void;

function publishSandbox(next: Load<SandboxSnapshot>) {
  sandboxState = next;
  for (const notify of sandboxListeners) notify();
}

function subscribeSandbox(notify: () => void) {
  sandboxListeners.add(notify);
  if (sandboxListeners.size === 1) {
    // Runs appear as they start and finish; polling the snapshot never re-probes the providers.
    stopSandbox = watchTools(() => fetchSandbox('poll').catch(() => {}), false);
  }
  return () => {
    sandboxListeners.delete(notify);
    if (!sandboxListeners.size) stopSandbox();
  };
}

function fetchSandbox(mode: 'poll' | 'reload' | 'recheck'): Promise<void> {
  if (sandboxPending) {
    if (mode === 'poll') return sandboxPending;
    return sandboxPending.catch(() => undefined).then(() => fetchSandbox(mode));
  }
  sandboxPending = window.omgui.sandboxSnapshot(mode === 'recheck').then(value => publishSandbox({value}), cause => {
    publishSandbox({...sandboxState, error: String(cause)});
    throw cause;
  }).finally(() => { sandboxPending = undefined; });
  return sandboxPending;
}

function useSandbox(detached: boolean): Load<SandboxSnapshot> {
  const snapshot = useSyncExternalStore(subscribeSandbox, () => sandboxState);
  const first = useRef(true);
  useEffect(() => {
    const initial = first.current;
    first.current = false;
    // A tile that opens with a snapshot already in the store shows it without another probe;
    // showing or detaching the tile later reloads it, and concurrent mounts share one request.
    if (initial && (sandboxState.value || sandboxState.error)) return;
    void fetchSandbox('poll').catch(() => {});
  }, [detached]);
  return snapshot;
}

/** One run's result, read after the tile selects it so a snapshot never carries patches. */
function RunDetailCard({detail, applying, onApply}: {detail: SandboxRunDetail; applying: boolean; onApply: () => void}) {
  return <>
    <strong>{detail.label} · {detail.state}{detail.isolated ? ' · isolated checkout' : ''}</strong>
    <Text as="span" type="inherit" color="inherit">{detail.task}</Text>
    <Text as="span" type="inherit" color="inherit" className="tools-mono">{detail.workspace}</Text>
    {detail.error && <Alert>{detail.error}</Alert>}
    {detail.finalMessage && <Text type="supporting" color="secondary">{detail.finalMessage}</Text>}
    {detail.files.length > 0 && <ul className="tools-details">{detail.files.map(file => <li key={file.path}>
      <Text as="span" type="inherit" color="inherit" className="tools-mono">{file.path}</Text>
      <Text as="span" type="inherit" color="inherit">{file.binary ? 'binary' : `+${file.added} −${file.removed}`}</Text>
    </li>)}</ul>}
    {detail.filesTotal > detail.files.length && <Note>…and {detail.filesTotal - detail.files.length} more files.</Note>}
    {detail.patch && <pre className="tools-code">{detail.patch}</pre>}
    {detail.patchTruncated && <Note>The patch shown is trimmed; applying uses the full retained patch.</Note>}
    {detail.pending
      ? <Stack direction="horizontal" className="tools-actions"><Button size="sm" variant="primary" label={applying ? 'Applying…' : 'Apply patch'}
          isDisabled={applying} onClick={onApply} /></Stack>
      : detail.applied ? <Note>This patch was applied to the workspace.</Note> : null}
  </>;
}

const GUEST_FIELDS = [
  ['firecrackerKernel', 'Firecracker kernel'],
  ['firecrackerRootfs', 'Firecracker root filesystem'],
  ['vmDisk', 'QEMU guest disk'],
  ['vmKernel', 'QEMU guest kernel (optional)'],
] as const;

/** Saved sandbox settings and the providers this machine can actually run. */
export function SandboxPanel({detached = false}: {detached?: boolean}) {
  const snapshot = useSandbox(detached);
  const [edit, setEdit] = useState<Pick<SandboxSnapshot, 'settings' | 'revision'>>();
  const proposal = edit ?? snapshot.value;
  const draft = proposal?.settings;
  const [host, setHost] = useState('');
  const [pathError, setPathError] = useState<string>();
  const {busy, notice, error, setNotice, setError, run} = useToolChange();
  const [selected, setSelected] = useState<number>();
  const [detail, setDetail] = useState<Load<SandboxRunDetail>>({});
  const [applying, setApplying] = useState(false);

  function update(fields: Partial<SandboxSettings>) {
    if (proposal) setEdit({revision: proposal.revision, settings: {...proposal.settings, ...fields}});
  }

  const selectedState = snapshot.value?.runs.find(run => run.run === selected)?.state;
  // A run pruned from the native board has no result left to show.
  useEffect(() => {
    if (selected !== undefined && snapshot.value && !snapshot.value.runs.some(run => run.run === selected)) setSelected(undefined);
  }, [selected, snapshot.value]);
  // Reload the result when the selected run changes or its state moves from running to done.
  useEffect(() => {
    if (selected === undefined) {
      setDetail({});
      return;
    }
    let disposed = false;
    window.omgui.sandboxRunDetail(selected).then(value => {
      if (!disposed) setDetail({value});
    }, cause => {
      if (!disposed) setDetail({error: String(cause)});
    });
    return () => { disposed = true; };
  }, [selected, selectedState]);

  async function applySelected() {
    if (selected === undefined || applying) return;
    setApplying(true);
    setNotice(undefined);
    setError(undefined);
    try {
      const next = await window.omgui.sandboxRunApply(selected);
      if (next) {
        setDetail({value: next});
        setNotice('Sandbox patch applied to the workspace.');
      } else {
        setNotice('The sandbox patch was not applied.');
      }
      await fetchSandbox('reload');
    } catch (cause) {
      setError(String(cause));
    } finally {
      setApplying(false);
    }
  }

  function check() {
    void run(async () => {
      await fetchSandbox('recheck');
      setNotice('Sandbox status checked.');
    });
  }

  function save() {
    if (!proposal) return;
    const {settings, revision} = proposal;
    void run(async () => {
      if (!await window.omgui.sandboxSave({...settings, dockerImage: settings.dockerImage.trim()}, revision)) {
        setNotice('Sandbox settings were not saved.');
        return;
      }
      setNotice('Sandbox settings saved.');
      // A poll that began before this save may still resolve with the previous settings.
      // Recheck after it finishes, keeping the reviewed draft until a fresh read succeeds.
      await fetchSandbox('recheck');
      setEdit(undefined);
    });
  }

  function addHost() {
    if (!draft) return;
    const alias = host.trim();
    if (!alias || alias.length > 255 || /\s/u.test(alias) || alias.startsWith('-')) {
      return setPathError('The host must be one alias without spaces');
    }
    if (draft.sshHosts.includes(alias)) return setPathError('That host is already listed');
    setPathError(undefined);
    update({sshHosts: [...draft.sshHosts, alias]});
    setHost('');
  }

  if (!draft) return <Card title="Sandbox">{snapshot.error ? <Alert>{snapshot.error}</Alert> : <Note>Checking which sandboxes this machine can run…</Note>}</Card>;
  return <Card title="Sandbox" actions={<>
    <Button size="sm" variant="ghost" label="Check again" isDisabled={busy} onClick={check} />
  </>}>
    {snapshot.error && <Alert>{snapshot.error}</Alert>}
    <Text type="supporting" color="secondary">Local, top-level omp sessions in Full access can choose a ready provider with sandbox_task. Start or reconnect the session after changing these settings. Provider checks do not boot guests or mount a checkout.</Text>
    <ul className="tools-details">{snapshot.value?.statuses.map(status => <li key={status.kind}>
      <Text as="span" type="inherit" color="inherit" className={toneClass(availabilityTone(status.availability))}>{status.label}</Text>
      <Text as="span" type="inherit" color="inherit">{availabilityLabel(status.availability)} · {status.detail}</Text>
    </li>)}</ul>
    {snapshot.value?.isolationBackend === 'ovnfs'
      ? <Note>Change isolation will try an ovnfs checkout. If the mount fails, the run stops without editing your original files.</Note>
      : <Note>Change isolation uses a separate Git checkout. Install ovnfs on Linux or macOS to prefer a copy-on-write checkout.</Note>}
    <Text as="span" type="inherit" color="inherit" className="tools-field-label">Runs</Text>
    {snapshot.value?.runs.length
      ? <ul className="tools-list">{snapshot.value.runs.map(run => <li key={run.run}>
          <button type="button" className="tools-plugin-row" aria-pressed={selected === run.run}
            onClick={() => setSelected(run.run)}>
            <strong>{run.label}</strong>
            <Text as="span" type="inherit" color="inherit" className="tools-tone-muted">{sandboxRunSummary(run)}</Text>
            <Text as="span" type="inherit" color="inherit">{run.task}</Text>
            <Text as="span" type="inherit" color="inherit" className="tools-tone-muted">{run.isolated ? 'isolated checkout of' : 'directly in'} {run.workspace}</Text>
          </button>
        </li>)}</ul>
      : <Note>{sandboxEmptyText(snapshot.value?.statuses ?? null)}</Note>}
    {selected !== undefined && <Stack className="tools-audit" style={{display: 'grid'}}>
      {detail.value
        ? <RunDetailCard detail={detail.value} applying={applying} onApply={() => void applySelected()} />
        : detail.error ? <Alert>{detail.error}</Alert> : <Note>Loading the run…</Note>}
    </Stack>}
    <form className="tools-form" onSubmit={event => {
      event.preventDefault();
      save();
    }}>
      <label>Docker image
        <input value={draft.dockerImage} maxLength={255} autoComplete="off" disabled={busy}
          placeholder={snapshot.value?.defaultImage ?? 'image'}
          onChange={event => update({dockerImage: event.currentTarget.value})} />
      </label>
      <Switch label="Give the container network access" value={draft.dockerNetwork} isDisabled={busy}
        onChange={dockerNetwork => update({dockerNetwork})} />
      <Note>Docker needs a local Linux daemon, a compatible image already on the machine, and the sandbox stub.</Note>
      <Text as="span" type="inherit" color="inherit" className="tools-field-label">Virtual machines</Text>
      <Note>Use trusted guest files and absolute paths. The Linux guest must run the sandbox stub on its first serial port. Firecracker requires KVM; desktop virtual machines run without network access.</Note>
      {GUEST_FIELDS.map(([key, label]) => <TextInput key={key} htmlName={key} label={label} width="100%"
        value={draft[key]} isDisabled={busy} autoComplete="off"
        onChange={value => update({[key]: value})} />)}
      <Text as="span" type="inherit" color="inherit" className="tools-field-label">Saved SSH hosts</Text>
      <Note>These aliases are saved in your configuration. Desktop sessions cannot run sandbox workers over SSH.</Note>
      {draft.sshHosts.length === 0 ? <Note>No SSH hosts saved for sandbox runs.</Note> : <ul className="tools-chips">{draft.sshHosts.map(alias =>
        <li key={alias}><Text as="span" type="inherit" color="inherit">{alias}</Text><Button size="sm" variant="ghost" label={`Remove ${alias}`} isDisabled={busy}
          onClick={() => update({sshHosts: draft.sshHosts.filter(item => item !== alias)})} /></li>)}</ul>}
      <Stack direction="horizontal" className="tools-inline">
        <input aria-label="SSH host alias" value={host} maxLength={255} autoComplete="off" disabled={busy} placeholder="build"
          onChange={event => setHost(event.currentTarget.value)}
          onKeyDown={event => {
            if (event.key !== 'Enter') return;
            event.preventDefault();
            addHost();
          }} />
        <Button type="button" size="sm" variant="secondary" label="Add host" isDisabled={busy || !host.trim()} onClick={addHost} />
      </Stack>
      {pathError && <Alert>{pathError}</Alert>}
      <Stack direction="horizontal" className="tools-actions">
        <Button type="submit" variant="primary" label="Save sandbox settings" isDisabled={busy} />
        <Button type="button" variant="ghost" label="Discard changes" isDisabled={busy} onClick={() => void run(async () => {
          setEdit(undefined);
          await fetchSandbox('reload');
        })} />
      </Stack>
      {notice && <p role="status">{notice}</p>}
      {error && <Alert>{error}</Alert>}
    </form>
  </Card>;
}

function BuiltinSection({groups, query, onToggle, busy, detached}: {
  groups: ToolsSnapshot['groups']; query: string; onToggle: (tools: ToolId[], enabled: boolean) => void; busy: boolean; detached: boolean;
}) {
  const [closed, setClosed] = useState<Record<string, boolean>>({});
  const shown = shownGroups(groups, query);
  if (shown.length === 0) return <Note>No built in tool matches the filter.</Note>;
  return <Stack className="tools-grid" style={{display: 'grid'}}>
    {shown.map(group => <Card key={group.key} title={group.title}>
      {group.note && <Note>{group.note}</Note>}
      <Button size="sm" variant="ghost" label={closed[group.key] ? 'Show tools' : 'Hide tools'}
        onClick={() => setClosed(current => ({...current, [group.key]: !current[group.key]}))} />
      {!closed[group.key] && <ToolRows tools={group.tools} onToggle={onToggle} busy={busy} />}
    </Card>)}
    <SandboxPanel detached={detached} />
  </Stack>;
}

function useAddForm<T extends HostForm | ServerForm>(
  initial: T, add: (form: T) => Promise<FormResult | null>, success: (form: T) => string, onAdded?: () => void,
) {
  const [form, setForm] = useState(initial);
  const [errors, setErrors] = useState<Record<string, string>>({});
  const {busy, error, notice, setNotice, change} = useToolChange();

  function submit(event: FormEvent<HTMLFormElement>) {
    event.preventDefault();
    void change(async () => {
      setErrors({});
      const result = await add(form);
      if (result === null) {
        setNotice('Server not added.');
        return 'unchanged';
      }
      if (result.errors) {
        setErrors(result.errors);
        return 'unchanged';
      }
      setNotice(result.notice ?? success(form));
      onAdded?.();
    });
  }

  function field<K extends keyof T>(key: K, value: T[K]) {
    setForm(current => ({...current, [key]: value}));
  }
  return {form, field, errors, busy, error, notice, submit};
}

function AddServer({onClose}: {onClose: () => void}) {
  const {form, field, errors, busy, error, notice, submit} = useAddForm<ServerForm>(
    {name: '', http: false, command: '', url: ''}, window.omgui.toolsAddServer, () => 'Server added.', onClose,
  );
  return <Card title="Add MCP server" actions={<Button size="sm" variant="ghost" label="Close" isDisabled={busy} onClick={onClose} />}>
    <form className="tools-form" onSubmit={submit}>
      <label>Name
        <input value={form.name} maxLength={255} autoComplete="off" disabled={busy} placeholder="my-server"
          onChange={event => field('name', event.currentTarget.value)} />
        {errors.name && <Alert>{errors.name}</Alert>}
      </label>
      <SegmentedControl value={form.http ? 'http' : 'stdio'} onChange={value => field('http', value === 'http')}
        label="Server transport" size="sm" isDisabled={busy}>
        <SegmentedControlItem value="stdio" label="stdio" />
        <SegmentedControlItem value="http" label="HTTP" />
      </SegmentedControl>
      {form.http ? <label>URL
        <input value={form.url} maxLength={4096} autoComplete="off" disabled={busy} placeholder="https://host/mcp"
          onChange={event => field('url', event.currentTarget.value)} />
        {errors.url && <Alert>{errors.url}</Alert>}
      </label> : <label>Command
        <input value={form.command} maxLength={16 * 1024} autoComplete="off" disabled={busy} placeholder="npx -y @scope/server"
          onChange={event => field('command', event.currentTarget.value)} />
        {errors.command && <Alert>{errors.command}</Alert>}
      </label>}
      <Text type="supporting" color="secondary">Only add commands and URLs you trust. A stdio server runs a local program whenever it starts.</Text>
      <Stack direction="horizontal" className="tools-actions">
        <Button type="submit" variant="primary" label={form.http ? 'Add server' : 'Add and start server'} isDisabled={busy || !form.name.trim()} />
        <Button type="button" variant="ghost" label="Cancel" isDisabled={busy} onClick={onClose} />
      </Stack>
      {notice && <p role="status">{notice}</p>}
      {error && <Alert>{error}</Alert>}
    </form>
  </Card>;
}

function ImportPanel({project, onClose}: {project: string; onClose: () => void}) {
  const [scan, setScan] = useState<Load<ImportScan>>({});
  const [picked, setPicked] = useState<Set<number>>(new Set());
  const [results, setResults] = useState<Record<number, ImportResult>>({});
  const {busy, error, change} = useToolChange();

  useEffect(() => {
    let active = true;
    void window.omgui.toolsImportScan(project).then(next => {
      if (!active) return;
      setScan({value: next});
      setPicked(new Set(next.entries.filter(entry => !entry.exists).map(entry => entry.index)));
    }, cause => {
      if (active) setScan({error: String(cause)});
    });
    return () => { active = false; };
  }, [project]);

  function submit() {
    const source = scan.value;
    if (!source || picked.size === 0) return;
    void change(async () => {
      const rows = await window.omgui.toolsImportSubmit(source.scan, [...picked]);
      const next: Record<number, ImportResult> = {};
      for (const row of rows) next[row.index] = row;
      setResults(next);
    });
  }

  function outcome(entry: ImportRow): ReactNode {
    const result = results[entry.index];
    if (result) {
      if (result.outcome === 'imported') return <Text type="supporting" className={toneClass('ok')}>{result.detail || 'imported'}</Text>;
      if (result.outcome === 'duplicate') return <Text type="supporting" className={toneClass('warn')}>skipped: already registered as {result.detail}</Text>;
      return <Text type="supporting" className={toneClass('danger')}>failed: {result.detail}</Text>;
    }
    return entry.exists ? <Text type="supporting" className={toneClass('warn')}>already registered</Text> : null;
  }

  return <Card title="Import from .claude, .cursor, .codex" actions={<Button size="sm" variant="ghost" label="Close" onClick={onClose} />}>
    {scan.error && <Alert>{scan.error}</Alert>}
    {!scan.value && !scan.error && <Note>Scanning…</Note>}
    {scan.value && <>
      {scan.value.entries.length === 0 && <Note>No server configs found</Note>}
      <ul className="tools-list">{scan.value.entries.map(entry => <li key={entry.index}>
        <CheckboxInput label={entry.name} size="sm" value={picked.has(entry.index)} isDisabled={busy}
          onChange={checked => setPicked(current => {
            const next = new Set(current);
            if (checked) next.add(entry.index); else next.delete(entry.index);
            return next;
          })} />
        <Text type="supporting" color="secondary">{entry.app} · {entry.file}</Text>
        {outcome(entry)}
      </li>)}</ul>
      {scan.value.errors.map(note => <Text key={note} type="supporting" className={toneClass('warn')}>{note}</Text>)}
      <Text type="supporting" color="secondary">Imported servers start disabled. Open MCP servers and press Start on one to confirm before its local program runs.</Text>
      <Stack direction="horizontal" className="tools-actions">
        <Button variant="primary" label="Import selected" isDisabled={busy || picked.size === 0} onClick={submit} />
        <Button variant="ghost" label="Cancel" isDisabled={busy} onClick={onClose} />
      </Stack>
    </>}
    {error && <Alert>{error}</Alert>}
  </Card>;
}

function ServerCard({server, busy, onToggle, onAction}: {
  server: ServerRow; busy: boolean;
  onToggle: (tools: ToolId[], enabled: boolean) => void; onAction: (name: string, action: ServerAction) => void;
}) {
  const status = serverStatus(server);
  const state = server.tools.every(tool => tool.enabled) ? 'on' : server.tools.some(tool => tool.enabled) ? 'mixed' : 'off';
  const kind = server.hosted ? 'app' : server.surface ? 'surface' : '';
  return <Card title={server.name} count={server.tools.length}>
    <Stack direction="horizontal" className="tools-row-meta">
      <Text type="supporting" className={toneClass(status.tone)}>{status.label}</Text>
      {server.transport && <Text type="supporting" color="secondary" className="tools-mono">{server.transport}</Text>}
      {kind && <Text type="supporting" className={toneClass('muted')}>{kind}</Text>}
      {server.tools.length > 0 && <Button size="sm" variant="ghost" label={`Tools: ${state}`} isDisabled={busy}
        onClick={() => onToggle(server.tools.map(tool => ({server: server.name, tool: tool.name})), state !== 'on')} />}
      {!server.hosted && <Stack direction="horizontal" className="tools-actions">
        <Button size="sm" variant="secondary" label="Start" isDisabled={busy || server.status === 'running'} onClick={() => onAction(server.name, 'start')} />
        <Button size="sm" variant="secondary" label="Stop" isDisabled={busy || server.status === 'stopped'} onClick={() => onAction(server.name, 'stop')} />
        <Button size="sm" variant="secondary" label="Restart" isDisabled={busy} onClick={() => onAction(server.name, 'restart')} />
        <Button size="sm" variant="ghost" label="Remove" isDisabled={busy} onClick={() => onAction(server.name, 'remove')} />
      </Stack>}
    </Stack>
    {server.note && <Note>{server.note}</Note>}
    {server.error && <Alert>{server.error}</Alert>}
    <ServerTools server={server} onToggle={onToggle} busy={busy} />
  </Card>;
}

function ServersSection({servers, serversError, project, query, busy, onToggle, onAction}: {
  servers: ServerRow[]; serversError: string | null; project: string; query: string; busy: boolean;
  onToggle: (tools: ToolId[], enabled: boolean) => void;
  onAction: (name: string, action: ServerAction) => void;
}) {
  const [adding, setAdding] = useState(false);
  const [importing, setImporting] = useState(false);
  const shown = shownServers(servers, query);
  return <>
    <Stack direction="horizontal" className="tools-toolbar">
      <Button size="sm" variant="secondary" label="Add server" onClick={() => {setImporting(false); setAdding(true);}} />
      <Button size="sm" variant="secondary" label="Import" onClick={() => {setAdding(false); setImporting(true);}} />
    </Stack>
    {serversError && <Alert>{serversError}</Alert>}
    {adding && <AddServer onClose={() => setAdding(false)} />}
    {importing && <ImportPanel project={project} onClose={() => setImporting(false)} />}
    {shown.length === 0 && !serversError ? <Note>{query.trim() ? 'No server matches the filter' : 'No MCP servers'}</Note>
      : <Stack className="tools-grid" style={{display: 'grid'}}>{shown.map(({server}) => <ServerCard key={server.name} server={server}
        busy={busy} onToggle={onToggle} onAction={onAction} />)}</Stack>}
  </>;
}

interface HostDraft extends HostLimits {input: string}

function HostCard({host, query, busy}: {host: RemoteHostRow; query: string; busy: boolean}) {
  const [limits, setLimits] = useState<HostDraft>();
  const [audit, setAudit] = useState<Load<AuditRow[]>>();
  const {busy: working, error, notice, setError, setNotice, change} = useToolChange();

  if (!hit(query, host.alias, host.host, host.user)) return null;

  function save() {
    if (!limits) return;
    void change(async () => {
      const next = await window.omgui.toolsSaveLimits(host.alias, {
        readOnly: limits.readOnly, commands: limits.commands, autoApprove: limits.autoApprove, allowedPaths: limits.allowedPaths,
      });
      if (next.status === 'canceled') {
        setNotice('Limits were not changed.');
        return 'unchanged';
      }
      setNotice(next.notice ? `Saved ${host.alias}. ${next.notice}` : `Saved ${host.alias}.`);
      setLimits(undefined);
    });
  }

  async function loadAudit() {
    setAudit({});
    try {
      setAudit({value: await window.omgui.toolsAudit(host.alias)});
    } catch (cause) {
      setAudit({error: String(cause)});
    }
  }

  function editLimits(change: Partial<HostLimits>) {
    if (limits) setLimits({...limits, ...change});
  }

  return <Card title={host.alias} actions={<>
    <Button size="sm" variant="secondary" label="Limits" isDisabled={busy || working}
      onClick={() => setLimits(limits ? undefined : {readOnly: host.readOnly, commands: host.commands, autoApprove: host.autoApprove, allowedPaths: host.allowedPaths, input: ''})} />
    <Button size="sm" variant="ghost" label="Audit log" isDisabled={busy || working} onClick={() => void loadAudit()} />
    <Button size="sm" variant="ghost" label="Remove" isDisabled={busy || working} onClick={() => void change(() => window.omgui.toolsRemoveHost(host.alias))} />
  </>}>
    <Text type="supporting" color="secondary" className="tools-mono">{hostTarget(host)}</Text>
    <Text type="supporting" color="secondary">{hostSummary(host)}</Text>
    {limits && <form className="tools-form" onSubmit={event => {event.preventDefault(); void save();}}>
      <Switch label="Read only" value={limits.readOnly} isDisabled={working}
        onChange={readOnly => editLimits({readOnly})} />
      <Switch label="Commands allowed" value={limits.commands} isDisabled={working}
        onChange={commands => editLimits({commands})} />
      <Switch label="Run writes and commands without asking" value={limits.autoApprove} isDisabled={working}
        onChange={autoApprove => editLimits({autoApprove})} />
      <Text as="span" type="inherit" color="inherit" className="tools-field-label">Allowed paths</Text>
      {limits.allowedPaths.length === 0 ? <Note>No paths allowed.</Note> : <ul className="tools-chips">
        {limits.allowedPaths.map(path => <li key={path}><Text as="span" type="inherit" color="inherit" className="tools-mono">{path}</Text>
          <Button size="sm" variant="ghost" label={`Remove ${path}`} isDisabled={working}
            onClick={() => editLimits({allowedPaths: limits.allowedPaths.filter(item => item !== path)})} />
        </li>)}
      </ul>}
      <Stack direction="horizontal" className="tools-inline">
        <input aria-label="Allowed path" value={limits.input} maxLength={1024} autoComplete="off" disabled={working}
          placeholder="/srv/app"
          onChange={event => setLimits({...limits, input: event.currentTarget.value})} />
        <Button type="button" size="sm" variant="secondary" label="Add path" isDisabled={working || !limits.input.trim()}
          onClick={() => {
            const next = addAllowedPath(limits.allowedPaths, limits.input);
            if ('error' in next) return setError(next.error);
            setError(undefined);
            setLimits({...limits, allowedPaths: next.paths, input: ''});
          }} />
      </Stack>
      <Stack direction="horizontal" className="tools-actions">
        <Button type="submit" variant="primary" label="Save limits" isDisabled={working} />
        <Button type="button" variant="ghost" label="Cancel" isDisabled={working} onClick={() => {setLimits(undefined); setError(undefined);}} />
      </Stack>
    </form>}
    {audit && <Stack className="tools-audit" style={{display: 'grid'}}>
      <Heading level={4}>Audit log</Heading>
      {audit.error && <Alert>{audit.error}</Alert>}
      {!audit.value && !audit.error && <Note>Reading the audit log…</Note>}
      {audit.value?.length === 0 && <Note>No entries</Note>}
      {audit.value && audit.value.length > 0 && <ul className="tools-list">{audit.value.map(row => <li key={row.id}>
        <Text type="supporting" color="secondary">{utc(row.atMs)} · {row.action} · {row.target}</Text>
        <Text type="supporting" className={toneClass(row.outcome === 'ok' ? 'ok' : 'danger')}>{row.outcome}{row.detail ? `: ${row.detail}` : ''}</Text>
        <Text type="supporting" color="secondary">{row.sessionId}</Text>
      </li>)}</ul>}
      <Button size="sm" variant="ghost" label="Close" onClick={() => setAudit(undefined)} />
    </Stack>}
    {notice && <p role="status">{notice}</p>}
    {error && <Alert>{error}</Alert>}
  </Card>;
}

function AddHost({onClose}: {onClose: () => void}) {
  const {form, field, errors, busy, error, notice, submit} = useAddForm<HostForm>(
    {alias: '', hostname: '', user: '', port: ''}, window.omgui.toolsAddHost, form => `Added ${form.alias.trim()}.`,
  );
  return <Card title="Add remote host" actions={<Button size="sm" variant="ghost" label="Close" isDisabled={busy} onClick={onClose} />}>
    <form className="tools-form" onSubmit={submit}>
      <label>Alias
        <input value={form.alias} maxLength={255} autoComplete="off" disabled={busy} placeholder="build"
          onChange={event => field('alias', event.currentTarget.value)} />
        {errors.alias && <Alert>{errors.alias}</Alert>}
      </label>
      <label>Hostname
        <input value={form.hostname} maxLength={255} autoComplete="off" disabled={busy} placeholder="build.internal"
          onChange={event => field('hostname', event.currentTarget.value)} />
        {errors.hostname && <Alert>{errors.hostname}</Alert>}
      </label>
      <label>User
        <input value={form.user} maxLength={255} autoComplete="off" disabled={busy} placeholder="optional"
          onChange={event => field('user', event.currentTarget.value)} />
        {errors.user && <Alert>{errors.user}</Alert>}
      </label>
      <label>Port
        <input value={form.port} maxLength={16} autoComplete="off" disabled={busy} placeholder="optional"
          onChange={event => field('port', event.currentTarget.value)} />
        {errors.port && <Alert>{errors.port}</Alert>}
      </label>
      <Text type="supporting" color="secondary">New hosts start read only and keep their paths empty until you open their limits.</Text>
      <Stack direction="horizontal" className="tools-actions">
        <Button type="submit" variant="primary" label="Add host" isDisabled={busy || !form.alias.trim() || !form.hostname.trim()} />
        <Button type="button" variant="ghost" label="Cancel" isDisabled={busy} onClick={onClose} />
      </Stack>
      {notice && <p role="status">{notice}</p>}
      {error && <Alert>{error}</Alert>}
    </form>
  </Card>;
}

function HostsSection({hosts, query, busy}: {hosts: RemoteHostRow[]; query: string; busy: boolean}) {
  const [adding, setAdding] = useState(false);
  const {busy: working, error, notice, setNotice, change} = useToolChange();

  function importHosts() {
    void change(async () => {
      const next = await window.omgui.toolsImportSshHosts();
      setNotice(next ?? 'No new hosts in ~/.ssh/config.');
    });
  }

  const shown = hosts.filter(host => hit(query, host.alias, host.host, host.user));
  return <>
    <Stack direction="horizontal" className="tools-toolbar">
      <Button size="sm" variant="secondary" label="Import from ssh config" isDisabled={working} onClick={importHosts} />
      <Button size="sm" variant="secondary" label="Add host" onClick={() => setAdding(!adding)} />
    </Stack>
    {adding && <AddHost onClose={() => setAdding(false)} />}
    {notice && <p role="status">{notice}</p>}
    {error && <Alert>{error}</Alert>}
    {shown.length === 0 ? <Note>{query.trim() ? 'No remote host matches the filter' : 'No remote hosts'}</Note>
      : <Stack className="tools-grid" style={{display: 'grid'}}>{hosts.map(host => <HostCard key={host.alias} host={host} query={query}
        busy={busy || working} />)}</Stack>}
  </>;
}

function HostPrompts({prompts, busy}: {prompts: HostPrompt[]; busy: boolean}) {
  const {busy: working, error, change} = useToolChange();

  // The host confirms a trust change itself; declining leaves the question waiting.
  function answer(prompt: HostPrompt, value: 'Trust' | 'Reject') {
    void change(() => window.omgui.toolsAnswerHostPrompt(prompt.id, value));
  }

  return <>
    <Card title="SSH host keys">
      <Note>These connections are waiting for you. A tool approval still appears in its own session.</Note>
      {error && <Alert>{error}</Alert>}
    </Card>
    <Stack className="tools-grid" style={{display: 'grid'}}>{prompts.map(prompt => <Card key={prompt.id} title={prompt.title}>
      <Text type="supporting" color="secondary" className="tools-code">{prompt.body}</Text>
      <Stack direction="horizontal" className="tools-actions">
        <Button size="sm" variant="primary" label="Trust key" isDisabled={busy || working}
          onClick={() => answer(prompt, 'Trust')} />
        <Button size="sm" variant="ghost" label="Reject" isDisabled={busy || working}
          onClick={() => answer(prompt, 'Reject')} />
      </Stack>
    </Card>)}</Stack>
  </>;
}

function PeersSection({snapshot, query}: {snapshot: ToolsSnapshot; query: string}) {
  const [filter, setFilter] = useState<string | null>(null);
  const builtin = useMemo(() => [...new Set(snapshot.groups.flatMap(group => group.tools.map(tool => tool.name)))], [snapshot.groups]);
  const servers = shownServers(snapshot.servers, query);
  const matrix = peerMatrix(snapshot.peers, builtin, servers, filter);
  return <Card title="Tools each peer's grant allows">
    {snapshot.peersError && <Alert>{snapshot.peersError}</Alert>}
    <Stack direction="horizontal" className="tools-inline">
      <label>Peer
        <select value={filter ?? ''} onChange={event => setFilter(event.currentTarget.value || null)}>
          <option value="">All peers</option>
          {snapshot.peers.map(peer => <option key={peer.key} value={peer.key}>{peer.name}</option>)}
        </select>
      </label>
    </Stack>
    {matrix.peers.length === 0 ? <Note>No peers</Note> : <Stack className="tools-table-wrap">
      <table className="tools-table">
        <thead><tr><th scope="col">Tool</th>{matrix.peers.map(peer => <th key={peer.key} scope="col">{peer.name}</th>)}</tr></thead>
        <tbody>{matrix.rows.map(row => <tr key={row.label}>
          <th scope="row" className="tools-mono">{row.label}</th>
          {row.allowed.map((allowed, index) => <td key={matrix.peers[index].key}
            className={toneClass(allowed ? 'ok' : 'muted')}>{allowed ? 'allowed' : 'no'}</td>)}
        </tr>)}</tbody>
      </table>
    </Stack>}
  </Card>;
}

/** A reply can only update the entry that requested it. Refresh keeps the last good
 * listing on failure, but clearing inspections retires even in-flight detail reads. */
function usePluginReads<T>() {
  const [entries, setEntries] = useState<Record<string, Load<T> & {pending?: Promise<T>}>>({});
  async function read(key: string, pending: Promise<T>) {
    setEntries(current => ({...current, [key]: {value: current[key]?.value, pending}}));
    let result: Load<T>;
    try {
      result = {value: await pending};
    } catch (cause) {
      result = {error: String(cause)};
    }
    setEntries(current => current[key]?.pending === pending
      ? {...current, [key]: {value: current[key].value, ...result}}
      : current);
  }
  return {entries, read, clear: () => setEntries({})};
}

interface ActionState {
  pending?: PluginAction;
  planning?: boolean;
  preview?: PluginPreview;
  outcome?: PluginOutcome;
  running?: boolean;
  error?: string;
  notice?: string;
}

function PluginDetailsView({harness, row, details, onAction, busy}: {
  harness: PluginHarness; row: PluginRow; details: Load<PluginDetails> | undefined;
  onAction: (harness: PluginHarness, row: PluginRow, capability: Capability) => void; busy: boolean;
}) {
  const found = details?.value ?? row.details;
  return <Stack className="tools-plugin-details" style={{display: 'grid'}}>
    <dl>
      <dt>Plugin</dt><dd>{row.name}{harness !== 'opencode' && ` · ${row.id}`}</dd>
      <dt>Publisher</dt><dd>{row.publisher ?? 'unknown'}</dd>
      <dt>Description</dt><dd>{row.description ?? 'no description'}</dd>
      <dt>Catalog</dt><dd>{row.catalog ?? 'none'}</dd>
      <dt>Source</dt><dd>{row.source ?? 'unknown'}</dd>
      <dt>Version</dt><dd>{row.version ?? 'unknown'}</dd>
      <dt>Scope</dt><dd>{row.scope ?? 'default'}</dd>
      <dt>State</dt><dd>{installedLabel(row)}</dd>
      <dt>Homepage</dt><dd>{row.homepage ?? 'none'}</dd>
      {found?.facts.map(([key, value]) => <Fragment key={key}><dt>{key}</dt><dd>{value}</dd></Fragment>)}
    </dl>
    {details?.error && <Alert>{details.error}</Alert>}
    {!found && !details?.error && <Note>Reading details…</Note>}
    {found?.componentsError && <Alert>{found.componentsError}</Alert>}
    {found?.components?.length === 0 && <Note>No components found</Note>}
    {found?.components && found.components.length > 0 && <ul className="tools-details">
      {COMPONENT_KINDS.map(([kind, label]) => {
        const names = found.components?.filter(component => component.kind === kind).map(component => component.name) ?? [];
        return names.length === 0 ? null : <li key={kind}><Text as="span" type="inherit" color="inherit">{label}</Text><Text as="span" type="inherit" color="inherit">{names.join(', ')}</Text></li>;
      })}
    </ul>}
    {found?.warnings.map(warning => <Text key={warning} type="supporting" className={toneClass('warn')}>{warning}</Text>)}
    <Stack direction="horizontal" className="tools-actions">{row.capabilities.map(capability => capability.mode === 'native'
      ? <Button key={capability.kind} size="sm" variant="secondary" label={capability.label} isDisabled={busy}
        onClick={() => onAction(harness, row, capability)} />
      : <Text key={capability.kind} type="supporting" className={toneClass(capability.mode === 'unavailable' ? 'muted' : 'warn')}>
        {capability.mode === 'unavailable' ? `${capability.label} unavailable: ${capability.text}` : `${capability.label} in ${HARNESS_LABELS[harness]} (outside OMGUI): ${capability.text}`}
      </Text>)}</Stack>
  </Stack>;
}

function PluginActionCard({state, harnessLabel, hasProject, onConfirm, onCancel, onDone, onScope, onSource, onPreview, onCloseError}: {
  state: ActionState; harnessLabel: (id: PluginHarness) => string;
  onConfirm: (id: number) => void; onCancel: () => void; onDone: () => void;
  hasProject: boolean; onScope: (scope: 'project' | 'user') => void; onSource: (source: string) => void;
  onPreview: () => void; onCloseError: () => void;
}) {
  if (state.outcome) {
    const outcome = state.outcome;
    return <Card title={outcome.ok ? 'Plugin action finished' : 'Plugin action failed'}>
      <Text className={toneClass(outcome.ok ? 'ok' : 'danger')}>{outcome.summary}</Text>
      {outcome.code !== null && <Text type="supporting" color="secondary">Exit {outcome.code}</Text>}
      {outcome.stderr && <pre className="tools-code">{outcome.stderr}</pre>}
      {outcome.ok && outcome.reload && <Text type="supporting" className={toneClass('ok')}>Next step: {outcome.reload}</Text>}
      <Stack direction="horizontal" className="tools-actions"><Button size="sm" variant="secondary" label="Done" onClick={onDone} /></Stack>
    </Card>;
  }
  if (state.running) return <Card title="Running plugin action"><Text type="supporting" color="secondary">Applying the confirmed change…</Text></Card>;
  if (state.planning) return <Card title="Planning plugin action"><Text type="supporting" color="secondary">Reading the current plugin configuration…</Text></Card>;
  if (state.pending) {
    const action = state.pending;
    const openCode = action.harness === 'opencode';
    const update = action.kind === 'update';
    return <Card title={openCode ? `${ACTION_LABELS[action.kind]} OpenCode plugin` : `Install ${action.target}`}>
      {openCode && <TextInput label={update ? 'Replacement source' : 'Exact plugin source'} size="sm"
        description={update ? 'Enter a new version of the same npm package or an updated local plugin source.' : 'Use an npm package name, an exact version like name@1.2.3, or an absolute path to a trusted local plugin.'}
        value={action.target} autoComplete="off" hasAutoFocus onChange={onSource} />}
      {update ? <Note>Update at {action.scope === 'project' ? 'project' : 'user'} scope.</Note> : <>
        <Text type="supporting" color="secondary">{harnessLabel(action.harness)} · pick where Install goes</Text>
        <Stack direction="horizontal" className="tools-actions">
          <Button size="sm" variant={action.scope === 'project' ? 'primary' : 'secondary'} label="Project (this workspace)"
            isDisabled={!hasProject} onClick={() => onScope('project')} />
          <Button size="sm" variant={action.scope === 'user' ? 'primary' : 'secondary'} label="User (every project)" onClick={() => onScope('user')} />
        </Stack>
        {!hasProject && <Note>Choose a project above to use project scope.</Note>}
      </>}
      {action.harness === 'claude' && action.scope === 'project'
        && <Note>Claude Code records project plugins in .claude/settings.json, which is usually committed.</Note>}
      <Stack direction="horizontal" className="tools-actions">
        <Button size="sm" variant="primary" label="Preview" isDisabled={action.scope === null || !action.target.trim()} onClick={onPreview} />
        <Button size="sm" variant="ghost" label="Cancel" onClick={onCancel} />
      </Stack>
    </Card>;
  }
  if (state.preview) {
    const preview = state.preview;
    return <Card title={`Preview · ${harnessLabel(preview.harness)}`}>
      <Text type="supporting" color="secondary">{ACTION_LABELS[preview.kind]}</Text>
      <dl className="tools-preview">
        <dt>{preview.operation === 'config' ? 'Config change' : 'Command'}</dt><dd className="tools-mono">{preview.command}</dd>
        <dt>Workspace</dt><dd className="tools-mono">{preview.cwd}</dd>
      </dl>
      {preview.effects.map(effect => <Text key={effect} type="supporting" color="secondary">{effect}</Text>)}
      {preview.warnings.map(warning => <Text key={warning} type="supporting" className={toneClass('warn')}>{warning}</Text>)}
      {preview.reload && <Note>After the change: {preview.reload}</Note>}
      <Stack direction="horizontal" className="tools-actions">
        <Button size="sm" variant="primary" label="Confirm" onClick={() => onConfirm(preview.id)} />
        <Button size="sm" variant="ghost" label="Cancel" onClick={onCancel} />
      </Stack>
    </Card>;
  }
  if (state.error) return <Card title="Plugin action">
    <Alert>{state.error}</Alert>
    <Stack direction="horizontal" className="tools-actions"><Button size="sm" variant="ghost" label="Dismiss" onClick={onCloseError} /></Stack>
  </Card>;
  if (state.notice) return <Card title="Plugin action"><p role="status">{state.notice}</p></Card>;
  return null;
}

function PluginsSection({project, query}: {project: string; query: string}) {
  const installed = usePluginReads<PluginListing>();
  const catalogs = usePluginReads<PluginListing>();
  const details = usePluginReads<PluginDetails>();
  const requested = useRef(new Set<PluginHarness>());
  const [filters, setFilters] = useState<PluginFilters>(NO_FILTERS);
  const [shownCatalogs, setShownCatalogs] = useState<Record<string, number>>({});
  const [openDetail, setOpenDetail] = useState<string | null>(null);
  const [action, setAction] = useState<ActionState>({});
  const [marketplace, setMarketplace] = useState<{harness: PluginHarness; source: string} | null>(null);

  const generation = useRef(0);
  const activePreview = useRef<number | undefined>(undefined);
  const actionBusy = Boolean(marketplace || action.pending || action.preview || action.planning || action.running);

  function loadCatalogs(id: PluginHarness) {
    requested.current.add(id);
    void catalogs.read(id, window.omgui.toolsPlugins(id, project, true));
  }

  function refreshPlugins(harnesses: readonly PluginHarness[]) {
    details.clear();
    setOpenDetail(null);
    for (const id of harnesses) {
      void installed.read(id, window.omgui.toolsPlugins(id, project, false));
      if (requested.current.has(id)) loadCatalogs(id);
    }
  }

  useEffect(() => {
    // Showing the tile again must not start a remote catalog download.
    requested.current.clear();
    catalogs.clear();
    refreshPlugins(PLUGIN_HARNESSES);
    setAction({});
    return () => {
      generation.current++;
      if (activePreview.current !== undefined) {
        void window.omgui.toolsPluginCancel(activePreview.current).catch(() => {});
        activePreview.current = undefined;
      }
    };
  }, [project]);

  function label(id: PluginHarness) {
    return installed.entries[id]?.value?.label ?? catalogs.entries[id]?.value?.label ?? HARNESS_LABELS[id] ?? id;
  }

  function pluginRow(harness: PluginHarness, row: PluginRow, loading: boolean) {
    const key = detailKey(harness, row);
    const expanded = openDetail === key;
    const found = details.entries[key];
    function toggle() {
      setOpenDetail(expanded ? null : key);
      if (!expanded && !row.details && !found) {
        void details.read(key, window.omgui.toolsPluginDetails(harness, project, row.id, row.scope));
      }
    }
    return <li key={key} className="tools-plugin">
      <button type="button" className="tools-plugin-row" aria-expanded={expanded} onClick={toggle}>
        <strong>{row.name}</strong>
        {harness !== 'opencode' && <code>{row.id}</code>}
        <Text as="span" type="inherit" color="inherit" className="tools-row-copy">{pluginFacts(row)}</Text>
        <Text as="span" type="inherit" color="inherit" aria-hidden="true">{expanded ? '▴' : '▾'}</Text>
      </button>
      {expanded && <PluginDetailsView harness={harness} row={row} details={found} onAction={act} busy={actionBusy || loading} />}
    </li>;
  }

  async function preview(planned: PluginAction) {
    const current = generation.current;
    setAction({planning: true});
    try {
      const next = await window.omgui.toolsPluginPreview(project, planned);
      if (generation.current !== current) {
        void window.omgui.toolsPluginCancel(next.id).catch(() => {});
        return;
      }
      activePreview.current = next.id;
      setAction({preview: next});
    } catch (cause) {
      if (generation.current !== current) return;
      setAction({error: String(cause)});
    }
  }

  function act(harness: PluginHarness, row: PluginRow, capability: Capability) {
    const planned = actionFor(harness, row, capability.kind);
    if (harness === 'opencode' && capability.kind === 'update') {
      setAction({pending: {...planned, previous: row.id, target: ''}});
      return;
    }
    if (choosesScope(capability, planned)) {
      setAction({pending: planned});
      return;
    }
    void preview(planned);
  }

  async function confirm(id: number) {
    const current = generation.current;
    setAction(current => ({...current, running: true, error: undefined, notice: undefined}));
    try {
      const outcome = await window.omgui.toolsPluginRun(id);
      if (generation.current !== current) return;
      activePreview.current = undefined;
      if (!outcome) {
        setAction({notice: 'The plugin action was cancelled.'});
        return;
      }
      setAction({outcome});
      refreshPlugins([outcome.harness]);
    } catch (cause) {
      if (generation.current !== current) return;
      activePreview.current = undefined;
      void window.omgui.toolsPluginCancel(id).catch(() => {});
      setAction({error: String(cause)});
    }
  }

  async function cancel() {
    const id = activePreview.current;
    activePreview.current = undefined;
    setAction({});
    if (id === undefined) return;
    await window.omgui.toolsPluginCancel(id).catch(() => {});
  }

  const catalogNames = useMemo(() => {
    const names = new Set<string>();
    for (const id of PLUGIN_HARNESSES) {
      for (const listing of [installed.entries[id], catalogs.entries[id]]) {
        for (const row of listing?.value?.rows ?? []) if (row.catalog) names.add(row.catalog);
      }
    }
    return [...names].sort();
  }, [installed.entries, catalogs.entries]);

  const filterNarrowing = narrowing(filters, query);
  const results = useMemo(() => PLUGIN_HARNESSES
    .filter(id => !filters.harness || filters.harness === id)
    .map(id => ({
      id,
      ...shownPlugins(id, installed.entries[id]?.value?.rows ?? [], catalogs.entries[id]?.value?.rows ?? [], filters, query, details.entries),
    })), [installed.entries, catalogs.entries, details.entries, filters, query]);
  const uninspected = results.reduce((sum, result) => sum + result.uninspected, 0);
  const catalogsMissing = filterNarrowing ? results
    .filter(({id}) => id !== 'antigravity' && id !== 'opencode' && !catalogs.entries[id]?.value && !catalogs.entries[id]?.pending)
    .map(({id}) => HARNESS_LABELS[id]) : [];

  const capabilityRows = (id: PluginHarness, capabilities: Capability[]): ReactNode => {
    return capabilities.map(capability => {
      if (capability.mode === 'native' && capability.kind === 'addMarketplace' && id === 'omp') {
        return <Button key={capability.kind} size="sm" variant="secondary" label="Add marketplace"
          isDisabled={actionBusy} onClick={() => setMarketplace({harness: id, source: ''})} />;
      }
      if (capability.mode === 'native' && capability.kind === 'install' && id === 'opencode') {
        return <Button key={capability.kind} size="sm" variant="secondary" label="Install by exact source"
          isDisabled={actionBusy || Boolean(installed.entries[id]?.pending)}
          onClick={() => setAction({pending: {harness: id, kind: 'install', scope: null, target: ''}})} />;
      }
      if (capability.mode === 'native') {
        return <Text key={capability.kind} type="supporting" className={toneClass('muted')}>{capability.label}</Text>;
      }
      return <Text key={capability.kind} type="supporting" className={toneClass(capability.mode === 'unavailable' ? 'muted' : 'warn')}>
        {capability.mode === 'unavailable' ? `${capability.label} unavailable: ${capability.text}` : `${capability.label} in ${HARNESS_LABELS[id]} (outside OMGUI): ${capability.text}`}
      </Text>;
    });
  };

  const cards = results.map(({id, rows, groups}) => {
    const local = installed.entries[id];
    const available = catalogs.entries[id];
    const listing = local?.value;
    const catalog = available?.value;
    return <Card key={id} title={label(id)} count={listing?.rows.length}>
      {listing?.cwd && <Text type="supporting" color="secondary" className="tools-mono">{listing.cwd}</Text>}
      {local?.pending && !listing && <Note>Reading plugins…</Note>}
      {local?.error && <Alert>{local.error}</Alert>}
      {listing && <>
        <Heading level={4}>{id === 'opencode' ? 'Configured' : 'Installed'}</Heading>
        {!local.pending && listing.rows.length === 0 && listing.notices.length === 0
          && <Note>{id === 'opencode' ? 'No plugins configured' : 'No plugins installed'}</Note>}
        <ul className="tools-list">{rows.map(row => pluginRow(id, row, Boolean(local.pending)))}</ul>
        {listing.notices.map(note => <Note key={note}>{note}</Note>)}
      </>}
      {id === 'antigravity' ? <>
        <Heading level={4}>Available</Heading>
        <Note>Browse Google&apos;s and partners&apos; catalogs on the official Marketplace.</Note>
        <Stack direction="horizontal" className="tools-actions">
          <Button size="sm" variant="secondary" label="Open official Marketplace" onClick={() => void window.omgui.toolsOpenAgyMarketplace()} />
          <Button size="sm" variant="secondary" label="Install by catalog ID" isDisabled={actionBusy}
            onClick={() => setMarketplace({harness: id, source: ''})} />
        </Stack>
      </> : id === 'opencode' ? <>
        <Heading level={4}>Available</Heading>
        <Note>OpenCode does not provide a browsable catalog here. Use an exact source you trust.</Note>
      </> : <>
        <Heading level={4}>Available</Heading>
        {available?.pending && <Note>Reading catalogs…</Note>}
        {available?.error && <Alert>{available.error}</Alert>}
        {!catalog && !available?.pending && <>
          <Note>Catalogs load on request.</Note>
          <Button size="sm" variant="secondary" label="Show catalogs" onClick={() => loadCatalogs(id)} />
        </>}
        {groups.map(group => {
          const key = `${id}:${group.name}`;
          const matched = group.rows.length;
          const open = filterNarrowing || shownCatalogs[key] !== undefined;
          const limit = shownCatalogs[key] ?? CATALOG_PAGE;
          return <Stack key={group.name} className="tools-catalog" style={{display: 'grid'}}>
            <Button size="sm" variant="ghost" label={`${open ? '▾' : '▸'} ${group.name} · ${matched} ${matched === 1 ? 'plugin' : 'plugins'}`}
              onClick={() => setShownCatalogs(current => {
                const next = {...current};
                if (open) delete next[key]; else next[key] = CATALOG_PAGE;
                return next;
              })} />
            {open && <>
              <ul className="tools-list">
                {(matched > limit ? group.rows.slice(0, limit) : group.rows).map(row => pluginRow(id, row, Boolean(available?.pending)))}
              </ul>
              {matched > limit && <Button size="sm" variant="ghost" label={`Show ${Math.min(CATALOG_PAGE, matched - limit)} more (${matched - limit} left)`}
                onClick={() => setShownCatalogs(current => ({...current, [key]: limit + CATALOG_PAGE}))} />}
            </>}
          </Stack>;
        })}
        {catalog && catalog.rows.length === 0 && catalog.notices.length === 0 && <Note>No plugins available</Note>}
        {catalog?.notices.map(note => <Note key={note}>{note}</Note>)}
      </>}
      <Stack direction="horizontal" className="tools-actions">{capabilityRows(id, listing?.capabilities ?? catalog?.capabilities ?? [])}</Stack>
      {marketplace?.harness === id && <form className="tools-form" onSubmit={event => {
        event.preventDefault();
        const source = marketplace.source.trim();
        if (!source) return;
        void preview({harness: id, kind: id === 'antigravity' ? 'install' : 'addMarketplace', target: source, scope: id === 'antigravity' ? 'user' : null});
        setMarketplace(null);
      }}>
        <label>{id === 'antigravity' ? 'Install by catalog ID' : 'Add marketplace'}
          <input autoFocus value={marketplace.source} maxLength={1024} autoComplete="off"
            placeholder={id === 'antigravity' ? 'name@antigravity-plugins-official' : 'owner/repo, git URL, .json URL or local path'}
            onChange={event => setMarketplace({harness: id, source: event.currentTarget.value})} />
        </label>
        {id === 'antigravity' && <Note>Use the exact ID from Copy CLI, without the command.</Note>}
        {id === 'omp' && <Note>omp has no central plugin store. Add a marketplace you trust to browse its plugins.</Note>}
        <Stack direction="horizontal" className="tools-actions">
          <Button type="submit" size="sm" variant="primary" label="Preview" isDisabled={!marketplace.source.trim()} />
          <Button type="button" size="sm" variant="ghost" label="Cancel" onClick={() => setMarketplace(null)} />
        </Stack>
      </form>}
      {catalog?.notices.includes(NO_OMP_MARKETPLACES) && id === 'omp'
        && <Note>omp has no central plugin store. Add a marketplace you trust to browse its plugins.</Note>}
    </Card>;
  });

  function changeFilter<K extends keyof PluginFilters>(key: K, value: PluginFilters[K]) {
    setFilters(current => ({...current, [key]: value}));
  }

  const allHarnesses = [{value: '', label: 'All harnesses'}, ...PLUGIN_HARNESSES.map(id => ({value: id, label: HARNESS_LABELS[id]}))];
  const states: {value: StateFilter; label: string}[] = [
    {value: 'any', label: 'Any'}, {value: 'installed', label: 'Installed'}, {value: 'configured', label: 'Configured'},
    {value: 'missing', label: 'Not installed'},
  ];
  return <>
    <Stack direction="horizontal" className="tools-toolbar">
      <Button size="sm" variant="secondary" label="Refresh plugins" isDisabled={actionBusy} onClick={() => refreshPlugins(PLUGIN_HARNESSES)} />
      <label>Harness
        <select value={filters.harness ?? ''} onChange={event => changeFilter('harness', (event.currentTarget.value || null) as PluginHarness | null)}>
          {allHarnesses.map(choice => <option key={choice.value} value={choice.value}>{choice.label}</option>)}
        </select>
      </label>
      <label>State
        <select value={filters.state} onChange={event => changeFilter('state', event.currentTarget.value as StateFilter)}>
          {states.map(choice => <option key={choice.value} value={choice.value}>{choice.label}</option>)}
        </select>
      </label>
      <label>Catalog
        <select value={filters.catalog ?? ''} onChange={event => changeFilter('catalog', event.currentTarget.value || null)}>
          <option value="">All catalogs</option>
          {catalogNames.map(name => <option key={name} value={name}>{name}</option>)}
        </select>
      </label>
      <label>Component
        <select value={filters.component ?? ''} onChange={event => changeFilter('component', event.currentTarget.value || null)}>
          <option value="">Any component</option>
          {COMPONENT_KINDS.map(([kind, name]) => <option key={kind} value={kind}>{name}</option>)}
        </select>
      </label>
    </Stack>
    {catalogsMissing.length > 0 && <Note>Catalogs not loaded: {catalogsMissing.join(', ')}</Note>}
    {uninspected > 0 && <Note>{uninspected} plugins not inspected</Note>}
    <PluginActionCard state={action} harnessLabel={label} hasProject={Boolean(project)} onConfirm={id => void confirm(id)} onCancel={() => void cancel()}
      onDone={() => setAction({})} onScope={scope => setAction(current => ({pending: current.pending && {...current.pending, scope}}))}
      onSource={target => setAction(current => ({pending: current.pending && {...current.pending, target: target.slice(0, 1024)}}))}
      onPreview={() => {
        if (action.pending) void preview(action.pending);
      }} onCloseError={() => setAction({})} />
    <Stack className="tools-grid" style={{display: 'grid'}}>{cards}</Stack>
  </>;
}

export function ToolsPanel({detached = false}: {detached?: boolean}) {
  const [project, setProject] = useState('');
  const [harness, setHarness] = useState<PluginHarness>('omp');
  const [section, setSection] = useState<ToolsSection>('builtin');
  const [query, setQuery] = useState('');
  const [snapshot, setSnapshot] = useState<Load<ToolsSnapshot>>({});
  const [prompts, setPrompts] = useState<HostPrompt[]>([]);
  const {busy, error, change} = useToolChange();
  const request = useRef(0);

  const load = useCallback(async (quiet: boolean, batch?: RefreshBatch) => {
    const current = ++request.current;
    try {
      const key = `${harness}:${project}`;
      let read = batch?.get(key);
      if (!read) {
        read = Promise.all([window.omgui.toolsSnapshot(project, harness), window.omgui.toolsHostPrompts()]);
        batch?.set(key, read);
      }
      const [next, waiting] = await read;
      if (current === request.current) {
        setSnapshot({value: next});
        setPrompts(waiting);
      }
    } catch (cause) {
      if (current !== request.current) return;
      if (quiet) setSnapshot(current => current.value ? current : {error: String(cause)});
      else setSnapshot({error: String(cause)});
    }
  }, [project, harness]);

  useEffect(() => {
    setSnapshot({});
  }, [load]);

  // The workbench restarts this effect each time it shows the tile; it polls while the tab or detached window is visible.
  useEffect(() => {
    const refresh = (batch: RefreshBatch) => load(true, batch);
    toolsViews.add(refresh);
    const stop = watchTools(load);
    return () => {
      stop();
      toolsViews.delete(refresh);
      request.current++;
    };
  }, [detached, load]);

  function toggle(tools: ToolId[], enabled: boolean) {
    void change(() => window.omgui.toolsSetEnabled(project, tools, enabled));
  }

  if (!snapshot.value) return <>
    <Heading level={2}>Tools &amp; MCP</Heading>
    <Text type="supporting">Built in tools, MCP servers and remote hosts the harness may call. Credentials and command arguments aren&apos;t shown here.</Text>
    {snapshot.error ? <Alert>{snapshot.error}</Alert> : <p role="status">Loading…</p>}
    {snapshot.error && <Button size="sm" label="Retry" onClick={() => void load(false)} />}
    {prompts.length > 0 && <HostPrompts prompts={prompts} busy={busy} />}
  </>;

  const value = snapshot.value;
  const projectChoices = [...new Set(value.projects)];
  return <Stack className="tools-panel" style={{display: 'grid'}}>
    <Heading level={2}>Tools &amp; MCP</Heading>
    <Text type="supporting">Built in tools, MCP servers, plugins and remote hosts the harness may call. Credentials and command arguments aren&apos;t shown here.</Text>
    <SegmentedControl value={section} onChange={next => setSection(next as ToolsSection)} label="Tools sections" size="sm">
      {SECTIONS.map(([id, name]) => <SegmentedControlItem key={id} value={id} label={name} />)}
    </SegmentedControl>
    <Stack direction="horizontal" className="tools-toolbar">
      <input aria-label="Filter tools, plugins, servers and hosts" className="tools-search" value={query} maxLength={256}
        placeholder="Filter tools, plugins, servers and hosts" onChange={event => setQuery(event.currentTarget.value)} />
      {(section === 'builtin' || section === 'servers' || section === 'plugins') && <label>Project
        <select value={project} onChange={event => setProject(event.currentTarget.value)}>
          <option value="">No project</option>
          {projectChoices.map(name => <option key={name} value={name}>{name}</option>)}
        </select>
      </label>}
      {section === 'builtin' && <label>Harness
        <select value={harness} onChange={event => setHarness(event.currentTarget.value as PluginHarness)}>
          {PLUGIN_HARNESSES.map(id => <option key={id} value={id}>{HARNESS_LABELS[id]}</option>)}
        </select>
      </label>}
      {section !== 'plugins' && <Button size="sm" variant="ghost" label="Refresh" isDisabled={busy} onClick={() => void load(false)} />}
    </Stack>
    {snapshot.error && <Alert>{snapshot.error}</Alert>}
    {error && <Alert>{error}</Alert>}
    {prompts.length > 0 && <HostPrompts prompts={prompts} busy={busy} />}
    {section === 'builtin' && <BuiltinSection groups={value.groups} query={query} detached={detached}
      onToggle={toggle} busy={busy} />}
    {section === 'servers' && <ServersSection servers={value.servers} serversError={value.serversError} project={project} query={query}
      busy={busy} onToggle={toggle} onAction={(name, action) => void change(() => window.omgui.toolsServerAction(name, action))} />}
    {section === 'plugins' && <PluginsSection key={project} project={project} query={query} />}
    {section === 'hosts' && <HostsSection hosts={value.hosts} query={query} busy={busy} />}
    {section === 'peers' && <PeersSection snapshot={value} query={query} />}
  </Stack>;
}
