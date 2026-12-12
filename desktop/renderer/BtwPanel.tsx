import {useRef, useState} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {Card} from '@astryxdesign/core/Card';
import {HStack, StackItem, VStack} from '@astryxdesign/core/Layout';
import {Markdown} from '@astryxdesign/core/Markdown';
import {Spinner} from '@astryxdesign/core/Spinner';
import {Heading, Text} from '@astryxdesign/core/Text';
import {TextInput} from '@astryxdesign/core/TextInput';
import type {BtwRecord, BtwSnapshot} from '../shared/sessionActivity';
import {
  btwUnavailableMessage,
  canAskBtw,
  errorMessage,
  isBtwBusy,
  isBtwRecordRunning,
  upsertBtwRecord,
  useSessionSnapshot,
} from './sessionActivityModel';
import './sessionActivity.css';

const loadBtw = (id: string) => window.omgui.sessionBtw(id);

function pollBtw(snapshot: BtwSnapshot | undefined): number | undefined {
  // Side-question deltas and history are in-memory rather than journal changes.
  if (snapshot?.available && snapshot.bound) return isBtwBusy(snapshot) ? 350 : 1_800;
}

interface SideQuestionsProps {
  sessionId: string | null;
  shown: boolean;
}

export function SideQuestionsPanel(props: SideQuestionsProps) {
  return <SideQuestionsContent key={props.sessionId ?? ''} {...props} />;
}

function SideQuestionsContent({sessionId, shown}: SideQuestionsProps) {
  const {current, refresh, updateSnapshot} =
    useSessionSnapshot(sessionId, shown, loadBtw, 'selected', pollBtw);
  const [question, setQuestion] = useState('');
  const [followUps, setFollowUps] = useState<Readonly<Record<string, string>>>({});
  const [askingTarget, setAskingTarget] = useState<string>();
  const [cancellingId, setCancellingId] = useState<string>();
  const [actionError, setActionError] = useState<string>();
  const asking = useRef(false);

  const askQuestion = async (prompt: string, recordId: string | null) => {
    if (!sessionId || asking.current || isBtwBusy(current.snapshot) || !canAskBtw(current.snapshot, prompt)) return;
    asking.current = true;
    const targetKey = recordId ?? '__root__';
    setActionError(undefined);
    setAskingTarget(targetKey);
    try {
      const record = await window.omgui.sessionBtwAsk(sessionId, prompt.trim(), recordId);
      if (recordId === null) {
        setQuestion('');
      } else {
        setFollowUps(prev => {
          const next = {...prev};
          delete next[recordId];
          return next;
        });
      }
      updateSnapshot(snapshot => {
        const records = upsertBtwRecord(snapshot.records, record);
        return {...snapshot, records, running: records.some(isBtwRecordRunning)};
      });
    } catch (cause) {
      setActionError(errorMessage(cause));
    } finally {
      asking.current = false;
      setAskingTarget(undefined);
    }
  };

  const cancelRecord = async (record: BtwRecord) => {
    if (!sessionId) return;
    setActionError(undefined);
    setCancellingId(record.id);
    try {
      await window.omgui.sessionBtwCancel(sessionId, record.id);
      refresh();
    } catch (cause) {
      setActionError(errorMessage(cause));
    } finally {
      setCancellingId(undefined);
    }
  };

  if (!sessionId) {
    return (
      <section className="activity-tile" aria-label="Side questions">
        <Heading level={2}>Side questions</Heading>
        <Text color="secondary">Select a session to ask side questions.</Text>
      </section>
    );
  }

  const snapshot = current.snapshot;
  const ready = Boolean(snapshot?.available && snapshot?.bound);
  const busy = askingTarget !== undefined || isBtwBusy(snapshot);
  const unavailableNote = btwUnavailableMessage(snapshot);
  const records = snapshot?.records ?? [];

  return (
    <section className="activity-tile" aria-label="Side questions">
      <HStack gap={2} wrap="wrap" vAlign="center" hAlign="between">
        <Heading level={2}>Side questions</Heading>
        <Button size="sm" variant="ghost" label="Refresh" onClick={refresh} />
      </HStack>

      {(current.error || actionError) && (
        <Text type="supporting" role="alert" className="activity-error">
          {actionError ?? current.error}
        </Text>
      )}

      {!snapshot && !current.error ? (
        <Spinner label="Loading side questions…" />
      ) : !ready ? (
        <Text color="secondary" role="status">
          {unavailableNote}
        </Text>
      ) : (
        <HStack gap={2} vAlign="center">
          <StackItem size="fill">
            <TextInput
              label="Ask a side question"
              isLabelHidden
              placeholder="Ask a side question without interrupting the main turn…"
              width="100%"
              value={question}
              isDisabled={askingTarget === '__root__'}
              onChange={setQuestion}
              onEnter={() => void askQuestion(question, null)}
            />
          </StackItem>
          <Button
            size="sm"
            variant="primary"
            label={askingTarget === '__root__' ? 'Asking…' : 'Ask'}
            isDisabled={busy || !canAskBtw(snapshot, question)}
            onClick={() => void askQuestion(question, null)}
          />
        </HStack>
      )}

      {ready && records.length === 0 && (
        <Text color="secondary">No side questions asked in this session yet.</Text>
      )}

      {records.length > 0 && (
        <VStack gap={2} className="activity-list">
          {records.map(record => {
            const recordRunning = isBtwRecordRunning(record);
            const followUpDraft = followUps[record.id] ?? '';
            const sendingFollowUp = askingTarget === record.id;

            return (
              <Card key={record.id} className="btw-card">
                <HStack gap={2} vAlign="center" hAlign="between">
                  <StackItem size="fill">
                    <Text className="btw-question">{record.question}</Text>
                  </StackItem>
                  {recordRunning && (
                    <Button
                      size="sm"
                      variant="secondary"
                      label={cancellingId === record.id ? 'Cancelling…' : 'Cancel'}
                      isDisabled={cancellingId === record.id}
                      onClick={() => void cancelRecord(record)}
                    />
                  )}
                </HStack>

                {record.answer ? (
                  <section className="btw-answer">
                    <Markdown headingLevelStart={4}>{record.answer}</Markdown>
                  </section>
                ) : record.status === 'running' ? (
                  <Spinner label="Thinking…" />
                ) : null}

                {record.status === 'cancelled' && !record.error && (
                  <Text type="supporting" color="secondary">
                    Cancelled
                  </Text>
                )}

                {record.error && (
                  <Text type="supporting" role="alert" className="activity-error">
                    {record.error}
                  </Text>
                )}

                {record.followUps.length > 0 && (
                  <VStack gap={2} className="btw-followups">
                    {record.followUps.map((turn, index) => (
                      <VStack key={`${record.id}:turn:${index}`} gap={1}>
                        <Text className="btw-question">{turn.question}</Text>
                        {turn.answer ? (
                          <section className="btw-answer">
                            <Markdown headingLevelStart={4}>{turn.answer}</Markdown>
                          </section>
                        ) : turn.status === 'running' ? (
                          <Spinner label="Thinking…" />
                        ) : null}
                        {turn.status === 'cancelled' && !turn.error && (
                          <Text type="supporting" color="secondary">
                            Cancelled
                          </Text>
                        )}
                        {turn.error && (
                          <Text type="supporting" role="alert" className="activity-error">
                            {turn.error}
                          </Text>
                        )}
                      </VStack>
                    ))}
                  </VStack>
                )}

                {ready && !recordRunning && (
                  <HStack gap={2} vAlign="center">
                    <StackItem size="fill">
                      <TextInput
                        label={`Follow-up for ${record.question}`}
                        isLabelHidden
                        placeholder="Ask a follow-up…"
                        width="100%"
                        value={followUpDraft}
                        isDisabled={sendingFollowUp}
                        onChange={value => setFollowUps(prev => ({...prev, [record.id]: value}))}
                        onEnter={() => void askQuestion(followUpDraft, record.id)}
                      />
                    </StackItem>
                    <Button
                      size="sm"
                      variant="secondary"
                      label={sendingFollowUp ? 'Asking…' : 'Ask'}
                      isDisabled={busy || !canAskBtw(snapshot, followUpDraft)}
                      onClick={() => void askQuestion(followUpDraft, record.id)}
                    />
                  </HStack>
                )}
              </Card>
            );
          })}
        </VStack>
      )}
    </section>
  );
}
