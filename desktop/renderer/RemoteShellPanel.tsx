import {useEffect, useRef, useState} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {Card} from '@astryxdesign/core/Card';
import {HStack, VStack} from '@astryxdesign/core/Layout';
import {Selector} from '@astryxdesign/core/Selector';
import {Text} from '@astryxdesign/core/Text';
import {TextArea} from '@astryxdesign/core/TextArea';
import {assertTerminalCommand} from '../shared/projectTerminal';
import {parseNativeId, REMOTE_SHELL_POLL_MS, REMOTE_SHELL_STATE_MS, type RemoteHostKey, type RemoteShellOverview, type RemoteShellRead,
} from '../shared/remoteShell';
import {TerminalOutput} from './TerminalPanel';
import {remoteFeed} from './remoteFeed';
import {errorMessage} from './sessionActivityModel';

/** Older output is dropped locally too; the shell keeps its own bounded scrollback. */
const SCROLLBACK = 256 * 1024;

function append(previous: string, next: string): string {
  const value = previous + next;
  return value.length > SCROLLBACK ? value.slice(value.length - SCROLLBACK) : value;
}

/** A remote shell is a login shell on a configured host; this tile never starts a local process. */
export function RemoteShellPanel() {
  const [overview, setOverview] = useState<RemoteShellOverview>();
  const [shellId, setShellId] = useState<string>();
  const [host, setHost] = useState('');
  const [read, setRead] = useState<RemoteShellRead & {id: string}>();
  const [commands, setCommands] = useState<Record<string, {text: string}>>({});
  const command = shellId ? commands[shellId] : undefined;
  const [overviewError, setOverviewError] = useState<string>();
  const [outputError, setOutputError] = useState<string>();
  const [busy, setBusy] = useState(false);
  const [actionError, setError] = useState<string>();
  const error = actionError ?? overviewError ?? outputError;
  const [notice, setNotice] = useState<string>();
  const [shells] = useState(() => remoteFeed(() => window.omgui.remoteShellState(), REMOTE_SHELL_STATE_MS));

  useEffect(() => shells.subscribe(next => {
    setOverview(next);
    setHost(current => current || next.hosts[0] || '');
    // Reattach to a shell that outlived a renderer reload or a detached tile.
    setShellId(current => next.shells.some(row => row.id === current) ? current
      : (next.shells.find(row => row.state === 'running') ?? next.shells[0])?.id);
  }, setOverviewError), [shells]);

  const cursor = useRef({id: '', offset: 0});
  useEffect(() => {
    setOutputError(undefined);
    if (!shellId) return;
    return remoteFeed(() => window.omgui.remoteShellRead(shellId,
      cursor.current.id === shellId ? cursor.current.offset : 0), REMOTE_SHELL_POLL_MS)
      .subscribe(next => {
        cursor.current = {id: shellId, offset: next.cursor};
        setRead(previous => {
          if (previous?.id !== shellId || next.truncated) return {...next, id: shellId};
          if (!next.output && next.state === previous.state && next.message === previous.message) return previous;
          return {...next, id: shellId, output: append(previous.output, next.output), truncated: previous.truncated};
        });
      }, setOutputError);
  }, [shellId]);

  const selected = overview?.shells.find(row => row.id === shellId);
  const state = read?.id === shellId ? read : undefined;
  const status = state?.state ?? selected?.state;
  const statusMessage = state?.message ?? selected?.message;
  const running = status === 'running';

  const run = async (work: () => Promise<void>, success?: string) => {
    setBusy(true);
    setError(undefined);
    setNotice(undefined);
    try {
      await work();
      setNotice(success);
    } catch (cause) {
      setError(errorMessage(cause));
    } finally {
      setBusy(false);
    }
  };

  const open = () => run(async () => {
    const opened = parseNativeId(await window.omgui.remoteShellOpen(host));
    setShellId(current => current === shellId ? opened : current);
    void shells.refresh();
  });

  const submit = async () => {
    if (!shellId || !running || busy || !command?.text.trim()) return;
    setError(undefined);
    try {
      assertTerminalCommand(command.text);
      await window.omgui.remoteShellSubmit(shellId, command.text);
      setCommands(current => {
        if (current[shellId] !== command) return current;
        const next = {...current};
        delete next[shellId];
        return next;
      });
    } catch (cause) {
      setError(`${selected?.host ?? host}: ${errorMessage(cause)}`);
    }
  };

  const answer = (prompt: RemoteHostKey, trust: boolean) => void run(async () => {
    await window.omgui.remoteShellAnswerHostKey(prompt.id, trust);
    void shells.refresh();
  }, trust ? 'Host key trusted' : 'Host key rejected');

  return <VStack as="section" aria-label="Remote shell" width="100%" height="100%" minHeight={0} padding={3} gap={2}
    isScrollable style={{minWidth: 0}}>
    <Text as="h2">Remote shell</Text>
    <Text type="supporting" color="secondary">Shells run on configured remote hosts. Nothing here runs on this machine.</Text>
    {error && <Text role="alert" type="supporting" wordBreak="break-word" style={{color: 'var(--color-error)'}}>{error}</Text>}
    {notice && <Text role="status" type="supporting" style={{color: 'var(--color-success)'}}>{notice}</Text>}
    {!overview
      ? <Text color="secondary">Loading remote hosts…</Text>
      : <>
        {overview.problems.length > 0 && <Card>
          <VStack gap={1}>
            <Text weight="semibold">Host configuration problems</Text>
            {overview.problems.map(problem => <Text key={problem} type="supporting" color="secondary">{problem}</Text>)}
          </VStack>
        </Card>}

        {overview.hostKeys.map(key => <Card key={key.id}>
          <VStack gap={2}>
            <Text weight="semibold">{key.changed ? 'Remote host key changed' : 'New remote host key'}</Text>
            <Text type="supporting">{key.hostname}:{key.port} · {key.keyType} · {key.fingerprint}</Text>
            <Text type="supporting" color="secondary">
              {key.changed
                ? 'Trust it only if you know why the host key changed.'
                : 'Trust this host to let the shell connect.'}
            </Text>
            <HStack gap={2}>
              <Button label="Trust host key" size="sm" variant="primary" isDisabled={busy} onClick={() => answer(key, true)} />
              <Button label="Reject" size="sm" variant="destructive" isDisabled={busy} onClick={() => answer(key, false)} />
            </HStack>
          </VStack>
        </Card>)}

        {overview.hosts.length === 0
          ? <Text color="secondary">No remote hosts are configured. Add them to the omp config's remote hosts, listed under Configs › Tools &amp; MCP.</Text>
          : <HStack gap={2} wrap="wrap" vAlign="end">
            <Selector label="Remote host" value={host || undefined} width="100%"
              options={overview.hosts.map(name => ({label: name, value: name}))}
              onChange={value => setHost(value ?? '')} hasSearch={overview.hosts.length > 8} />
            <Button label={busy ? 'Opening…' : 'Open shell'} size="sm" variant="primary" isDisabled={busy || !host} onClick={() => void open()} />
          </HStack>}

        {overview.shells.length > 0 && <HStack gap={2} wrap="wrap" vAlign="center">
          {overview.shells.map(row => <Button key={row.id} size="sm"
            variant={row.id === shellId ? 'secondary' : 'ghost'}
            label={`${row.host} · ${row.state === 'running' ? 'shell' : row.state}`}
            onClick={() => setShellId(row.id)} />)}
          {shellId && <Button label="Close shell" size="sm" variant="ghost" isDisabled={busy} onClick={() => {
            const id = shellId;
            void run(async () => {
              await window.omgui.remoteShellClose(id);
              setShellId(current => current === id ? undefined : current);
              setCommands(current => {
                const next = {...current};
                delete next[id];
                return next;
              });
              void shells.refresh();
            }, 'Shell closed');
          }} />}
        </HStack>}

        {shellId && <VStack gap={2} width="100%" minHeight={0} style={{flex: '1 1 auto'}}>
          <HStack gap={2} wrap="wrap" vAlign="center">
            <Text weight="semibold">Remote shell</Text>
            <Text type="supporting" color="secondary">{selected?.host ?? host} · {status ?? 'connecting'}</Text>
            <Button label="Interrupt (Ctrl+C)" size="sm" variant="ghost" isDisabled={!running || busy}
              onClick={() => void run(() => window.omgui.remoteShellKey(shellId, 'interrupt'))} />
            <Button label="End input (Ctrl+D)" size="sm" variant="ghost" isDisabled={!running || busy}
              onClick={() => void run(() => window.omgui.remoteShellKey(shellId, 'eof'))} />
          </HStack>
          {statusMessage && <Text type="supporting" color="secondary">{statusMessage}</Text>}
          {state?.truncated && <Text type="supporting" color="secondary">Older remote output was omitted.</Text>}
          <TerminalOutput text={state?.output ?? ''} label="Remote shell output" />
          <form onSubmit={event => { event.preventDefault(); void submit(); }}>
            <VStack gap={2} align="start">
              <TextArea label="Command" controlClassName="terminal-command" width="100%" rows={1} value={command?.text ?? ''}
                enterKeyHint="go" hasAutoCorrect={false} hasSpellCheck={false} autoCapitalize="none"
                isDisabled={!running || busy} onChange={text => {
                  setCommands(current => ({...current, [shellId]: {text}}));
                  setError(undefined);
                }} />
              <Button type="submit" label="Run command" size="sm" isDisabled={!running || busy || !command?.text.trim()}
                isLoading={busy} />
            </VStack>
          </form>
        </VStack>}
      </>}
  </VStack>;
}

