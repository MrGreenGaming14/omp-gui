import {useCallback, useEffect, useMemo, useRef, useState} from 'react';
import {Badge} from '@astryxdesign/core/Badge';
import {Button} from '@astryxdesign/core/Button';
import {Card} from '@astryxdesign/core/Card';
import {Dialog, DialogHeader} from '@astryxdesign/core/Dialog';
import {Icon} from '@astryxdesign/core/Icon';
import {HStack, StackItem, VStack} from '@astryxdesign/core/Layout';
import {SegmentedControl, SegmentedControlItem} from '@astryxdesign/core/SegmentedControl';
import {Spinner} from '@astryxdesign/core/Spinner';
import {Heading, Text} from '@astryxdesign/core/Text';
import type {FullOutputRef, Transcript} from '../shared/api';
import type {
  AgentItem,
  AgentPresence,
  AgentTranscriptPayload,
  BackgroundJobItem,
} from '../shared/sessionActivity';
import {MessageContent} from './ConversationContent';
import {FullOutputAction} from './FullOutputAction';
import {isLatestNotice, isNotice, latestToolIndex} from './transcriptModel';
import {
  AGENT_TAIL_LINES,
  agentCountsByPresence,
  chooseInitialAgentPresence,
  errorMessage,
  filterAgentsByPresence,
  formatDurationMs,
  formatTimestampMs,
  runningJobCount,
  tailLines,
  toneClassName,
  usePanelNavigationGuard,
  useSessionActivity,
} from './sessionActivityModel';
import {paintTerminalRange} from './terminalOutputText';
import {parseTerminalOutput, type TerminalOutput} from './terminalPalette';
import './sessionActivity.css';

function toggleId(set: React.Dispatch<React.SetStateAction<ReadonlySet<number>>>, nodeId: number) {
  set(previous => {
    const next = new Set(previous);
    if (!next.delete(nodeId)) next.add(nodeId);
    return next;
  });
}

function Elapsed({elapsedMs, sampledAt, running}: {
  elapsedMs: number;
  sampledAt: number;
  running: boolean;
}) {
  const [now, setNow] = useState(Date.now);
  useEffect(() => {
    if (!running) return;
    const tick = () => setNow(Date.now());
    tick();
    const timer = window.setInterval(tick, 1_000);
    return () => window.clearInterval(timer);
  }, [running]);
  return (
    <Text type="supporting" color="secondary" hasTabularNumbers>
      {formatDurationMs(elapsedMs + (running ? Math.max(0, now - sampledAt) : 0))}
    </Text>
  );
}

function jobOutputPreview(output: TerminalOutput) {
  const text = output.text.trimEnd();
  if (!text) return null;
  const line = text.slice(text.lastIndexOf('\n') + 1).trimStart();
  const start = text.length - line.length;
  // The native preview limits the last nonblank line to 200 characters.
  // ANSI bytes must neither consume that budget nor lose paint from earlier lines.
  let end = start;
  for (let count = 0; count < 200 && end < text.length; count++) {
    end += text.codePointAt(end)! > 0xffff ? 2 : 1;
  }
  return <>{paintTerminalRange(output, start, end)}{end < text.length ? '…' : null}</>;
}

function OutputSection({
  output,
  preview,
  shell,
  expanded,
  sessionId,
  fullOutput,
  showAll,
  onToggleExpand,
  onToggleShowAll,
}: {
  output: string;
  preview?: string;
  shell?: boolean;
  expanded: boolean;
  sessionId?: string;
  fullOutput?: FullOutputRef;
  showAll: boolean;
  onToggleExpand: () => void;
  onToggleShowAll: () => void;
}) {
  const terminal = useMemo(() => shell ? parseTerminalOutput(output) : undefined, [shell, output]);
  const text = terminal?.text ?? output;
  if (!text && (terminal || !preview)) return <FullOutputAction sessionId={sessionId} output={fullOutput} />;
  const collapsed = expanded ? null : terminal && text !== output ? jobOutputPreview(terminal) : preview;
  const tail = expanded
    ? (showAll ? {shown: text, totalLines: text.split(/\r?\n/).length, truncated: false} : tailLines(text, AGENT_TAIL_LINES))
    : undefined;

  return (
    <VStack gap={1} className="activity-output">
      {collapsed && (
        <Text type="supporting" color="secondary" maxLines={2}>
          {collapsed}
        </Text>
      )}
      <HStack gap={2} wrap="wrap" vAlign="center">
        <Button
          size="sm"
          variant="ghost"
          label={expanded ? 'Collapse output' : 'Expand output'}
          onClick={onToggleExpand}
        />
        {expanded && (tail?.truncated || showAll) && (
          <Button
            size="sm"
            variant="ghost"
            label={showAll ? `Show last ${AGENT_TAIL_LINES} lines`
              : fullOutput ? `Show all ${tail?.totalLines ?? 0} preview lines` : `Show all (${tail?.totalLines ?? 0} lines)`}
            onClick={onToggleShowAll}
          />
        )}
      </HStack>
      {expanded && tail && (
        <pre className="activity-output-pre">
          {tail.shown ? terminal?.spans ? paintTerminalRange(terminal, text.length - tail.shown.length) : tail.shown : '(no output)'}
        </pre>
      )}
      {expanded && <FullOutputAction sessionId={sessionId} output={fullOutput} />}
    </VStack>
  );
}

function formatAgentSummary(agent: AgentItem): string {
  const summary = agent.summary;
  if (!summary) return '';
  const parts: string[] = [];
  if (summary.modelShort ?? summary.model) {
    parts.push(summary.modelShort ?? summary.model ?? '');
  }
  if (summary.totalTokens !== undefined) {
    parts.push(`${summary.totalTokens.toLocaleString()} tok`);
  }
  if (summary.contextPercent !== undefined) {
    parts.push(`${summary.contextPercent}% ctx`);
  }
  if (summary.costLabel) {
    parts.push(summary.costLabel);
  }
  if (summary.activity) {
    parts.push(summary.activity);
  }
  return parts.join(' · ');
}

function TranscriptPreview({sessionId, agent, refreshVersion}: {
  sessionId: string;
  agent: AgentItem;
  refreshVersion: number;
}) {
  const {nodeId, childSessionId, hasTranscript, canOpen, presence} = agent;
  const available = Boolean(childSessionId || hasTranscript || canOpen);
  const [preview, setPreview] = useState<Transcript['messages']>();
  const [error, setError] = useState<string>();

  useEffect(() => {
    if (!available) return;
    let active = true;
    let timer: number | undefined;
    async function read() {
      try {
        const messages = await window.omgui.sessionAgentTranscriptPreview(sessionId, nodeId);
        if (!active) return;
        setPreview(messages);
        setError(undefined);
        // Native agents can stream without updating their parent's activity snapshot.
        if (presence === 'live') timer = window.setTimeout(read, 2_500);
      } catch (cause) {
        if (active) setError(errorMessage(cause));
      }
    }
    void read();
    return () => {
      active = false;
      window.clearTimeout(timer);
    };
  }, [sessionId, nodeId, childSessionId, hasTranscript, available, presence, refreshVersion]);

  if (!available) {
    return <Text type="supporting" color="secondary">No transcript available.</Text>;
  }
  if (error) return <Text type="supporting" className="activity-error">{error}</Text>;
  if (preview === undefined) return <Spinner label="Loading transcript preview…" />;
  if (!preview.length) return <Text type="supporting" color="secondary">No transcript messages yet.</Text>;
  const latest = latestToolIndex(preview);
  return (
    <VStack as="section" gap={1} padding={2} className="agent-transcript-preview" aria-label="Transcript preview">
      {preview.map(({id, role, text, activity}, index) => activity || isNotice(role) ? (
        <MessageContent key={id} role={role} text={text} activity={activity}
          autoExpandPreview={index === latest || isLatestNotice(preview, index)} working={presence === 'live'} />
      ) : (
        <Text key={id} as="p" type="supporting" className="agent-transcript-text">{text}</Text>
      ))}
    </VStack>
  );
}

function AgentCard({
  agent,
  sessionId,
  previewOpen,
  onTogglePreview,
  refreshVersion,
  sampledAt,
  busyAction,
  detailsOpen,
  outputExpanded,
  showAllOutput,
  onToggleDetails,
  onToggleOutput,
  onToggleShowAll,
  onOpenSession,
  onOpenTranscript,
  onDetach,
  onStop,
}: {
  agent: AgentItem;
  sessionId: string | null;
  previewOpen: boolean;
  onTogglePreview: () => void;
  refreshVersion: number;
  sampledAt: number;
  busyAction?: string;
  detailsOpen: boolean;
  outputExpanded: boolean;
  showAllOutput: boolean;
  onToggleDetails: () => void;
  onToggleOutput: () => void;
  onToggleShowAll: () => void;
  onOpenSession: (sessionId: string) => void;
  onOpenTranscript: (agent: AgentItem) => void;
  onDetach: (nodeId: number) => void;
  onStop: (nodeId: number) => void;
}) {
  const summaryText = formatAgentSummary(agent);
  const busy = Boolean(busyAction);

  return (
    <Card className="activity-card" data-wait-blocked={agent.waitingOn ? 'true' : undefined}>
      <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
        <StackItem size="fill">
          <Text weight="semibold" maxLines={2} className="activity-title">
            {agent.title}
          </Text>
        </StackItem>
        <HStack gap={2} wrap="wrap" vAlign="center">
          <Text type="supporting" className={toneClassName(agent.tone)}>
            {agent.statusLabel}
          </Text>
          {agent.waitingOn && (
            <Text type="supporting" className="activity-tone-warn">
              Wait-blocked
            </Text>
          )}
          {agent.delegatedAccess && (
            <Text type="supporting" color="secondary">
              {agent.delegatedAccess}
            </Text>
          )}
          {agent.detached && (
            <Text type="supporting" color="secondary">
              Detached
            </Text>
          )}
          {agent.exitCode !== undefined && (
            <Text type="supporting" color="secondary">
              exit {agent.exitCode}
            </Text>
          )}
          {agent.elapsedMs !== undefined && (
            <Elapsed elapsedMs={agent.elapsedMs} sampledAt={sampledAt} running={agent.running} />
          )}
        </HStack>
      </HStack>

      {summaryText && (
        <Text type="supporting" color="secondary" className="activity-summary-line">
          {summaryText}
        </Text>
      )}

      <HStack gap={2} wrap="wrap" vAlign="center">
        {agent.canOpenSession && agent.childSessionId && (
          <Button
            size="sm"
            variant="secondary"
            label="Open"
            isDisabled={busy}
            onClick={() => onOpenSession(agent.childSessionId!)}
          />
        )}
        <Button
          size="sm"
          variant="ghost"
          icon={<Icon icon={previewOpen ? 'chevronDown' : 'chevronRight'} size="xsm" />}
          label="Preview"
          aria-label={`${previewOpen ? 'Collapse' : 'Expand'} transcript preview for ${agent.title}`}
          aria-expanded={previewOpen}
          onClick={onTogglePreview}
        />
        {agent.hasTranscript && (
          <Button
            size="sm"
            variant="secondary"
            label="Transcript"
            isDisabled={busy}
            onClick={() => onOpenTranscript(agent)}
          />
        )}
        {agent.details && agent.details.sections.length > 0 && (
          <Button
            size="sm"
            variant="ghost"
            label={detailsOpen ? 'Hide details' : 'Details'}
            aria-expanded={detailsOpen}
            onClick={onToggleDetails}
          />
        )}
        {agent.canDetach && (
          <Button
            size="sm"
            variant="secondary"
            label={busyAction === 'detach' ? 'Detaching…' : 'Detach'}
            isDisabled={busy}
            onClick={() => onDetach(agent.nodeId)}
          />
        )}
        {agent.canStop && (
          <Button
            size="sm"
            variant="destructive"
            label={busyAction === 'stop' ? 'Stopping…' : 'Stop'}
            isDisabled={busy}
            onClick={() => onStop(agent.nodeId)}
          />
        )}
      </HStack>

      {previewOpen && sessionId && (
        <TranscriptPreview sessionId={sessionId} agent={agent} refreshVersion={refreshVersion} />
      )}

      {detailsOpen && agent.details && (
        <VStack gap={2} className="activity-details">
          {agent.details.sections.map(section => (
            <VStack key={section.title} gap={1} className="activity-detail-section">
              <Text type="label" weight="semibold">
                {section.title}
              </Text>
              {section.fields.map(field => {
                const timestamp = field.timestampMs ? formatTimestampMs(field.timestampMs) : '';
                const displayValue = timestamp && timestamp !== field.value
                  ? `${field.value} (${timestamp})`
                  : field.value;
                return (
                  <section key={`${section.title}:${field.label}`} className="activity-detail-row">
                    <Text type="supporting" color="secondary">
                      {field.label}
                    </Text>
                    <Text type="supporting" className="activity-detail-value">
                      {displayValue}
                    </Text>
                  </section>
                );
              })}
            </VStack>
          ))}
        </VStack>
      )}

      <OutputSection
        output={agent.output}
        preview={agent.outputPreview}
        expanded={outputExpanded}
        showAll={showAllOutput}
        onToggleExpand={onToggleOutput}
        onToggleShowAll={onToggleShowAll}
      />
    </Card>
  );
}

interface LiveAgentsProps {
  sessionId: string | null;
  shown: boolean;
  onSelectSession: (sessionId: string) => void;
}

export function LiveAgentsPanel(props: LiveAgentsProps) {
  return <LiveAgentsContent key={props.sessionId ?? ''} {...props} />;
}

function LiveAgentsContent({sessionId, shown, onSelectSession}: LiveAgentsProps) {
  const {current: {snapshot, error}, refresh} = useSessionActivity(sessionId, shown);
  const canNavigate = usePanelNavigationGuard();
  const [presence, setPresence] = useState<AgentPresence>('live');
  const pickedPresenceRef = useRef(false);
  const [previewOpenIds, setPreviewOpenIds] = useState<ReadonlySet<number>>(() => new Set());
  const [refreshVersion, setRefreshVersion] = useState(0);
  const [detailsOpenIds, setDetailsOpenIds] = useState<ReadonlySet<number>>(() => new Set());
  const [outputOpenIds, setOutputOpenIds] = useState<ReadonlySet<number>>(() => new Set());
  const [showAllIds, setShowAllIds] = useState<ReadonlySet<number>>(() => new Set());
  const [busyByNode, setBusyByNode] = useState<Readonly<Record<number, string>>>({});
  const [actionError, setActionError] = useState<string>();
  const [transcriptModal, setTranscriptModal] = useState<{
    title: string;
    loading: boolean;
    payload?: AgentTranscriptPayload;
    error?: string;
  }>();

  const transcriptRequest = useRef(0);
  const closeTranscript = () => {
    transcriptRequest.current++;
    setTranscriptModal(undefined);
  };

  useEffect(() => {
    if (snapshot && !pickedPresenceRef.current) {
      pickedPresenceRef.current = true;
      setPresence(chooseInitialAgentPresence(snapshot.agents));
    }
  }, [snapshot]);

  const runNodeAction = async (nodeId: number, kind: 'detach' | 'stop', fn: () => Promise<void>) => {
    setActionError(undefined);
    setBusyByNode(prev => ({...prev, [nodeId]: kind}));
    try {
      await fn();
      refresh();
    } catch (cause) {
      setActionError(errorMessage(cause));
    } finally {
      setBusyByNode(prev => {
        const next = {...prev};
        delete next[nodeId];
        return next;
      });
    }
  };

  const openTranscript = async (agent: AgentItem) => {
    if (!sessionId) return;
    const request = ++transcriptRequest.current;
    setTranscriptModal({title: agent.fullTitle ?? agent.title, loading: true});
    try {
      const payload = await window.omgui.sessionAgentTranscript(sessionId, agent.nodeId);
      if (request !== transcriptRequest.current) return;
      setTranscriptModal({title: payload.title, loading: false, payload});
    } catch (cause) {
      if (request !== transcriptRequest.current) return;
      setTranscriptModal({
        title: agent.fullTitle ?? agent.title,
        loading: false,
        error: errorMessage(cause),
      });
    }
  };

  if (!sessionId) {
    return (
      <section className="activity-tile" aria-label="Live Agents">
        <Heading level={2}>Live Agents</Heading>
        <Text color="secondary">Select a session to inspect delegated and live agents.</Text>
      </section>
    );
  }

  const agents = snapshot?.agents ?? [];
  const counts = agentCountsByPresence(agents);
  const visibleAgents = filterAgentsByPresence(agents, presence);
  const allExpanded = agents.length > 0 && agents.every(agent => previewOpenIds.has(agent.nodeId));

  return (
    <section className="activity-tile" aria-label="Live Agents">
      <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
        <Heading level={2}>Live Agents</Heading>
        <HStack gap={2} wrap="wrap" vAlign="center">
          {counts.live > 0 && <Badge label={counts.live} variant="neutral" />}
          <Button
            size="sm"
            variant="ghost"
            label={allExpanded ? 'Collapse All' : 'Expand All'}
            tooltip="Toggle transcript previews across all agent tabs"
            isDisabled={!agents.length}
            onClick={() => setPreviewOpenIds(allExpanded ? new Set() : new Set(agents.map(agent => agent.nodeId)))}
          />
          <Button size="sm" variant="ghost" label="Refresh" onClick={() => {
            refresh();
            setRefreshVersion(version => version + 1);
          }} />
        </HStack>
      </HStack>

      <SegmentedControl
        label="Agent presence"
        size="sm"
        value={presence}
        onChange={value => setPresence(value as AgentPresence)}
      >
        <SegmentedControlItem value="live" label={`Live (${counts.live})`} />
        <SegmentedControlItem value="idle" label={`Idle (${counts.idle})`} />
        <SegmentedControlItem value="asleep" label={`Asleep (${counts.asleep})`} />
      </SegmentedControl>

      {snapshot?.waitBlocked && (
        <section className="activity-wait-banner" role="status">
          <Text type="supporting" className="activity-tone-warn">
            Current turn is waiting on active subagent output.
          </Text>
        </section>
      )}

      {(error || actionError) && (
        <Text type="supporting" role="alert" className="activity-error">
          {actionError ?? error}
        </Text>
      )}

      {!snapshot && !error ? (
        <Spinner label="Loading live agents…" />
      ) : !snapshot || visibleAgents.length === 0 ? (
        <Text color="secondary">No {presence} agents in this session.</Text>
      ) : (
        <VStack gap={2} className="activity-list">
          {visibleAgents.map(agent => (
            <AgentCard
              key={agent.nodeId}
              agent={agent}
              sessionId={shown ? sessionId : null}
              previewOpen={previewOpenIds.has(agent.nodeId)}
              onTogglePreview={() => toggleId(setPreviewOpenIds, agent.nodeId)}
              refreshVersion={refreshVersion}
              sampledAt={snapshot.nowMs}
              busyAction={busyByNode[agent.nodeId]}
              detailsOpen={detailsOpenIds.has(agent.nodeId)}
              outputExpanded={outputOpenIds.has(agent.nodeId)}
              showAllOutput={showAllIds.has(agent.nodeId)}
              onToggleDetails={() => toggleId(setDetailsOpenIds, agent.nodeId)}
              onToggleOutput={() => toggleId(setOutputOpenIds, agent.nodeId)}
              onToggleShowAll={() => toggleId(setShowAllIds, agent.nodeId)}
              onOpenSession={onSelectSession}
              onOpenTranscript={openTranscript}
              onDetach={nodeId => void runNodeAction(nodeId, 'detach', async () => {
                const detachedId = await window.omgui.sessionAgentDetach(sessionId, nodeId);
                if (detachedId && canNavigate.current) onSelectSession(detachedId);
              })}
              onStop={nodeId => void runNodeAction(nodeId, 'stop', () => window.omgui.sessionJobStop(sessionId, nodeId))}
            />
          ))}
        </VStack>
      )}

      {transcriptModal && (
        <Dialog
          isOpen
          aria-label={`Agent transcript: ${transcriptModal.title}`}
          width="min(90vw, 48rem)"
          maxHeight="85dvh"
          onOpenChange={open => { if (!open) closeTranscript(); }}
        >
          <DialogHeader
            title={transcriptModal.title}
            onOpenChange={open => { if (!open) closeTranscript(); }}
          />
          <section className="agent-transcript-dialog">
            {transcriptModal.loading ? (
              <Spinner label="Loading transcript…" />
            ) : transcriptModal.error ? (
              <Text role="alert" className="activity-error">{transcriptModal.error}</Text>
            ) : transcriptModal.payload && transcriptModal.payload.transcript.messages.length === 0 ? (
              <Text color="secondary">No transcript messages yet.</Text>
            ) : (
              transcriptModal.payload?.transcript.messages.map((message, index, messages) => (
                <VStack key={message.id} gap={1}>
                  <Text type="label" color="secondary">
                    {message.role}
                  </Text>
                  <MessageContent
                    role={message.role}
                    text={message.text}
                    sessionId={message.role === 'assistant' ? sessionId : undefined}
                    activity={message.activity}
                    autoExpandPreview={isLatestNotice(messages, index)}
                    working={transcriptModal.payload?.transcript.working}
                  />
                </VStack>
              ))
            )}
          </section>
        </Dialog>
      )}
    </section>
  );
}

function JobCard({
  sessionId,
  job,
  sampledAt,
  stopping,
  expanded,
  showAllOutput,
  onToggleExpand,
  onToggleShowAll,
  onStop,
}: {
  sessionId: string;
  job: BackgroundJobItem;
  sampledAt: number;
  stopping: boolean;
  expanded: boolean;
  showAllOutput: boolean;
  onToggleExpand: () => void;
  onToggleShowAll: () => void;
  onStop: (nodeId: number) => void;
}) {
  return (
    <Card className="activity-card" data-wait-blocked={job.waitingOn ? 'true' : undefined}>
      <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
        <StackItem size="fill">
          <Text weight="semibold" maxLines={2} className="activity-title">
            {job.title}
          </Text>
        </StackItem>
        <HStack gap={2} wrap="wrap" vAlign="center">
          <Text type="supporting" className={toneClassName(job.tone)}>
            {job.statusLabel}
          </Text>
          {job.waitingOn && (
            <Text type="supporting" className="activity-tone-warn">
              Wait-blocked
            </Text>
          )}
          {job.detached && (
            <Text type="supporting" color="secondary">
              Detached
            </Text>
          )}
          {job.exitCode !== undefined && (
            <Text type="supporting" color="secondary">
              exit {job.exitCode}
            </Text>
          )}
          {job.elapsedMs !== undefined && (
            <Elapsed elapsedMs={job.elapsedMs} sampledAt={sampledAt} running={job.running} />
          )}
          {job.canStop && (
            <Button
              size="sm"
              variant="destructive"
              label={stopping ? 'Cancelling…' : 'Cancel'}
              isDisabled={stopping}
              onClick={() => onStop(job.nodeId)}
            />
          )}
        </HStack>
      </HStack>

      <OutputSection
        output={job.output}
        preview={job.outputPreview}
        shell
        expanded={expanded}
        sessionId={sessionId}
        fullOutput={job.fullOutput}
        showAll={showAllOutput}
        onToggleExpand={onToggleExpand}
        onToggleShowAll={onToggleShowAll}
      />
    </Card>
  );
}

interface BackgroundJobsProps {
  sessionId: string | null;
  shown: boolean;
}

export function BackgroundJobsPanel(props: BackgroundJobsProps) {
  return <BackgroundJobsContent key={props.sessionId ?? ''} {...props} />;
}

function BackgroundJobsContent({sessionId, shown}: BackgroundJobsProps) {
  const {current: {snapshot, error}, refresh} = useSessionActivity(sessionId, shown, false);
  const [expandedIds, setExpandedIds] = useState<ReadonlySet<number>>(() => new Set());
  const [showAllIds, setShowAllIds] = useState<ReadonlySet<number>>(() => new Set());
  const [stoppingIds, setStoppingIds] = useState<ReadonlySet<number>>(() => new Set());
  const [actionError, setActionError] = useState<string>();

  const stopJob = async (nodeId: number) => {
    if (!sessionId) return;
    setActionError(undefined);
    setStoppingIds(prev => new Set(prev).add(nodeId));
    try {
      await window.omgui.sessionJobStop(sessionId, nodeId);
      refresh();
    } catch (cause) {
      setActionError(errorMessage(cause));
    } finally {
      setStoppingIds(prev => {
        const next = new Set(prev);
        next.delete(nodeId);
        return next;
      });
    }
  };

  if (!sessionId) {
    return (
      <section className="activity-tile" aria-label="Background Jobs">
        <Heading level={2}>Background Jobs</Heading>
        <Text color="secondary">Select a session to monitor background shell jobs.</Text>
      </section>
    );
  }

  const jobs = snapshot?.jobs ?? [];
  const running = runningJobCount(jobs);

  return (
    <section className="activity-tile" aria-label="Background Jobs">
      <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
        <HStack gap={2} vAlign="center">
          <Heading level={2}>Background Jobs</Heading>
          {running > 0 && (
            <HStack gap={1} vAlign="center">
              <Badge label={running} variant="neutral" />
              <Text type="supporting" color="secondary">running</Text>
            </HStack>
          )}
        </HStack>
        <Button size="sm" variant="ghost" label="Refresh" onClick={refresh} />
      </HStack>

      {snapshot?.waitBlocked && (
        <section className="activity-wait-banner" role="status">
          <Text type="supporting" className="activity-tone-warn">
            Current turn is wait-blocked by background work.
          </Text>
        </section>
      )}

      {(error || actionError) && (
        <Text type="supporting" role="alert" className="activity-error">
          {actionError ?? error}
        </Text>
      )}

      {!snapshot && !error ? (
        <Spinner label="Loading background jobs…" />
      ) : !snapshot || jobs.length === 0 ? (
        <Text color="secondary">No background jobs in this session.</Text>
      ) : (
        <VStack gap={2} className="activity-list">
          {jobs.map(job => (
            <JobCard
              key={job.nodeId}
              sessionId={sessionId}
              job={job}
              sampledAt={snapshot.nowMs}
              stopping={stoppingIds.has(job.nodeId)}
              expanded={expandedIds.has(job.nodeId)}
              showAllOutput={showAllIds.has(job.nodeId)}
              onToggleExpand={() => toggleId(setExpandedIds, job.nodeId)}
              onToggleShowAll={() => toggleId(setShowAllIds, job.nodeId)}
              onStop={nodeId => void stopJob(nodeId)}
            />
          ))}
        </VStack>
      )}
    </section>
  );
}
