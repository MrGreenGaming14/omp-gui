import {useEffect, useMemo, useRef, useState} from 'react';
import {Badge} from '@astryxdesign/core/Badge';
import {Button} from '@astryxdesign/core/Button';
import {Card} from '@astryxdesign/core/Card';
import {CheckboxInput} from '@astryxdesign/core/CheckboxInput';
import {HStack, VStack} from '@astryxdesign/core/Layout';
import {Selector} from '@astryxdesign/core/Selector';
import {Text} from '@astryxdesign/core/Text';
import {TextArea} from '@astryxdesign/core/TextArea';
import {TextInput} from '@astryxdesign/core/TextInput';
import type {Transcript} from '../shared/api';
import {
  PEERS_REFRESH_MS, PERMISSIONS, REMOTE_SESSION_REFRESH_MS,
  type FolderEntry, type GrantRow, type PeerRow, type PeersScreen, type PeersSnapshot, type Permission,
  type ResourceRow, type RemoteSessionRow, type SharedFolderRow, type StatusLine,
} from '../shared/peers';
import {DecisionCards} from './DecisionCard';
import {MessageContent} from './ConversationContent';
import {isLatestNotice} from './transcriptModel';
import {remoteFeed} from './remoteFeed';
import {errorMessage} from './sessionActivityModel';
import {
  arrangeContacts, chosenFolderResource, emptyGrantForm, formatBytes, folderCrumbs, grantRequest, joinFolderPath,
  keyProblem, PEER_SORTS, scanNotice, selectResource, type GrantForm, type PeerSort,
} from './peersModel';

const peersFeed = remoteFeed(() => window.omgui.peersSnapshot(), PEERS_REFRESH_MS);
type PeerResult = PeersSnapshot | {found: number; snapshot: PeersSnapshot} | void;
type PeerAction = (work: () => Promise<PeerResult>, success?: string) => Promise<boolean>;

function Section({title, children}: {title: string; children: React.ReactNode}) {
  return <VStack gap={2} as="section" aria-label={title}>
    <Text as="h3">{title}</Text>
    {children}
  </VStack>;
}

function Line({line}: {line: StatusLine}) {
  return <Text type="supporting" color={line.tone === 'danger' || line.tone === 'ok' ? undefined : 'secondary'}
    style={{color: line.tone === 'danger' ? 'var(--color-error)' : line.tone === 'ok' ? 'var(--color-success)' : undefined}}>{line.text}</Text>;
}

function Confirm({text, confirmLabel, onConfirm, onCancel}: {text: string; confirmLabel: string; onConfirm: () => void; onCancel: () => void}) {
  return <VStack gap={2}>
    <Text role="alert">{text}</Text>
    <HStack gap={2} wrap="wrap">
      <Button label={confirmLabel} variant="destructive" size="sm" onClick={onConfirm} />
      <Button label="Cancel" variant="ghost" size="sm" onClick={onCancel} />
    </HStack>
  </VStack>;
}

export function PeersTile({screen, onSessionForked}: {screen: boolean; onSessionForked?: (session: string) => void}) {
  const [snapshot, setSnapshot] = useState<PeersSnapshot>();
  const [readError, setReadError] = useState<string>();
  const [actionError, setActionError] = useState<{id?: string; message: string}>();
  const [notice, setNotice] = useState<string>();
  const [pending, setPending] = useState(0);
  const busy = pending > 0;
  const id = screen && snapshot && snapshot.screen.kind !== 'panel' ? snapshot.screen.id : undefined;
  const error = actionError && actionError.id === id ? actionError.message : readError;
  const [filter, setFilter] = useState('');
  const [sort, setSort] = useState<PeerSort>('name');
  const [addKey, setAddKey] = useState('');
  const [addAddress, setAddAddress] = useState('');
  const [selectedPeer, setSelectedPeer] = useState<string>();
  const [renaming, setRenaming] = useState<{key: string; name: string}>();
  const [confirm, setConfirm] = useState<{kind: 'remove'; peer: PeerRow} | {kind: 'revoke'; grant: GrantRow} | {kind: 'ssh'}>();
  const [folderPicked, setFolderPicked] = useState<{token: string; folder: string}>();
  const [form, setForm] = useState<GrantForm>(emptyGrantForm);
  const [resourceFilter, setResourceFilter] = useState('');
  const [tailscaleHostname, setTailscaleHostname] = useState('');
  const [tailscaleSsh, setTailscaleSsh] = useState(false);
  const [authKey, setAuthKey] = useState('');
  const [showAuthKey, setShowAuthKey] = useState(false);
  useEffect(() => peersFeed.subscribe(setSnapshot, setReadError), []);

  const run: PeerAction = async (work, success) => {
    const started = peersFeed.version;
    setPending(count => count + 1);
    setActionError(undefined);
    setNotice(undefined);
    try {
      const result = await work();
      // Screen and grant actions change the snapshot too; don't wait for the poll.
      if (result && 'found' in result) {
        peersFeed.commit(started, result.snapshot);
        setNotice(scanNotice(result.found));
      } else {
        if (result) peersFeed.commit(started, result);
        else void peersFeed.refresh();
        setNotice(success);
      }
      return true;
    } catch (cause) {
      setActionError({id, message: errorMessage(cause)});
      return false;
    } finally {
      setPending(count => count - 1);
    }
  };

  const node = snapshot?.node;
  // A poll must not overwrite a hostname or SSH draft the user is still editing.
  const tailscaleSynced = useRef<{hostname: string; sshRouting: boolean}>(undefined);
  useEffect(() => {
    const value = snapshot?.tailscale;
    if (!value) return;
    if (tailscaleSynced.current?.hostname === value.hostname && tailscaleSynced.current.sshRouting === value.sshRouting) return;
    tailscaleSynced.current = {hostname: value.hostname, sshRouting: value.sshRouting};
    setTailscaleHostname(value.hostname);
    setTailscaleSsh(value.sshRouting);
  }, [snapshot?.tailscale.hostname, snapshot?.tailscale.sshRouting]);

  const peers = useMemo(() => {
    const rows = snapshot?.peers ?? [];
    return arrangeContacts(rows.map(row => ({
      ...row, seenMs: row.lastSeenMs,
    })), filter, sort);
  }, [snapshot?.peers, filter, sort]);
  const nearby = useMemo(() => {
    const term = filter.trim().toLowerCase();
    const rows = snapshot?.nearby ?? [];
    return term ? rows.filter(row => [row.name, row.key, row.source].some(field => field.toLowerCase().includes(term))) : [...rows];
  }, [snapshot?.nearby, filter]);

  useEffect(() => {
    if (selectedPeer && !snapshot?.peers.some(peer => peer.key === selectedPeer)) {
      setSelectedPeer(undefined);
      setForm(emptyGrantForm);
    }
  }, [selectedPeer, snapshot?.peers]);

  const ownKeyProblem = keyProblem(addKey, node?.running ? node.key : undefined);
  const addValid = Boolean(addKey.trim()) && ownKeyProblem === null;

  const resources = useMemo(() => {
    const rows: ResourceRow[] = [...(snapshot?.resources ?? [])];
    if (folderPicked) rows.unshift(chosenFolderResource(folderPicked.token, folderPicked.folder));
    return rows;
  }, [snapshot?.resources, folderPicked]);
  const pickedResource = resources.find(resource => resource.key === form.resource);
  const request = grantRequest(form, selectedPeer ?? null, pickedResource);
  const selected = snapshot?.peers.find(peer => peer.key === selectedPeer);
  const selectedGrants = (snapshot?.grants ?? []).filter(grant => grant.peer === selectedPeer);
  const received = (snapshot?.grants ?? []).filter(grant => grant.direction === 'received');
  const resourceTerm = resourceFilter.trim().toLowerCase();
  const shownResources = resourceTerm
    ? resources.filter(resource => resource.label.toLowerCase().includes(resourceTerm))
    : resources;

  const closeScreens = () => {
    setConfirm(undefined);
    setRenaming(undefined);
  };

  if (screen && snapshot && snapshot.screen.kind !== 'panel') {
    const current = snapshot.screen;
    // A different screen instance never inherits the previous screen's draft.
    return current.kind === 'folder'
      ? <FolderScreen key={current.id} screen={current} busy={busy} error={error} onRun={run} />
      : <RemoteScreen key={current.id} screen={current} busy={busy} error={error} onRun={run}
        fork={() => void run(async () => {
          const result = await window.omgui.peersForkRemoteSession(current.peer, current.session);
          onSessionForked?.(result.sessionId);
        }, 'Forked into a session on this node')} />;
  }

  return <VStack as="section" aria-label="Peers" width="100%" height="100%" minHeight={0} padding={3} gap={3} isScrollable style={{minWidth: 0}}>
    <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
      <Text as="h2">Peers</Text>
      <HStack gap={2} wrap="wrap">
        <Button label="Check peers now" size="sm" variant="secondary" isDisabled={busy} onClick={() => {
          void run(() => window.omgui.peersCheckPresence());
        }} />
        <Button label="Restart endpoint" size="sm" variant="ghost" isDisabled={busy} onClick={() => {
          void run(() => window.omgui.peersRestartNode(), 'Endpoint restarted');
        }} />
      </HStack>
    </HStack>
    {error && <Text role="alert" type="supporting" wordBreak="break-word" style={{color: 'var(--color-error)'}}>{error}</Text>}
    {notice && <Text role="status" type="supporting" style={{color: 'var(--color-success)'}}>{notice}</Text>}
    {!snapshot ? <Text color="secondary">Loading peers…</Text> : <>
      <Card>
        <VStack gap={2}>
          <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
            <Text weight="semibold">This node</Text>
            <HStack gap={2}>
              {node?.running && <Button label="Copy key" size="sm" variant="ghost" onClick={() => {
                void run(() => window.omgui.peersCopyKey(node.key), 'Key copied');
              }} />}
            </HStack>
          </HStack>
          {!node?.running
            ? <Text role="status" color="secondary">The peer node isn't running{node?.startError ? `: ${node.startError}` : ''}</Text>
            : <>
              <Text type="code">{node.name} · {node.key.slice(0, 12)}</Text>
              <Text type="supporting" color="secondary">Key: {node.keySource} · version {node.appVersion}</Text>
              <Line line={node.endpoint} />
              <Line line={node.lan} />
            </>}
          {node?.notice && <Text type="supporting" color="secondary">{node.notice}</Text>}
          <TailscaleForm snapshot={snapshot} busy={busy} hostname={tailscaleHostname} sshRouting={tailscaleSsh}
            authKey={authKey} showAuthKey={showAuthKey}
            onHostname={setTailscaleHostname} onSshRouting={setTailscaleSsh} onAuthKey={setAuthKey} onShowAuthKey={setShowAuthKey}
            run={run} />
        </VStack>
      </Card>

      <Section title="Peers">
        <HStack gap={2} wrap="wrap" vAlign="center">
          <TextInput label="Filter peers" isLabelHidden placeholder="Filter peers" width="100%" value={filter} onChange={setFilter} />
          <Selector label="Sort" isLabelHidden size="sm" value={sort}
            options={PEER_SORTS.map(entry => ({label: entry.label, value: entry.value}))}
            onChange={value => setSort((value ?? 'name') as PeerSort)} />
        </HStack>
        {peers.length === 0
          ? <Text color="secondary">{filter.trim() ? 'No peers match this filter.' : 'No peers yet. Add one by its public key.'}</Text>
          : peers.map(peer => <PeerCard key={peer.key} peer={peer} own={node?.running ? node.key : undefined} busy={busy}
            renaming={renaming} confirm={confirm}
            onCopy={() => void run(() => window.omgui.peersCopyKey(peer.key), 'Key copied')}
            onSelect={() => { setSelectedPeer(peer.key); setForm(emptyGrantForm); setResourceFilter(''); closeScreens(); }}
            onRename={() => setRenaming({key: peer.key, name: peer.name})}
            onRenameText={name => setRenaming(current => current ? {...current, name} : current)}
            onSaveRename={() => {
              if (!renaming) return;
              void run(() => window.omgui.peersRenamePeer(renaming.key, renaming.name), 'Peer renamed').then(ok => {
                if (ok) setRenaming(current => current === renaming ? undefined : current);
              });
            }}
            onCancelRename={() => setRenaming(undefined)}
            onRemove={() => setConfirm({kind: 'remove', peer})}
            onConfirmRemove={() => {
              void run(() => window.omgui.peersRemovePeer(peer.key), 'Peer removed').then(ok => {
                if (ok) setConfirm(current => current === confirm ? undefined : current);
              });
            }}
            onCancelConfirm={() => setConfirm(undefined)} />)}
      </Section>

      <Section title="Discovered nearby">
        {nearby.length === 0
          ? <Text color="secondary">{filter.trim() ? 'No nearby nodes match this filter.' : 'No other nodes seen on the LAN or tailnet yet.'}</Text>
          : nearby.map(row => <Card key={row.key} className="peer-card">
            <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
              <VStack gap={1}>
                <Text weight="semibold">{row.name}  {row.key.slice(0, 12)}</Text>
                <Text type="supporting" color="secondary">{row.source} · {row.lastSeen} · {row.appVersion || 'version unknown'} ({row.relation})</Text>
              </VStack>
              <HStack gap={2}>
                <Button label="Copy key" size="sm" variant="ghost" onClick={() => void run(() => window.omgui.peersCopyKey(row.key), 'Key copied')} />
                <Button label="Add" size="sm" variant="secondary" isDisabled={busy} onClick={() => void run(() => window.omgui.peersAddNearby(row.key), 'Peer added')} />
              </HStack>
            </HStack>
          </Card>)}
      </Section>

      <Section title="Add by public key">
        <VStack gap={2}>
          <TextInput label="Public key" value={addKey} onChange={setAddKey} placeholder="ed25519/…" width="100%" />
          <TextInput label="Address (optional)" value={addAddress} onChange={setAddAddress} placeholder="host:port" width="100%" />
          {ownKeyProblem && <Text type="supporting" role="alert" style={{color: 'var(--color-error)'}}>{ownKeyProblem}</Text>}
          <HStack gap={2} hAlign="end">
            <Button label="Add peer" size="sm" variant="primary" isDisabled={busy || !addValid} onClick={() => {
              void run(() => window.omgui.peersAddPeer(addKey, addAddress), 'Peer added').then(ok => {
                if (ok) {
                  setAddKey(current => current === addKey ? '' : current);
                  setAddAddress(current => current === addAddress ? '' : current);
                }
              });
            }} />
          </HStack>
        </VStack>
      </Section>

      <Section title="Shared with you">
        {(snapshot.remoteSessions.length === 0)
          ? <Text color="secondary">No peer has shared a session with this node.</Text>
          : snapshot.remoteSessions.map(row => <SharedSessionRow key={`${row.peer}:${row.id}`} row={row} busy={busy}
            onOpen={() => void run(() => window.omgui.peersOpenRemoteSession(row.peer, row.id))}
            onFork={() => void run(async () => {
              const result = await window.omgui.peersForkRemoteSession(row.peer, row.id);
              onSessionForked?.(result.sessionId);
            }, 'Forked into a session on this node')} />)}
      </Section>

      <Section title="Shared folders">
        {snapshot.sharedFolders.length === 0
          ? <Text color="secondary">No peer has shared a folder with this node.</Text>
          : snapshot.sharedFolders.map(folder => <SharedFolderRowView key={`${folder.peer}:${folder.path}`} row={folder}
            onBrowse={() => void run(() => window.omgui.peersOpenFolder(folder.peer, folder.path))} />)}
      </Section>

      <Section title={selected ? `Grants with ${selected.name}` : 'Grants'}>
        {!selected
          ? <Text color="secondary">Select a peer to manage grants.</Text>
          : <>
            {selectedGrants.length === 0
              ? <Text color="secondary">No grants with this peer yet.</Text>
              : selectedGrants.map(grant => <Card key={grant.id} className="peer-card">
                <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
                  <VStack gap={1}>
                    <Text>{grant.direction === 'given' ? 'Given' : 'Received'}: {grant.summary}</Text>
                    <Text type="supporting" color="secondary">{grant.reshare ? 're-share allowed' : 'no re-share'}{grant.ended ? ' · ended' : ''}</Text>
                  </VStack>
                  <HStack gap={2}>
                    {grant.direction === 'given' && <Button label="Renew" size="sm" variant="ghost" isDisabled={busy}
                      onClick={() => void run(() => window.omgui.peersRenewGrant(grant.id), 'Grant renewed')} />}
                    {grant.direction === 'given' && !grant.ended && <Button label="Revoke" size="sm" variant="destructive" isDisabled={busy}
                      onClick={() => setConfirm({kind: 'revoke', grant})} />}
                  </HStack>
                </HStack>
                {confirm?.kind === 'revoke' && confirm.grant.id === grant.id && <Confirm text="Revoke this grant?"
                  confirmLabel="Confirm revoke"
                  onConfirm={() => void run(() => window.omgui.peersRevokeGrant(grant.id), 'Grant revoked').then(ok => {
                    if (ok) setConfirm(current => current === confirm ? undefined : current);
                  })}
                  onCancel={() => setConfirm(undefined)} />}
              </Card>)}
            <Card>
              <VStack gap={2}>
                <Text weight="semibold">Create grant</Text>
                <TextInput label="Filter sessions, prompts, hosts" value={resourceFilter} onChange={setResourceFilter} width="100%" />
                <HStack gap={2} wrap="wrap" vAlign="end">
                  <Selector label="Resource" value={form.resource ?? undefined} width="100%"
                    options={shownResources.map(resource => ({label: resource.label, value: resource.key}))}
                    onChange={value => {
                      const resource = resources.find(entry => entry.key === value);
                      if (resource) { setForm(current => selectResource(current, resource)); setConfirm(undefined); }
                    }} hasSearch={resources.length > 8} />
                  <Button label="Choose folder…" size="sm" variant="ghost" isDisabled={busy} onClick={() => {
                    void run(async () => {
                      const picked = await window.omgui.peersChooseFolder();
                      if (picked) {
                        setFolderPicked(picked);
                        setForm(current => selectResource(current, chosenFolderResource(picked.token, picked.folder)));
                      }
                    });
                  }} />
                </HStack>
                {pickedResource?.prompt && <CheckboxInput label="Include every future session" size="sm" value={form.futureSessions}
                  onChange={futureSessions => setForm(current => ({...current, futureSessions}))} />}
                <Selector label="Permission" size="sm" value={form.permission}
                  options={PERMISSIONS.filter(permission => pickedResource?.permissions.includes(permission) ?? false)
                    .map(permission => ({label: permission, value: permission}))}
                  onChange={value => setForm(current => ({...current, permission: (value ?? 'view') as Permission}))} />
                {pickedResource?.ssh && <CheckboxInput label="Allow this peer to request SSH access through this node" size="sm"
                  value={form.sshConfirmed} onChange={sshConfirmed => setForm(current => ({...current, sshConfirmed}))} />}
                <HStack gap={2} wrap="wrap" vAlign="center">
                  <TextInput label="Lasts (hours)" size="sm" value={form.ttlHours} onChange={ttlHours => setForm(current => ({...current, ttlHours}))} />
                  <CheckboxInput label="Allow re-share" size="sm" value={form.reshare}
                    onChange={reshare => setForm(current => ({...current, reshare}))} />
                </HStack>
                <HStack hAlign="end">
                  <Button label="Create grant" size="sm" variant="primary" isDisabled={busy || !request} onClick={() => {
                    if (!request) return;
                    void run(() => window.omgui.peersIssueGrant(request), 'Grant created').then(ok => {
                      if (ok) {
                        setForm(current => current === form ? emptyGrantForm : current);
                        setConfirm(current => current === confirm ? undefined : current);
                      }
                    });
                  }} />
                </HStack>
              </VStack>
            </Card>
          </>}
      </Section>

      <Section title="Received grants">
        {received.length === 0
          ? <Text color="secondary">No peer has granted this node anything.</Text>
          : received.map(grant => <Text key={grant.id} type="supporting">From {grant.peerName}: {grant.summary}</Text>)}
      </Section>
    </>}
  </VStack>;
}

function PeerCard({peer, own, busy, renaming, confirm, onCopy, onSelect, onRename, onRenameText, onSaveRename, onCancelRename, onRemove, onConfirmRemove, onCancelConfirm}: {
  peer: PeerRow; own: string | undefined; busy: boolean;
  renaming: {key: string; name: string} | undefined;
  confirm: {kind: 'remove'; peer: PeerRow} | {kind: 'revoke'; grant: GrantRow} | {kind: 'ssh'} | undefined;
  onCopy: () => void; onSelect: () => void; onRename: () => void; onRenameText: (name: string) => void;
  onSaveRename: () => void; onCancelRename: () => void; onRemove: () => void; onConfirmRemove: () => void; onCancelConfirm: () => void;
}) {
  return <Card className="peer-card">
    <VStack gap={1}>
      <HStack gap={2} wrap="wrap" vAlign="center">
        <Text weight="semibold">{peer.name}  {peer.key.slice(0, 12)}</Text>
        <Badge label={peer.online ? 'online' : 'offline'} variant={peer.online ? 'success' : 'neutral'} />
        {peer.key === own && <Badge label="this node" variant="neutral" />}
      </HStack>
      <Text type="supporting" color="secondary">
        {peer.source} · last seen {peer.lastSeen} · {peer.appVersion || 'version unknown'} ({peer.relation}) · {peer.transport}
      </Text>
      <Text type="supporting" color="secondary">{peer.protocol}</Text>
      {!peer.hasAddress && <Text type="supporting" color="secondary">No saved address: this node can't connect to it until it connects here.</Text>}
      <HStack gap={2} wrap="wrap">
        <Button label="Copy full key" size="sm" variant="ghost" onClick={onCopy} />
        <Button label="Grants" size="sm" variant="ghost" onClick={onSelect} />
        <Button label="Rename" size="sm" variant="ghost" onClick={onRename} />
        <Button label="Remove" size="sm" variant="destructive" onClick={onRemove} />
      </HStack>
      {renaming?.key === peer.key && <HStack gap={2} wrap="wrap" vAlign="end">
        <TextInput label="Peer name" size="sm" value={renaming.name} onChange={onRenameText} onEnter={onSaveRename} />
        <Button label="Save" size="sm" variant="primary" isDisabled={busy || !renaming.name.trim()} onClick={onSaveRename} />
        <Button label="Cancel" size="sm" variant="ghost" onClick={onCancelRename} />
      </HStack>}
      {confirm?.kind === 'remove' && confirm.peer.key === peer.key && <Confirm text="Remove this peer?"
        confirmLabel="Confirm remove" onConfirm={onConfirmRemove} onCancel={onCancelConfirm} />}
    </VStack>
  </Card>;
}

function SharedSessionRow({row, busy, onOpen, onFork}: {row: RemoteSessionRow; busy: boolean; onOpen: () => void; onFork: () => void}) {
  return <Card className="peer-card">
    <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
      <VStack gap={1}>
        <HStack gap={2} vAlign="center">
          <Text weight="semibold">{row.title}</Text>
          <Badge label={row.online ? 'online' : 'offline'} variant={row.online ? 'success' : 'neutral'} />
        </HStack>
        <Text type="supporting" color="secondary">{row.peerName} · {row.harness} · {row.access}</Text>
      </VStack>
      <HStack gap={2}>
        <Button label={row.canDrive ? 'Open and drive' : 'Open'} size="sm" variant="secondary" isDisabled={busy || !row.online} onClick={onOpen} />
        {row.canFork && <Button label="Fork to this node" size="sm" variant="ghost" isDisabled={busy || !row.online} onClick={onFork} />}
      </HStack>
    </HStack>
  </Card>;
}

function SharedFolderRowView({row, onBrowse}: {row: SharedFolderRow; onBrowse: () => void}) {
  return <Card className="peer-card">
    <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
      <VStack gap={1}>
        <Text weight="semibold" wordBreak="break-all">{row.path}</Text>
        <Text type="supporting" color="secondary">{row.peerName} · {row.canWrite ? 'read, write' : 'read only'}</Text>
      </VStack>
      <Button label="Browse" size="sm" variant="secondary" isDisabled={!row.online} onClick={onBrowse} />
    </HStack>
  </Card>;
}

function FolderScreen({screen, busy, error, onRun}: {
  screen: Extract<PeersScreen, {kind: 'folder'}>; busy: boolean; error: string | undefined; onRun: PeerAction;
}) {
  const file = screen.file;
  const crumbs = folderCrumbs(screen.folder, screen.path);
  const access = screen.canWrite ? 'read, write' : 'read only';

  return <VStack as="section" aria-label={`Shared folder ${screen.folder}`} width="100%" height="100%" minHeight={0}
    padding={3} gap={2} isScrollable style={{minWidth: 0}}>
    <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
      <VStack gap={1}>
        <Text as="h2" wordBreak="break-all">{screen.folder}</Text>
        <Text type="supporting" color="secondary">Shared by {screen.peerName} · {access}</Text>
      </VStack>
      <HStack gap={2}>
        <Button label="Refresh" size="sm" variant="secondary" isDisabled={busy} onClick={() => void onRun(() => window.omgui.peersListFolder(screen.id, screen.path))} />
        <Button label="Close" size="sm" variant="ghost" isDisabled={busy} onClick={() => void onRun(() => window.omgui.peersCloseScreen(screen.id))} />
      </HStack>
    </HStack>
    {error && <Text role="alert" type="supporting" wordBreak="break-word" style={{color: 'var(--color-error)'}}>{error}</Text>}
    <HStack gap={1} wrap="wrap" vAlign="center">
      {crumbs.map(([label, path], index) => <HStack key={`${path || 'root'}:${index}`} gap={1} vAlign="center">
        {index > 0 && <Text type="supporting" color="secondary">/</Text>}
        <Button label={label} size="sm" variant={index === crumbs.length - 1 ? 'secondary' : 'ghost'}
          isDisabled={busy} onClick={() => void onRun(() => window.omgui.peersListFolder(screen.id, path))} />
      </HStack>)}
    </HStack>
    {screen.entries.length === 0
      ? <Text color="secondary">This folder is empty.</Text>
      : <VStack gap={1}>
        {screen.entries.map(entry => <HStack key={entry.name} gap={2} wrap="wrap" vAlign="center" hAlign="between">
          <Button label={entry.dir ? `${entry.name}/` : entry.name} size="sm" variant="ghost" isDisabled={busy}
            onClick={() => {
              if (entry.dir) void onRun(() => window.omgui.peersListFolder(screen.id, joinFolderPath(screen.path, entry.name)));
              else void onRun(() => window.omgui.peersOpenFolderFile(screen.id, joinFolderPath(screen.path, entry.name)));
            }} />
          <Text type="supporting" color="secondary">{entry.dir ? 'folder' : formatBytes(entry.size)}</Text>
        </HStack>)}
      </VStack>}
    {file
      ? <FolderFile key={`${file.binary}:${file.path}`} id={screen.id} file={file} canWrite={screen.canWrite} busy={busy} onRun={onRun} />
      : <Text color="secondary">Pick a file to open it here.</Text>}
  </VStack>;
}

function FolderFile({id, file, canWrite, busy, onRun}: {
  id: string; file: NonNullable<Extract<PeersScreen, {kind: 'folder'}>['file']>;
  canWrite: boolean; busy: boolean; onRun: PeerAction;
}) {
  const [text, setText] = useState<string | null>();
  const [draft, setDraft] = useState('');
  useEffect(() => {
    if (file.binary || (text != null && draft !== text)) return;
    setText(undefined);
    let cancelled = false;
    void window.omgui.peersFolderFileText(id, file.path).then(value => {
      if (cancelled) return;
      setText(value);
      setDraft(value ?? '');
    }, () => { if (!cancelled) setText(null); });
    return () => { cancelled = true; };
  }, [id, file.path, file.binary]);

  return <Card>
    <VStack gap={2}>
      <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
        <Text type="code" wordBreak="break-all">{file.path}</Text>
        <HStack gap={2}>
          {canWrite && !file.binary && text != null && <Button label="Save" size="sm" variant="primary"
            isDisabled={busy || draft === text} onClick={() => {
              void onRun(() => window.omgui.peersSaveFolderFile(id, file.path, draft), 'File saved')
                .then(ok => { if (ok) setText(draft); });
            }} />}
          {canWrite && text == null && !file.binary && <Text type="supporting" color="secondary">View only</Text>}
          <Button label="Close file" size="sm" variant="ghost" isDisabled={busy} onClick={() => void onRun(() => window.omgui.peersCloseFolderFile(id))} />
        </HStack>
      </HStack>
      {file.binary
        ? <Text color="secondary">Binary file, {formatBytes(file.size)}; no text preview.</Text>
        : text === undefined
          ? <Text color="secondary">Loading…</Text>
          : text === null
            ? <Text color="secondary">This file can't be shown as text.</Text>
            : canWrite
              ? <TextArea label="File text" value={draft} onChange={setDraft} rows={16} width="100%" />
              : <pre style={{whiteSpace: 'pre-wrap', overflowWrap: 'anywhere', margin: 0}}>{text}</pre>}
    </VStack>
  </Card>;
}

function RemoteScreen({screen, busy, error, onRun, fork}: {
  screen: Extract<PeersScreen, {kind: 'remote'}>; busy: boolean; error: string | undefined;
  onRun: PeerAction; fork: () => void;
}) {
  const [transcript, setTranscript] = useState<Transcript>();
  const [readError, setReadError] = useState<string>();
  const [draft, setDraft] = useState('');
  // A different screen instance never inherits the previous session's draft.
  useEffect(() => remoteFeed(() => window.omgui.peersRemoteTranscript(screen.id), REMOTE_SESSION_REFRESH_MS)
    .subscribe(setTranscript, setReadError), [screen.id]);

  const send = async () => {
    if (!draft.trim()) return;
    const ok = await onRun(() => window.omgui.peersSendRemotePrompt(screen.id, draft));
    if (ok) setDraft(current => current === draft ? '' : current);
  };

  return <VStack as="section" aria-label={`Remote session ${screen.title}`} width="100%" height="100%" minHeight={0}
    padding={3} gap={2} isScrollable style={{minWidth: 0}}>
    <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
      <VStack gap={1}>
        <Text as="h2" wordBreak="break-all">{screen.title}</Text>
        <Text type="supporting" color="secondary">{screen.peerName} · session {screen.session}{screen.canDrive ? ' · can drive' : ' · view only'}</Text>
      </VStack>
      <HStack gap={2}>
        {screen.canFork && <Button label="Fork to this node" size="sm" variant="secondary" isDisabled={busy} onClick={fork} />}
        <Button label="Close" size="sm" variant="ghost" isDisabled={busy}
          onClick={() => void onRun(() => window.omgui.peersCloseScreen(screen.id))} />
      </HStack>
    </HStack>
    {screen.notice && <Text role="status" type="supporting" color="secondary">{screen.notice}</Text>}
    {error && <Text role="alert" type="supporting" wordBreak="break-word" style={{color: 'var(--color-error)'}}>{error}</Text>}
    {readError && <Text role="alert" type="supporting" wordBreak="break-word" style={{color: 'var(--color-error)'}}>{readError}</Text>}
    {!transcript
      ? <Text color="secondary">Loading the replicated transcript…</Text>
      : <>
        {transcript.messages.length === 0 && transcript.decisions.length === 0
          ? <Text color="secondary">No messages yet.</Text>
          : <VStack gap={3}>
            {transcript.messages.map((message, index, messages) => <VStack key={message.id} gap={1}>
              <Text type="label" color="secondary">{message.role}</Text>
              <MessageContent role={message.role} text={message.text} sessionId={screen.session}
                activity={message.activity} autoExpandPreview={isLatestNotice(messages, index)} working={transcript.working} />
            </VStack>)}
            <DecisionCards decisions={transcript.decisions}
              onAnswer={(decision, values, reason) => window.omgui.peersAnswerRemoteDecision(screen.id, decision, values, reason)} />
          </VStack>}
        <Card>
          <VStack gap={2}>
            <TextArea label="Message" value={draft} onChange={setDraft} rows={3} width="100%"
              isDisabled={!screen.canDrive || busy} />
            <HStack hAlign="end">
              <Button label="Send" size="sm" variant="primary" isDisabled={!screen.canDrive || busy || !draft.trim()}
                onClick={() => void send()} />
            </HStack>
          </VStack>
        </Card>
      </>}
  </VStack>;
}

function TailscaleForm({snapshot, busy, hostname, sshRouting, authKey, showAuthKey, onHostname, onSshRouting, onAuthKey, onShowAuthKey, run}: {
  snapshot: PeersSnapshot; busy: boolean; hostname: string; sshRouting: boolean; authKey: string; showAuthKey: boolean;
  onHostname: (value: string) => void; onSshRouting: (value: boolean) => void; onAuthKey: React.Dispatch<React.SetStateAction<string>>;
  onShowAuthKey: (value: boolean) => void; run: PeerAction;
}) {
  const tailscale = snapshot.tailscale;
  const ready = tailscale.ready && !tailscale.applying;
  const onScan = () => void run(() => window.omgui.peersScanTailnet());
  return <VStack gap={2}>
    <Text weight="semibold">Tailscale</Text>
    <Selector label="Tailscale mode" size="sm" isDisabled={tailscale.applying} value={tailscale.mode}
      options={[{label: 'Off', value: 'off'}, {label: 'System Tailscale', value: 'system'}, {label: 'Built-in Tailscale', value: 'builtin'}]}
      onChange={value => { if (value) void run(() => window.omgui.peersSetTailscaleMode(value as 'off' | 'system' | 'builtin')); }} />
    {tailscale.mode === 'off' && <Text type="supporting" color="secondary">off · account-free local networking</Text>}
    {tailscale.mode === 'system' && <VStack gap={1}>
      <Line line={tailscale.system} />
      <HStack>
        <Button label="Scan tailnet" size="sm" variant="ghost" isDisabled={busy || !ready || tailscale.systemOff}
          onClick={onScan} />
      </HStack>
    </VStack>}
    {tailscale.mode === 'builtin' && <VStack gap={1}>
      <Line line={tailscale.builtin} />
      {tailscale.systemDetected && <Text type="supporting" color="secondary">System Tailscale avoids registering a duplicate device on this tailnet.</Text>}
      {tailscale.builtin.hasAuthUrl && <HStack gap={2} wrap="wrap">
        <Button label="Sign in in browser" size="sm" variant="primary" isDisabled={busy}
          onClick={() => void run(() => window.omgui.peersOpenTailscaleLogin())} />
        <Button label="Copy login URL" size="sm" variant="ghost" isDisabled={busy}
          onClick={() => void run(() => window.omgui.peersCopyTailscaleLogin(), 'Login link copied')} />
      </HStack>}
      <HStack gap={2} wrap="wrap">
        <Button label={showAuthKey ? 'Hide auth key' : 'Use auth key'} size="sm" variant="ghost" onClick={() => onShowAuthKey(!showAuthKey)} />
        <Button label="Sign out" size="sm" variant="destructive" isDisabled={busy || !ready || tailscale.builtin.state === 'stopped'}
          onClick={() => void run(() => window.omgui.peersTailscaleLogout(), 'Signed out of Tailscale')} />
        <Button label="Scan tailnet" size="sm" variant="ghost" isDisabled={busy || !ready || tailscale.builtin.state !== 'running'}
          onClick={onScan} />
      </HStack>
      {showAuthKey && <HStack gap={2} wrap="wrap" vAlign="end">
        <TextInput label="Tailscale auth key" type="password" value={authKey} onChange={onAuthKey} width="100%" />
        <Button label="Submit auth key" size="sm" variant="secondary" isDisabled={busy || !ready || !authKey.trim()}
          onClick={() => void run(() => window.omgui.peersSubmitTailscaleAuthKey(authKey), 'Auth key submitted')
            .then(ok => { if (ok) onAuthKey(current => current === authKey ? '' : current); })} />
      </HStack>}
      <Text type="supporting" color="secondary">Hostname</Text>
      <TextInput label="Tailscale hostname" isLabelHidden value={hostname} onChange={onHostname} width="100%" />
      <CheckboxInput label="Route tailnet SSH hosts via built-in Tailscale" size="sm" value={sshRouting} onChange={onSshRouting} />
      <HStack hAlign="end">
        <Button label="Save Tailscale settings" size="sm" variant="secondary" isDisabled={busy || tailscale.applying}
          onClick={() => void run(() => window.omgui.peersSaveTailscaleSettings(hostname, sshRouting), 'Tailscale settings saved')} />
      </HStack>
      {tailscale.notice && <Text type="supporting" role="alert" style={{color: 'var(--color-error)'}}>{tailscale.notice}</Text>}
    </VStack>}
  </VStack>;
}
