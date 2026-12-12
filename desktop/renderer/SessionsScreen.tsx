import {useMemo, useState} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {CheckboxInput} from '@astryxdesign/core/CheckboxInput';
import {Card} from '@astryxdesign/core/Card';
import {HStack, StackItem, VStack} from '@astryxdesign/core/Layout';
import {ListItem} from '@astryxdesign/core/List';
import {Heading, Text} from '@astryxdesign/core/Text';
import type {SessionRow} from '../shared/api';
import type {SessionExportFormat} from '../shared/sessions';
import {sessionTitle, type HistoryState} from './history';
import {HistoryList, ListHeader, ListNotice, PinButton, useHistoryList} from './HistoryList';
import {errorMessage} from './sessionActivityModel';
import {SessionActionDialog, type SessionAction} from './SessionActionDialog';
import {
  canExportNativeSession,
  filterSessions,
  formatSessionMeta,
  resolveExportTarget,
} from './sessionsScreenModel';

interface SessionsScreenProps {
  history: HistoryState;
  rows: readonly SessionRow[];
  hasDelegated: boolean;
  showDelegated: boolean;
  onShowDelegated: (show: boolean) => void;
  pins: ReadonlySet<string> | null;
  activeSessionId: string | null;
  onSelectSession: (id: string) => void;
  onNewSession: () => void;
  onPinSession: (id: string, pinned: boolean) => Promise<void>;
  onSessionChanged: (kind: SessionAction['kind'], id: string) => void;
  onRefresh: () => void;
}

type TransferNotice = {
  message: string;
  error?: boolean;
};

export function SessionsScreen({
  history,
  rows,
  hasDelegated,
  showDelegated,
  onShowDelegated,
  pins,
  activeSessionId,
  onSelectSession,
  onNewSession,
  onPinSession,
  onSessionChanged,
  onRefresh,
}: SessionsScreenProps) {
  const {query, setQuery, now, filtered} = useHistoryList(rows, pins, filterSessions);
  const [action, setAction] = useState<SessionAction>();
  const [exportTargetId, setExportTargetId] = useState<string | null>(null);
  const [transfer, setTransfer] = useState<'import' | SessionExportFormat | null>(null);
  const [notice, setNotice] = useState<TransferNotice>();
  const exportTarget = useMemo(
    () => resolveExportTarget(rows, activeSessionId, exportTargetId),
    [activeSessionId, exportTargetId, rows],
  );
  const transferBusy = transfer !== null;

  async function handleTransfer(target?: {id: string; format: SessionExportFormat}) {
    if (transferBusy) return;
    if (target) setExportTargetId(target.id);
    setTransfer(target?.format ?? 'import');
    setNotice(undefined);
    try {
      if (target) {
        const result = await window.omgui.exportSession(target.id, target.format);
        if (result) setNotice({message: `Exported to ${result.path}`});
        return;
      }
      const result = await window.omgui.importSession();
      if (!result) return;
      setNotice({message: `Imported session ${result.id}.`});
      onRefresh();
      onSelectSession(result.id);
    } catch (error) {
      setNotice({message: `Can't ${target ? 'export' : 'import'}: ${errorMessage(error)}`, error: true});
    } finally {
      setTransfer(null);
    }
  }

  return (
    <VStack as="section" aria-label="Sessions" className="standalone-sessions" gap={3}>
      <ListHeader title="Sessions" count={rows.length} onRefresh={onRefresh}>
        <Button label="New session" size="sm" variant="secondary" onClick={onNewSession} />
        <Button label="Import native session…" size="sm" variant="primary"
          isLoading={transfer === 'import'} isDisabled={transferBusy} onClick={() => void handleTransfer()} />
      </ListHeader>

      <Card>
        <VStack gap={2}>
          <Heading level={3}>Import and export</Heading>
          <Text as="p" type="supporting" color="secondary">
            Import an omp, Claude Code, Codex, or OpenCode session file, or export a session using a native file dialog.
          </Text>
          {exportTarget ? (
            <HStack gap={2} align="center" justify="between" wrap="wrap">
              <StackItem size="fill">
                <Text type="supporting" color="secondary">
                  Selected for export: {sessionTitle(exportTarget)}
                  {exportTarget.harness ? ` (${exportTarget.harness})` : ''}
                </Text>
              </StackItem>
              <HStack gap={2} wrap="wrap">
                {(['native', 'xml'] as const).map(format => (
                  <Button
                    key={format}
                    label={format === 'native' ? 'Export native file…' : 'Export XML (debug)…'}
                    size="sm"
                    variant="secondary"
                    isLoading={transfer === format}
                    isDisabled={transferBusy || (format === 'native' && !canExportNativeSession(exportTarget))}
                    onClick={() => void handleTransfer({id: exportTarget.id, format})}
                  />
                ))}
              </HStack>
            </HStack>
          ) : (
            <Text type="supporting" color="secondary">
              Open a session or choose Export on a row below to export it.
            </Text>
          )}
          {notice && <ListNotice error={notice.error}>{notice.message}</ListNotice>}
        </VStack>
      </Card>

      <VStack gap={2}>
        <HistoryList
          title="Sessions"
          placeholder="Search sessions by title, project, or harness…"
          query={query}
          setQuery={setQuery}
          controls={hasDelegated && <CheckboxInput size="sm" label="Show delegated sessions"
            value={showDelegated} onChange={onShowDelegated} />}
          loading={history.status === 'loading' && (rows.length ? 'refreshing' : true)}
          error={history.status === 'error' ? `Could not load sessions. ${history.detail}` : undefined}
          onRetry={onRefresh}
        >
          {filtered.map(row => {
            const isPinned = pins?.has(row.id);
            const isActive = row.id === activeSessionId;
            return (
              <ListItem
                key={row.id}
                isSelected={isActive}
                label={<Text weight={isActive ? 'semibold' : undefined}>{sessionTitle(row)}</Text>}
                description={formatSessionMeta(row, now, !!isPinned)}
                endContent={
                  <HStack gap={1} align="center" wrap="wrap">
                    <Button label="Open" size="sm" variant="ghost" onClick={() => onSelectSession(row.id)} />
                    <PinButton id={row.id} pinned={isPinned} onPin={onPinSession} />
                    <Button label="Move…" size="sm" variant="ghost" onClick={() => setAction({kind: 'move', row})} />
                    <Button label="Rename…" size="sm" variant="ghost" onClick={() => setAction({kind: 'rename', row})} />
                    <Button
                      label="Export…"
                      size="sm"
                      variant="ghost"
                      isDisabled={transferBusy || !canExportNativeSession(row)}
                      onClick={() => void handleTransfer({id: row.id, format: 'native'})}
                    />
                    <Button label="Delete…" size="sm" variant="ghost" onClick={() => setAction({kind: 'delete', row})} />
                  </HStack>
                }
              />
            );
          })}
        </HistoryList>
      </VStack>

      {action && (
        <SessionActionDialog
          action={action}
          onChanged={onSessionChanged}
          onClose={() => setAction(undefined)}
        />
      )}
    </VStack>
  );
}
