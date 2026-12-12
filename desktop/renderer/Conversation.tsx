import {createContext, memo, useCallback, useContext, useEffect, useId, useLayoutEffect, useMemo, useRef, useState, useSyncExternalStore, type KeyboardEvent, type MouseEvent as ReactMouseEvent, type ReactNode, type RefObject, type SVGProps} from 'react';
import {createPortal} from 'react-dom';
import {Button} from '@astryxdesign/core/Button';
import {ChatComposer, ChatLayout, ChatMessage, ChatMessageBubble, ChatMessageList, ChatSystemMessage} from '@astryxdesign/core/Chat';
import {Dialog, DialogHeader} from '@astryxdesign/core/Dialog';
import {useClipboard} from '@astryxdesign/core/hooks';
import {Icon} from '@astryxdesign/core/Icon';
import {HStack, Layout, LayoutContent, LayoutHeader, StackItem, VStack} from '@astryxdesign/core/Layout';
import {Selector} from '@astryxdesign/core/Selector';
import {Spinner} from '@astryxdesign/core/Spinner';
import {Tab, TabList} from '@astryxdesign/core/TabList';
import {Heading, Text} from '@astryxdesign/core/Text';
import {Token} from '@astryxdesign/core/Token';
import {VisuallyHidden} from '@astryxdesign/core/VisuallyHidden';
import type {HarnessChoice, Transcript} from '../shared/api';
import type {BusySendMode} from '../shared/preferences';
import type {ProjectWorkspace} from '../shared/projects';
import type {AgentItem} from '../shared/sessionActivity';
import {describePromptFileType, formatFileSize} from '../shared/promptFiles';
import type {VoiceTurn} from '../shared/voice';
import {MessageContent} from './ConversationContent';
import {DecisionCards} from './DecisionCard';
import {JamProgramReviews} from './JamProgramReviews';
import type {Tile} from '../shared/layout';
import {SessionControls, type ComposerControlAccess} from './SessionControls';
import {LiveVoice} from './LiveVoice';
import {ComposerGlow} from './ComposerGlow';
import type {VoiceSignal} from './voicePeer';
import {createVoiceTranscriptStore, voiceAnchors, type VoiceBlock, type VoiceTranscriptStore} from './liveVoiceTranscript';
import {PastedImage} from './PastedImage';
import {ChatImage} from './ImageInspector';
import {activeImages, addFiles, changeDraftText, hasDraftContent, imageColor, imageTokens, isPngFile, pasteImages, removeFile, removeImage, unavailableOmpSessionCommand, type Draft} from './promptDraft';
import type {DraftStore} from './draftStore';
import {harnessConfigLocation, harnessRecovery} from './harnessRecovery';
import {ComposerTextarea} from './ComposerTextarea';
import {commandSuggestions, completionInsertion, draftModelCommand, draftModelCommands, draftModelSelection,
  modelArgumentSuggestions, modelRoleCommand, sameCompletion, slashCompletion, type CompletionToken} from './composerCompletion';
import {mentionCompletion, mentionTrigger, projectMention, useProjectSuggestions} from './composerMentions';
import {useComposerSuggestions, type ComposerSuggestion} from './ComposerSuggestions';
import './composerSuggestions.css';
import {AttachFiles} from './AttachImages';
import {FolderIcon} from './SidebarIcons';
import {useSessionFeed} from './sessionChanges';
import type {QueuedAction} from './sessionOperations';
import {activityHistory, activityPageStart, createTranscriptStore, isLatestNotice, latestToolIndex, type TranscriptRead, type TranscriptStore} from './transcriptModel';
import {reconcileOutgoing, type Outgoing} from './outgoing';
import {ComposerStatus, Elapsed} from './ComposerStatus';
import {ComposerIcon} from './ComposerIcons';
import {useConversationFind} from './ConversationFind';
import {copyTranscriptMath} from './transcriptMathCopy';
import {errorMessage, useSessionActivity} from './sessionActivityModel';

type Todo = NonNullable<Transcript['todos']>[number];

const todoStatus: Record<Todo['state'], string> = {
  pending: 'Pending',
  in_progress: 'In progress',
  done: 'Done',
  blocked: 'Blocked',
  cancelled: 'Cancelled',
};

const SessionTodos = memo(function SessionTodos({todos}: {todos: Transcript['todos']}) {
  if (!todos?.length) return null;

  const done = todos.reduce((count, todo) => count + Number(todo.state === 'done'), 0);
  return (
    <details className="session-todos" open>
      <summary>
        <Text type="supporting" weight="semibold">Session todos</Text>
        <Text type="supporting" color="secondary"> · {done} of {todos.length} done</Text>
      </summary>
      <ul className="todo-list" aria-label="Session todos" role="list">
        {todos.map(({id, text, state, phase}) => (
          <li key={id}>
            <Text as="p" type="supporting">{text}</Text>
            <Text as="p" type="supporting" color="secondary">
              <Text type="inherit" className="todo-status" data-state={state}>{todoStatus[state]}</Text>
              {phase && <> · Phase: {phase}</>}
            </Text>
          </li>
        ))}
      </ul>
    </details>
  );
});

function useTranscript(id: string | null, revision: number, sending: boolean, store: TranscriptStore) {
  const changes = useSessionFeed();
  const selected = useSyncExternalStore(store.subscribe, store.getSnapshot);
  useLayoutEffect(() => {
    const unsubscribe = changes.subscribeTranscript(store.invalidate);
    return () => {
      unsubscribe();
      store.select(null, 0, false);
    };
  }, [changes, store]);
  useLayoutEffect(() => { store.select(id, revision, sending); }, [id, revision, sending, store]);
  const cached = selected.id === id ? undefined : store.getCached(id, revision);
  const read: TranscriptRead = selected.id === id ? selected : cached ? {...cached, revalidating: true} : {id};
  return {read, retry: store.refresh};
}

type QueuedControls = {
  queued?: ReadonlyMap<string, {draft: Draft; withdrawal?: {action: QueuedAction}}>;
  withdrawQueued: (sessionId: string, rowId: string, action: QueuedAction) => void;
};

function FileChipIcon(props: SVGProps<SVGSVGElement>) {
  return <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="2" strokeLinejoin="round" {...props}>
    <path d="M6 3h8l4 4v14H6z M14 3v5h4" />
  </svg>;
}

function CopyMessageButton({text}: {text: string}) {
  const {copy, isCopied} = useClipboard({announce: 'Message copied'});
  return <Button label="Copy message" size="sm" variant="ghost"
    icon={<Icon icon={isCopied ? 'check' : 'copy'} size="sm" />}
    onClick={() => void copy(text)} />;
}

function PendingMessage({role, text, files, draft, onWithdraw, withdrawing}: Transcript['messages'][number] & {
  draft?: Draft; onWithdraw?: (action: QueuedAction) => void; withdrawing?: boolean;
}) {
  const images = draft && activeImages(draft);
  return (
    <ChatMessage sender="user">
      <ChatMessageBubble className="user-bubble queued-bubble">
        <VStack gap={1}>
          <Text type="supporting" weight="semibold" color="secondary">{role === 'sending' ? 'Sending…' : 'Queued · Not sent yet'}</Text>
          {text && <MessageContent role={role} text={text} />}
          {images && images.length > 0 && <HStack gap={2} wrap="wrap" className="sent-images">
            {images.map(({file, number}) => <ChatImage key={number} name={`Image #${number}`} file={file} />)}
          </HStack>}
          {files && files.length > 0 && <HStack gap={1} wrap="wrap" className="sent-files" aria-label="Attached files">
            {files.map((file, index) => (
              <Token key={`${file.name}:${index}`} size="sm" label={file.name}
                icon={<Icon icon={FileChipIcon} size="sm" />}
                endContent={<Text type="supporting" color="secondary">{file.kind} · {formatFileSize(file.bytes)}</Text>} />
            ))}
          </HStack>}
          {onWithdraw && <HStack gap={1} wrap="wrap">
            <Button label="Edit" aria-label="Edit queued message" size="sm" variant="ghost"
              isDisabled={withdrawing} onClick={() => onWithdraw('edit')} />
            <Button label="Cancel" aria-label="Cancel queued message" size="sm" variant="ghost"
              isDisabled={withdrawing} onClick={() => onWithdraw('cancel')} />
          </HStack>}
        </VStack>
      </ChatMessageBubble>
    </ChatMessage>
  );
}

type SourceMessageProps = Transcript['messages'][number] & {
  sessionId: string; autoExpandPreview: boolean; working: boolean;
};

function ChatSource({anchor, children}: {anchor: string; children: ReactNode}) {
  return <VStack as="section" gap={0} tabIndex={-1} aria-label="Session Activity source"
    data-activity-chat-anchor={anchor} className="transcript-activity-source">{children}</VStack>;
}

const Message = memo(function Message({sessionId, role, text, images, files, activity, autoExpandPreview, working}: SourceMessageProps) {
  if (role === 'user') {
    let parts: ReactNode[] | undefined;
    let numberByIndex: number[] | undefined;
    let end = 0;
    if (images?.length) {
      const numbers = new Set<number>();
      for (const {number, digits, token, start} of imageTokens(text)) {
        if (digits !== String(number)) continue;
        numbers.add(number);
        (parts ??= []).push(text.slice(end, start), <mark key={start} className="composer-image-token"
          data-image-color={imageColor(number)} data-image-number={number}>{token}</mark>);
        end = start + token.length;
      }
      // Files sent from this editor follow first-reference order. If the
      // transcript does not establish a one-to-one mapping, keep native labels.
      if (numbers.size === images.length && images.every(image => image.key)) numberByIndex = [...numbers];
    }
    return (
      <ChatMessage sender="user">
        <ChatMessageBubble className="user-bubble">
          {parts ? <Text as="p" display="block" className="sent-image-text" data-transcript-message="">{parts}{text.slice(end)}</Text>
            : text && <MessageContent role={role} text={text} />}
          {files && files.length > 0 && <HStack gap={1} wrap="wrap" className="sent-files" aria-label="Attached files">
            {files.map((file, index) => (
              <Token key={`${file.name}:${index}`} size="sm" label={file.name}
                icon={<Icon icon={FileChipIcon} size="sm" />}
                endContent={<Text type="supporting" color="secondary">{file.kind} · {formatFileSize(file.bytes)}</Text>} />
            ))}
          </HStack>}
          {images && images.length > 0 && <HStack gap={2} wrap="wrap" vAlign="center" className="sent-images">
            {images.map(({key, label}, index) => {
              if (!key) return <Text key={index}>{label} unavailable</Text>;
              const number = numberByIndex?.[index];
              const name = number === undefined ? label : `Image #${number}`;
              const inspector = <ChatImage key={key} name={name} session={sessionId} imageKey={key} />;
              return number === undefined ? inspector : <VStack key={key} gap={0} className="sent-image-border"
                data-image-color={imageColor(number)} data-image-number={number}>{inspector}</VStack>;
            })}
          </HStack>}
        </ChatMessageBubble>
      </ChatMessage>
    );
  }
  if (role === 'assistant') {
    return <ChatMessage sender="assistant" metadata={text ? <CopyMessageButton text={text} /> : undefined}>
      <MessageContent sessionId={sessionId} role={role} text={text} />
    </ChatMessage>;
  }
  return <MessageContent sessionId={sessionId} role={role} text={text} activity={activity}
    autoExpandPreview={autoExpandPreview} working={working} />;
});

const VoiceMessage = memo(function VoiceMessage({turn}: {turn: VoiceTurn}) {
  const label = <HStack gap={1} vAlign="center">
    <Icon icon="microphone" size="xsm" />
    <Text type="supporting" color="secondary">{turn.role === 'user' ? 'You · Voice' : 'Assistant · Voice'}</Text>
  </HStack>;
  const text = <Text as="p" display="block" className="voice-message-text" color={turn.isFinal ? 'primary' : 'secondary'}
    data-transcript-message="">{turn.text}</Text>;

  return turn.role === 'user'
    ? <ChatMessage sender="user"><ChatMessageBubble className="user-bubble">
        <VStack gap={0}>{label}{text}</VStack>
      </ChatMessageBubble></ChatMessage>
    : <ChatMessage sender="assistant" name={label}
        metadata={turn.isFinal ? <CopyMessageButton text={turn.text} /> : undefined}>{text}</ChatMessage>;
});

const VoiceHistoryBlock = memo(function VoiceHistoryBlock({block}: {block: VoiceBlock}) {
  return <>
    <ChatSystemMessage variant="divider">Live voice started</ChatSystemMessage>
    {block.turns.map(turn => <VoiceMessage key={`${turn.turn}:${turn.role}`} turn={turn} />)}
    {block.ended && <ChatSystemMessage variant="divider">Live voice ended</ChatSystemMessage>}
  </>;
});

function ActivityHistory({messages, start, end, label, sessionId, working, target}: {
  messages: Transcript['messages']; start: number; end: number; label: string; sessionId: string; working: boolean;
  target?: ActivityChatJump;
}) {
  const [open, setOpen] = useState(false);
  useLayoutEffect(() => { if (target) setOpen(true); }, [target]);
  const rows = [];
  if (open) for (let i = start; i < end; i++) {
    const message = messages[i];
    const row = <Message key={message.id} sessionId={sessionId} {...message} autoExpandPreview={false}
      working={working && message.role === 'tool'} />;
    rows.push(target?.anchor === message.id ? <ChatSource key={message.id} anchor={message.id}>{row}</ChatSource> : row);
  }
  return <VStack gap={1} className="transcript-activity">
    <Button label={label} variant="ghost" size="sm" className="transcript-activity-trigger"
      icon={<Icon icon={open ? 'chevronDown' : 'chevronRight'} size="xsm" color="secondary" />}
      aria-expanded={open} onClick={() => setOpen(!open)} />
    {open && <VStack gap={4} paddingInlineStart={2}>{rows}</VStack>}
  </VStack>;
}

interface NewSession {
  harnesses: HarnessChoice[] | null;
  harness: string;
  loadFailed: boolean;
  starting: boolean;
  chooseHarness: (harness: string) => void;
  retryHarnesses: () => void;
  start: (sendDraft: boolean) => void;
  openProjects: () => void;
  workspace?: ProjectWorkspace | null;
  workspaceRevision?: number;
}

const harnessNames: Record<string, string> = {
  'claude-code': 'Claude Code', codex: 'Codex', opencode: 'OpenCode', acp: 'ACP', antigravity: 'Antigravity',
};

function HarnessPicker({harness, harnesses, loadFailed, starting, chooseHarness, retryHarnesses}: NewSession) {
  const [recoveryOpen, setRecoveryOpen] = useState(false);
  const recovery = useMemo(() => harnesses && harnessRecovery(harnesses), [harnesses]);
  const options = useMemo(() => harnesses?.map(({id, unavailableReason}) => ({
    value: id,
    label: harnessNames[id] ?? id,
    disabled: unavailableReason !== null,
    description: unavailableReason === null ? undefined : 'Unavailable',
  })), [harnesses]);
  const checking = harnesses === null && !loadFailed;
  const status = loadFailed ? 'Could not check harnesses.' : checking ? 'Checking harnesses…' : 'No harnesses available.';
  const recoveryRows = recoveryOpen && recovery?.size ? [...recovery] : null;

  return (
    <>
      {options?.length ? (
        <Selector label="Harness" isLabelHidden size="sm" variant="secondary" placement="below"
          containerClassName="composer-harness" options={options} value={harness} isDisabled={starting || !harness}
          placeholder="No available harness" onChange={chooseHarness} />
      ) : (
        <Text role="status" type="supporting" color="secondary" className={loadFailed ? 'harness-warning' : undefined}>{status}</Text>
      )}
      {(recovery?.size || recoveryOpen) ? (
        <Button label="Harness recovery" tooltip="Harness recovery" variant="ghost" size="sm" isIconOnly={Boolean(harness)}
          aria-haspopup="dialog" icon={<Icon icon="warning" size="sm" />} onClick={() => setRecoveryOpen(true)} />
      ) : !options?.length && !checking && (
        <Button label="Retry harnesses" variant="ghost" size="sm" isDisabled={starting} onClick={retryHarnesses} />
      )}
      {recoveryOpen && (
        <Dialog isOpen onOpenChange={setRecoveryOpen} width="min(90vw, 32rem)">
          <DialogHeader title="Harness recovery" onOpenChange={setRecoveryOpen} />
          <VStack gap={3} paddingBlockStart={3} hAlign="start">
            <Button label="Retry harnesses" size="sm" isLoading={checking} isDisabled={starting} onClick={retryHarnesses} />
            {recoveryRows ? (
              <>
                <VStack as="ul" gap={2} className="harness-recovery-list">
                  {recoveryRows.map(([id, {label, reason, action, executableKey}]) => (
                    <VStack as="li" key={id} gap={1}>
                      <Text weight="semibold">{label}</Text>
                      <Text as="p" type="supporting" wordBreak="break-word">{reason}</Text>
                      <Text as="p" type="supporting" color="secondary" wordBreak="break-word">{action}{executableKey &&
                        <> TOML key: <code>{executableKey}</code> under <code>[harness.executables]</code>.</>}</Text>
                    </VStack>
                  ))}
                </VStack>
                {recoveryRows.some(([, row]) => row.executableKey) && (
                  <Text as="p" type="supporting" color="secondary" wordBreak="break-word">
                    {harnessConfigLocation(navigator.platform)} Under <code>[harness.executables]</code>, set the key
                    listed for your harness to its quoted absolute path, or remove the key to use PATH.
                    If creating the file, put <code>version = 1</code> at the top.
                  </Text>
                )}
                <Text as="p" type="supporting" color="secondary">
                  Relaunch OMGUI if you changed PATH itself. Detection does not check model setup or provider sign-in.
                </Text>
              </>
            ) : (
              <Text role="status" type="supporting" color="secondary">
                {options?.length ? 'All harnesses are available.' : status}
              </Text>
            )}
          </VStack>
        </Dialog>
      )}
    </>
  );
}

export interface ActivityChatJump {
  sessionId: string;
  anchor: string;
}

interface ConversationOptions extends QueuedControls {
  id: string | null;
  activityChatJump?: ActivityChatJump;
  title: string;
  project?: string | null;
  openRules: () => void;
  commandSearch: ReactNode;
  onControlAccess?: (access: ComposerControlAccess | undefined) => void;
  openChildSession: (id: string) => void;
  harness?: string | null;
  waiting: boolean;
  drafts: DraftStore;
  updateDraft: (session: string | null, draft: Draft) => void;
  focusRequest: number;
  editor: RefObject<HTMLTextAreaElement | null>;
  revision: number;
  sending: boolean;
  transcripts: TranscriptStore;
  outgoing?: Outgoing[];
  clearOutgoing: (session: string, delivered: Outgoing[]) => void;
  interrupting: boolean;
  reconnecting: boolean;
  sendFeedback?: {message: string; failed?: boolean};
  newSession: NewSession;
  compactNav?: ReactNode;
  compactNew?: ReactNode;
  /** The active profile's topbar button bars, shown in the chat header. */
  topbarControls?: ReactNode;
  /** The active profile's composer button bars, shown with the composer controls. */
  composerControls?: ReactNode;
  busyMessageMode: BusySendMode;
  send: (mode?: BusySendMode, turn?: string) => void;
  sendBlocked: (reason?: string) => void;
  interrupt: () => void;
  reconnect: () => void;
  answer: (decisionId: string, values: string[], reason: string) => Promise<void>;
}

type SessionContextProps = {
  id: string | null;
  title?: ReactNode;
  project?: string | null;
  harness?: string | null;
  context?: Pick<Transcript, 'cwd' | 'branch' | 'mode'>;
  newSession: NewSession;
  canStart: boolean;
  isSummary?: boolean;
};

function SessionContext({id, title, project, harness, context, newSession, canStart, isSummary = false}: SessionContextProps) {
  const projectName = project?.trim() || (id?.startsWith('peer:') ? 'Remote workspace' : id ? 'Local workspace' : 'No project selected');
  const harnessLabel = harness ? (harnessNames[harness] ?? harness) : undefined;
  const modeLabel = context?.mode && context.mode !== 'normal'
    ? (context.mode === 'plan' ? 'Plan mode' : context.mode)
    : undefined;
  const showNewControls = !id && !isSummary;
  const cwd = id ? context?.cwd : showNewControls ? newSession.workspace?.folder : undefined;

  return (
    <VStack gap={1} className="session-context" aria-label="Session context">
      <HStack gap={2} vAlign="center" hAlign="between" wrap="wrap" className="session-context-primary">
        <HStack gap={2} vAlign="center" wrap="wrap" className="session-context-leading">
          <Text type="supporting" color="secondary" maxLines={1} className="session-context-project">{projectName}</Text>
          {title && <Text type="supporting" color="secondary" aria-hidden="true" className="session-context-separator">/</Text>}
          {title}
        </HStack>
        {(showNewControls || harnessLabel || modeLabel) && (
          <HStack gap={2} vAlign="center" wrap="wrap" className="session-context-trailing">
            {showNewControls ? (
              <>
                <HarnessPicker {...newSession} />
                <Button label="Projects" size="sm" variant="ghost" icon={<Icon icon={FolderIcon} size="sm" />}
                  isDisabled={newSession.starting} onClick={newSession.openProjects} />
                <Button label="Start session" tooltip="Start without sending your draft" variant="ghost" size="sm"
                  isDisabled={!canStart && !newSession.starting} isLoading={newSession.starting} onClick={() => newSession.start(false)} />
              </>
            ) : (
              harnessLabel && <Token size="sm" label={harnessLabel} className="session-context-harness" />
            )}
            {modeLabel && <Token size="sm" color={context?.mode === 'plan' ? 'yellow' : 'default'} label={modeLabel} className="session-context-mode" />}
          </HStack>
        )}
      </HStack>
      {cwd && (
        <HStack gap={2} vAlign="center" className="session-context-directory">
          <Icon icon={FolderIcon} size="sm" color="secondary" />
          <Text type="supporting" color="secondary" maxLines={id ? 1 : undefined} wordBreak="break-word"
            className="session-context-folder">{cwd}</Text>
          {context?.branch && <Token size="sm" label={context.branch} className="session-context-branch" />}
        </HStack>
      )}
      {showNewControls && (
        <Text type="supporting" color="secondary">
          {!project ? 'Choose a working folder when you start or send your first message. A project saves its folder for future chats.'
            : newSession.workspace === undefined ? 'Checking the project’s working folder…'
            : newSession.workspace === null ? 'Could not read the project’s working folder.'
            : !newSession.workspace.available ? 'The project’s folder is unavailable. Start or send to review repair options.'
            : 'New chats in this project start in this folder.'}
        </Text>
      )}
    </VStack>
  );
}

type ComposerProps = {
  options: Pick<ConversationOptions, 'id' | 'project' | 'harness' | 'drafts' | 'updateDraft'
    | 'openRules' | 'commandSearch' | 'onControlAccess' | 'sendBlocked' | 'newSession' | 'busyMessageMode' | 'send' | 'interrupt' | 'composerControls'>;
  todos?: Transcript['todos'];
  commands?: Transcript['commands'];
  voice: ReactNode;
  voiceTrigger: ReactNode;
  voiceLabel?: string;
  startedAt?: number;
  simpleWorking: boolean;
  glow: ReactNode;
  cliReady: boolean;
  canStart: boolean;
  onModelReady: (ready: boolean) => void;
  sendBlock?: string;
  feedback?: ConversationOptions['sendFeedback'];
  sending: boolean;
  working: boolean;
  activeTurn?: string;
  canInterrupt: boolean;
  canEscapeInterrupt: boolean;
  status: ReactNode;
  recovery: ReactNode;
  editor: RefObject<HTMLTextAreaElement | null>;
};

function Composer({options, todos, commands, voice, voiceTrigger, voiceLabel, startedAt, simpleWorking, glow, editor, working, activeTurn, cliReady, canStart, onModelReady, sendBlock, feedback, sending, canInterrupt, canEscapeInterrupt, status, recovery}: ComposerProps) {
  const {id, project, harness, drafts, updateDraft, newSession, send, interrupt} = options;
  const isNonlocal = Boolean(id?.startsWith('peer:'));
  const draftSession = useRef(id);
  draftSession.current = id;
  // Only the composer subscribes. Workspace reads the current draft at action time.
  const subscribe = useCallback((notify: () => void) => drafts.subscribe(id, notify), [drafts, id]);
  const getSnapshot = useCallback(() => drafts.getSnapshot(id), [drafts, id]);
  const {draft, error} = useSyncExternalStore(subscribe, getSnapshot);
  type ActiveCompletion = CompletionToken & {kind: 'commands' | 'files'};
  const [completion, setCompletion] = useState<{session: string | null; token: ActiveCompletion} | null>(null);
  const composingCompletion = useRef(false);
  const canMention = !!id && !!project && !isNonlocal;
  const active = completion?.session === id && !isNonlocal ? completion.token : null;
  const effectiveHarness = id ? harness : newSession.harness;
  const ompSession = effectiveHarness === 'omp';
  const [controlAccess, setControlAccess] = useState<ComposerControlAccess>();
  const chatSettings = usePaneSlot();
  const {onControlAccess} = options;
  const publishControls = useCallback((access: ComposerControlAccess | undefined) => {
    setControlAccess(access);
    onControlAccess?.(access);
  }, [onControlAccess]);
  const applicableControls = controlAccess?.session === id && controlAccess.state.harness === effectiveHarness &&
    (id || controlAccess.project === (project ?? null)) ? controlAccess : undefined;
  // Handle /role locally when the running omp version doesn't register it.
  const localRole = Boolean(applicableControls?.state.bound &&
    !commands?.some(command => command.name === 'role' || command.aliases?.includes('role')));
  // Other harnesses offer the commands their session advertises (ACP
  // available_commands_update); omp also gets the app's model controls.
  const availableCommands = useMemo(() => !ompSession ? (id ? commands : undefined)
    : !id ? draftModelCommands
    : localRole ? [...(commands ?? []), modelRoleCommand] : commands, [ompSession, id, localRole, commands]);
  const mentionQuery = active?.kind === 'files' && canMention ? active.query : undefined;
  const commandRows = useMemo(() => {
    if (active?.kind !== 'commands' || !availableCommands) return [];
    if (!active.argument) return commandSuggestions(availableCommands, active.query, ompSession);
    if (!ompSession) return [];
    if (!applicableControls) return [];
    return modelArgumentSuggestions(active, {
      models: applicableControls.state.models, roles: applicableControls.state.roles, efforts: applicableControls.efforts,
    });
  }, [active, availableCommands, applicableControls, ompSession]);
  const fileSuggestions = useProjectSuggestions(id, project, mentionQuery);
  function completionAt(input: HTMLTextAreaElement): ActiveCompletion | null {
    if (isNonlocal || composingCompletion.current || input.ownerDocument.activeElement !== input) return null;
    const {value, selectionStart: start, selectionEnd: end} = input;
    const slash = availableCommands && slashCompletion(value, start, end, availableCommands);
    if (slash) return {...slash, kind: 'commands'};
    const mention = canMention ? mentionCompletion(value, start, end) : null;
    return mention && {...mention, kind: 'files'};
  }
  function readCompletion(input: HTMLTextAreaElement) {
    const token = completionAt(input);
    setCompletion(current => token
      ? current?.session === id && current.token.kind === token.kind && sameCompletion(current.token, token) ? current : {session: id, token}
      : null);
  }
  // setRangeText bypasses React's value tracker. A subsequent native deletion
  // back to the old value can then leave the removed image in the draft.
  function setEditorValue(input: HTMLTextAreaElement, text: string, caret: number) {
    input.value = text;
    input.setSelectionRange(caret, caret);
  }
  function replaceDraftText(input: HTMLTextAreaElement, start: number, end: number, value: string) {
    input.setSelectionRange(start, end);
    // Use Chromium's editor operation so the replacement participates in Undo.
    if (!input.ownerDocument.execCommand('insertText', false, value)) {
      setEditorValue(input, input.value.slice(0, start) + value + input.value.slice(end), start + value.length);
      updateDraft(id, changeDraftText(getSnapshot().draft, input.value));
    }
  }
  function acceptCompletion(row: ComposerSuggestion) {
    const input = editor.current;
    if (!input || !active) return;
    const token = completionAt(input);
    if (!token || token.kind !== active.kind || !sameCompletion(active, token)) return;
    const value = token.kind === 'files' ? projectMention(row.key) : row.label;
    if (!value) return;
    const insert = completionInsertion(input.value, token, value);
    const following = input.value[token.end];
    const end = following === ' ' || following === '\t' ? token.end + 1 : token.end;
    replaceDraftText(input, token.start, end, end === token.end ? insert : insert + following);
    if (token.kind === 'commands' && !token.argument) readCompletion(input);
    else setCompletion(null);
  }
  function startMention() {
    const input = editor.current;
    if (!input) return;
    input.ownerDocument.defaultView?.requestAnimationFrame(() => {
      if (draftSession.current !== id || editor.current !== input) return;
      input.focus({preventScroll: true});
      const {value, selectionStart: start, selectionEnd: end} = input;
      if (!mentionCompletion(value, start, end)) {
        const edit = mentionTrigger(value, start, end);
        replaceDraftText(input, start, end, edit.value);
        input.setSelectionRange(edit.caret, edit.caret);
      }
      readCompletion(input);
    });
  }
  const mentioning = mentionQuery !== undefined;
  const emptyModelArgument = active?.kind === 'commands' && (active.argument === 'model' || active.argument === 'switch') && !active.query;
  const argumentStatus = emptyModelArgument && !commandRows.length
    ? applicableControls?.state.modelUnavailable ?? 'No model choices are available yet. Use the Model picker or try again.'
    : undefined;
  const suggestions = useComposerSuggestions({rows: mentioning ? fileSuggestions.rows : commandRows,
    popup: mentioning ? 'files' : commandRows.length || argumentStatus ? 'commands' : null,
    status: mentioning ? fileSuggestions.status : argumentStatus, accept: acceptCompletion, dismiss: () => setCompletion(null)});
  const acknowledgement = sending ? 'Sending message…' : !feedback?.failed ? feedback?.message : undefined;
  const shortcuts = useId();
  const promptHarness = harness && (id ? harness : harnessNames[harness] ?? harness);
  const canSubmit = hasDraftContent(draft) && !sending && (id !== null || !newSession.starting);
  const images = useMemo(() => activeImages(draft), [draft]);
  const attachedFiles = draft.files;

  const mode = options.busyMessageMode;
  const alternate = mode === 'queue' ? 'steer' : 'queue';
  const busyHelp = `Enter to ${mode}; Ctrl+Enter to ${alternate}. Steer adds to this turn when supported; Queue sends after it ends.`;
  const sendLabel = !working ? 'Send' : mode === 'queue' ? 'Queue' : 'Steer';
  const placeholder = voiceLabel ?? (working ? `${sendLabel} a message…` : promptHarness ? `Ask ${promptHarness} anything…` : 'Ask anything…');
  const stop = working && (
    <Button label="Interrupt" tooltip={canEscapeInterrupt ? 'Interrupt (Esc)' : 'Interrupt'} variant="secondary" size="sm"
      className="composer-stop" isIconOnly isDisabled={!canInterrupt} icon={<ComposerIcon name="stop" />} onClick={() => {
        editor.current?.focus({preventScroll: true});
        interrupt();
      }} />
  );
  function sendDraft(override = false) {
    if (!canSubmit) return;
    editor.current?.focus({preventScroll: true});
    const command = harness === 'omp' && !isNonlocal && unavailableOmpSessionCommand(getSnapshot().draft.text);
    if (command) {
      options.sendBlocked(`${command} is not available in the desktop composer.`);
      return;
    }
    const snapshot = getSnapshot().draft;
    const modelCommand = effectiveHarness === 'omp' && draftModelCommand(snapshot.text);
    if (modelCommand && (!id || (modelCommand === 'role' && localRole))) {
      const pick = applicableControls && draftModelSelection(snapshot.text, {
        models: applicableControls.state.models, roles: applicableControls.state.roles, efforts: applicableControls.efforts,
      });
      if (!applicableControls || !pick || images.length || attachedFiles.length) {
        options.sendBlocked('Choose a listed model, model role or effort, and run this command without attachments.');
      } else {
        void applicableControls.select(pick.kind, pick.value, pick.modelEffort).then(applied => {
          if (!applied) {
            options.sendBlocked('The model selection is not available yet.');
          } else if (draftSession.current === id && getSnapshot().draft === snapshot) {
            options.sendBlocked();
            updateDraft(id, changeDraftText(snapshot, ''));
            setCompletion(null);
          }
        });
      }
      return;
    }
    const blocked = sendBlock ?? (!id && !canStart ? 'Choose a model for the new session first.' : undefined);
    if (blocked) {
      options.sendBlocked(blocked);
      return;
    }
    if (!id) {
      newSession.start(true);
      return;
    }
    const delivery = working ? (override ? alternate : mode) : undefined;
    if (delivery === 'steer' && !activeTurn) {
      options.sendBlocked('Steer is unavailable for this turn. Use Queue to send after it ends.');
      return;
    }
    send(delivery, delivery === 'steer' ? activeTurn : undefined);
  }

  function onEditorKey(event: KeyboardEvent<HTMLTextAreaElement>) {
    if (suggestions.onKeyDown(event)) return;
    if (event.defaultPrevented || event.metaKey || event.altKey || event.shiftKey
      || event.nativeEvent.isComposing || event.nativeEvent.keyCode === 229) return;
    if (event.key === 'Tab' && !event.ctrlKey) {
      const token = completionAt(event.currentTarget);
      if (token?.kind === 'commands' && !token.query && (token.argument === 'model' || token.argument === 'switch')) {
        event.preventDefault();
        readCompletion(event.currentTarget);
        return;
      }
    }
    if (event.key === 'Escape' && !event.ctrlKey && canEscapeInterrupt) {
      event.preventDefault();
      event.stopPropagation();
      if (!event.repeat) interrupt();
      return;
    }
    if (event.key !== 'Enter') return;
    event.preventDefault();
    if (!event.repeat) sendDraft(event.ctrlKey);
  }

  function remove(number: number) {
    const input = editor.current;
    if (!input) return;
    const {selectionStart, selectionEnd, selectionDirection} = input;
    const edit = removeImage(input.value, number, selectionStart, selectionEnd);
    if (!edit) return;
    input.focus({preventScroll: true});
    input.setSelectionRange(edit.start, edit.end);
    // A Chromium editing command keeps deletion/replacement in native undo.
    input.ownerDocument.execCommand(edit.inserted ? 'insertText' : 'delete', false, edit.inserted);
    input.setSelectionRange(edit.selectionStart, edit.selectionEnd, selectionDirection);
    drafts.setError(id, undefined);
  }

  function removeAttachedFile(fileId: number) {
    updateDraft(id, removeFile(getSnapshot().draft, fileId));
    drafts.setError(id, undefined);
  }

  async function attachFiles(selected: File[]): Promise<string | undefined> {
    if (!selected.length) return undefined;
    if (isNonlocal) {
      const message = 'File attachments are only supported in local sessions.';
      drafts.setError(id, message);
      return message;
    }
    const input = editor.current;
    if (!input) return undefined;
    const {value, selectionStart: start, selectionEnd: end} = input;
    const classified = await Promise.all(selected.map(async file => ({file, isPng: await isPngFile(file)})));
    if (draftSession.current !== id || editor.current !== input) return 'The conversation changed. Attach the files again.';
    const pngs = classified.filter(entry => entry.isPng).map(entry => entry.file);
    const others = classified.filter(entry => !entry.isPng).map(entry => entry.file);
    const currentDraft = getSnapshot().draft;
    if (pngs.length && (value !== input.value || start !== input.selectionStart || end !== input.selectionEnd)) {
      const message = 'The draft or selection changed. Attach the images again.';
      drafts.setError(id, message);
      return message;
    }
    const imageResult = pngs.length ? pasteImages(currentDraft, pngs, start, end) : {draft: currentDraft, inserted: ''};
    if (imageResult.warning || !imageResult.draft) {
      drafts.setError(id, imageResult.warning);
      return imageResult.warning;
    }
    const fileResult = others.length ? addFiles(imageResult.draft, others) : {draft: imageResult.draft};
    if (fileResult.warning || !fileResult.draft) {
      drafts.setError(id, fileResult.warning);
      return fileResult.warning;
    }
    drafts.setError(id, undefined);
    input.focus({preventScroll: true});
    if (imageResult.inserted && !input.ownerDocument.execCommand('insertText', false, imageResult.inserted)) {
      setEditorValue(input, fileResult.draft.text, start + imageResult.inserted.length);
    }
    updateDraft(id, fileResult.draft);
    return undefined;
  }

  return (
    <VStack gap={2} className="composer-area">
      {id && <SessionTodos key={id} todos={todos} />}
      {error && <Text role="alert" type="supporting" className="action-error">{error}</Text>}
      {recovery}
      {voice}
      {!sending && feedback?.failed && <Text role="alert" type="supporting" className="action-error">{feedback.message}</Text>}
      <HStack gap={1} vAlign="center" wrap="wrap" role="group" aria-label="Chat controls" className="composer-toolbar">
        {startedAt !== undefined && <HStack gap={0} className="composer-activity">
          <Spinner size="md" aria-label="Working" />
        </HStack>}
        <HStack ref={chatSettings.attach} gap={0} className="session-settings-slot" />
        <HStack gap={1} vAlign="center" className="composer-tools">
          {voiceLabel && stop}
          <Button label="Rules" tooltip="Inspect instruction sources and rule settings" size="sm" variant="ghost" onClick={options.openRules} />
          {options.commandSearch}
        </HStack>
      </HStack>
      <ChatComposer
        onSubmit={() => sendDraft()}
        value={draft.text}
        density="compact"
        elevation="none"
        className="conversation-composer"
        input={
          <VStack gap={2}>
            {glow}
            {!simpleWorking && status}
            <VisuallyHidden role="status">{acknowledgement}</VisuallyHidden>
            {acknowledgement && <Text type="supporting" aria-hidden="true">{acknowledgement}</Text>}
            {images.length > 0 && <HStack gap={2} wrap="wrap" className="composer-images" role="group" aria-label="Pasted images">
              {images.map(({file, number}) => <PastedImage key={number} file={file} number={number} remove={() => remove(number)} />)}
            </HStack>}
            {attachedFiles.length > 0 && <VStack gap={1} className="composer-files">
              <HStack gap={2} wrap="wrap" role="group" aria-label="Attached files">
                {attachedFiles.map(({id: fileId, file}) => (
                  <Token
                    key={fileId}
                    size="sm"
                    label={file.name}
                    icon={<Icon icon={FileChipIcon} size="sm" />}
                    endContent={<Text type="supporting" color="secondary">{describePromptFileType(file.name)} · {formatFileSize(file.size)}</Text>}
                    onRemove={() => removeAttachedFile(fileId)}
                  />
                ))}
              </HStack>
              <Text type="supporting" color="secondary">
                Documents and binary files are shared as local file references; the harness reads them using its tools and permissions.
              </Text>
            </VStack>}
            <div className="composer-suggestion-anchor">
              {suggestions.listbox}
              <ComposerTextarea
                ref={editor}
                aria-label="Message"
                aria-autocomplete={suggestions.controls ? 'list' : undefined}
                aria-controls={suggestions.controls}
                aria-activedescendant={suggestions.activeDescendant}
                aria-describedby={shortcuts}
                aria-keyshortcuts={canEscapeInterrupt ? 'Enter Control+Enter Shift+Enter Escape' : canSubmit ? 'Enter Control+Enter Shift+Enter' : undefined}
                className="composer-input"
                placeholder={placeholder}
                enterKeyHint="send"
                rows={1}
                value={draft.text}
                onChange={event => {
                  updateDraft(id, changeDraftText(getSnapshot().draft, event.currentTarget.value));
                  readCompletion(event.currentTarget);
                }}
                onFocus={event => readCompletion(event.currentTarget)}
                onSelect={event => readCompletion(event.currentTarget)}
                onBlur={() => {
                  composingCompletion.current = false;
                  setCompletion(null);
                }}
                onCompositionStart={() => {
                  composingCompletion.current = true;
                  setCompletion(null);
                }}
                onCompositionEnd={event => {
                  composingCompletion.current = false;
                  readCompletion(event.currentTarget);
                }}
                onPaste={event => {
                  const files = Array.from(event.clipboardData.files);
                  if (!files.length) return; // Ordinary clipboard text stays native.
                  event.preventDefault();
                  void attachFiles(files);
                }}
                onKeyDown={onEditorKey}
              />
            </div>
          </VStack>
        }
        footerActions={(
          <>
            <AttachFiles isNonlocal={isNonlocal} insert={attachFiles} mention={canMention ? startMention : undefined} />
            <SessionControls session={id} harness={id ? harness ?? null : newSession.harness || null}
              project={project ?? null} onControlAccess={publishControls}
              workspaceRevision={id ? undefined : newSession.workspaceRevision}
              onModelReady={onModelReady} chooseProjectModel={!id && cliReady ? () => newSession.start(false) : undefined}
              settingsHost={chatSettings.host} />
            {options.composerControls}
            <VisuallyHidden id={shortcuts}>Shift+Enter for a new line. While working, {busyHelp}</VisuallyHidden>
          </>
        )}
        sendButton={<HStack gap={3} vAlign="center" wrap="wrap" className="composer-send-actions">
          {voiceTrigger}
          {!voiceLabel && <>
            {simpleWorking && status}
            {!simpleWorking && startedAt !== undefined && <Elapsed key={startedAt} startedAt={startedAt} />}
            {stop}
          </>}
          {((!working && !voiceLabel) || hasDraftContent(draft)) &&
            <Button label={sendLabel} tooltip={working ? busyHelp : 'Send'} variant="primary" type="button"
              data-omgui-recipe="button.accent" size="sm" isIconOnly={!working}
              isDisabled={!canSubmit} icon={<Icon icon="arrowUp" size="sm" />} onClick={() => sendDraft()} />}
        </HStack>}
      />
    </VStack>
  );
}

function ReadError({message, retry}: {message: string; retry: () => void}) {
  return (
    <HStack gap={2} vAlign="center" hAlign="between" wrap="wrap" className="transcript-error">
      <Text role="alert" type="supporting">Could not load the conversation. {message} Retrying automatically.</Text>
      <Button label="Retry conversation" size="sm" variant="secondary" onClick={retry} />
    </HStack>
  );
}

// Match ChatLayout's default threshold for resuming follow at the bottom.
const followThreshold = 10;

function isNearBottom(scroller: HTMLElement) {
  return scroller.scrollHeight - scroller.clientHeight - scroller.scrollTop <= followThreshold;
}

const messagePageSize = 32;
type ReadingPosition = {first: number; top: number};
type PrependMode = 'page' | 'fill' | 'all' | 'home';
type PrependAnchor = 'top' | 'bottom' | {bottomOffset: number; row: Element | null; top: number};
type RestoreInput = {mode: Exclude<PrependMode, 'fill'>} | {pixels: number};

function isNearHistoryEdge(scroller: HTMLElement) {
  return scroller.scrollTop <= scroller.clientHeight / 2;
}

function visibleRow(scroller: HTMLElement, button: HTMLButtonElement | null) {
  const first = button?.nextElementSibling ?? null;
  if (!first || !button?.parentElement) return null;
  const viewportTop = scroller.getBoundingClientRect().top + scroller.clientTop;
  if (first.getBoundingClientRect().bottom > viewportTop) return first;
  // Find the visible anchor without walking all the rendered rows when
  // Find reveals the remaining history from well below the boundary.
  const rows = button.parentElement.children;
  let lo = 0;
  let hi = rows.length - 1;
  while (lo < hi) {
    const middle = (lo + hi) >>> 1;
    if (rows[middle].getBoundingClientRect().bottom > viewportTop) hi = middle;
    else lo = middle + 1;
  }
  return rows[lo];
}

function afterScrollFrame(scroller: HTMLElement, run: () => void, afterGrowth = false) {
  const view = scroller.ownerDocument.defaultView!;
  const observer = new view.ResizeObserver(() => {
    if (!scroller.clientHeight) return;
    observer.disconnect();
    run();
  });
  // Astryx can jump in its mount rAF or its content ResizeObserver.
  // Write after both, so Astryx sees the upward move before its next spring tick.
  let frame = view.requestAnimationFrame(() => {
    if (afterGrowth) frame = view.requestAnimationFrame(() => observer.observe(scroller));
    else observer.observe(scroller);
  });
  return () => {
    view.cancelAnimationFrame(frame);
    observer.disconnect();
  };
}

function useTranscriptScroll(id: string | null, ready: boolean, hasComposer: boolean,
  positions: Map<string, ReadingPosition>, messages: Transcript['messages'] | undefined,
  jump?: ActivityChatJump, jumpIndex = -1) {
  const ref = useRef<HTMLDivElement>(null);
  const transcript = useRef<HTMLDivElement>(null);
  const followingRef = useRef(true);
  const restoringRef = useRef(false);
  const lastTopRef = useRef(0);
  const viewportHeight = useRef(0);
  const composerAttachedRef = useRef<{id: string | null; ready: boolean; hasComposer: boolean} | null>(null);
  // Conversation is keyed by session. Start at the latest page on first
  // delivery, then keep that boundary stable as the live turn grows.
  const [start, setStart] = useState(() => id ? positions.get(id)?.first : undefined);
  const count = messages?.length ?? 0;
  const first = messages ? activityPageStart(messages, Math.min(start ?? Infinity, Math.max(0, count - messagePageSize))) : 0;
  if (count && start !== first) setStart(first);
  const firstRef = useRef(first);
  const earlier = useRef<HTMLButtonElement>(null);
  const anchorRef = useRef<PrependAnchor | undefined>(undefined);
  const afterRestore = useRef<RestoreInput | undefined>(undefined);

  const prepend = useCallback((mode: PrependMode) => {
    const scroller = ref.current;
    if (!scroller?.clientHeight) return;
    if (restoringRef.current) {
      if (mode !== 'fill' && (mode !== 'page' || !afterRestore.current || 'pixels' in afterRestore.current)) {
        afterRestore.current = {mode};
      }
      return;
    }
    const onePage = mode === 'page' || mode === 'fill';
    if (!firstRef.current || (onePage && anchorRef.current !== undefined)) return;
    if (mode === 'home') {
      anchorRef.current = 'top';
    } else if (mode === 'fill') {
      anchorRef.current = 'bottom';
    } else {
      const row = visibleRow(scroller, earlier.current);
      anchorRef.current = {bottomOffset: scroller.scrollHeight - scroller.scrollTop, row, top: row?.getBoundingClientRect().top ?? 0};
    }
    setStart(onePage ? Math.max(0, firstRef.current - messagePageSize) : 0);
  }, []);
  const fillHistory = useCallback(() => {
    if (!firstRef.current) return;
    const scroller = ref.current;
    if (scroller?.clientHeight && followingRef.current && !restoringRef.current &&
        scroller.scrollHeight - scroller.clientHeight <= followThreshold &&
        scroller.ownerDocument.activeElement !== earlier.current) prepend('fill');
  }, [prepend]);
  const queueUp = useCallback((pixels: number) => {
    const requested = afterRestore.current;
    if (!requested) afterRestore.current = {pixels};
    else if ('pixels' in requested) requested.pixels += pixels;
  }, []);
  const upwardInput = useCallback((pixels: number) => {
    const scroller = ref.current;
    if (!scroller?.clientHeight) return false;
    if (restoringRef.current) {
      queueUp(pixels);
      return true;
    }
    // Let native scrolling operate normally except at the boundary where it
    // cannot generate a scroll event.
    if (!firstRef.current || scroller.scrollTop >= 1) return false;
    prepend('page');
    return true;
  }, [prepend, queueUp]);
  const revealHistory = useCallback(() => prepend('all'), [prepend]);
  const showEarlier = useCallback(() => {
    transcript.current?.focus({preventScroll: true});
    prepend('page');
  }, [prepend]);
  const onTranscriptClick = useCallback((event: ReactMouseEvent<HTMLElement>) => {
    const doc = event.currentTarget.ownerDocument;
    if (doc.activeElement === doc.body && doc.getSelection()?.isCollapsed &&
        !(event.target as Element).closest('.composer-area, button, a, input, textarea, dialog')) {
      transcript.current?.focus({preventScroll: true});
    }
  }, []);
  const onTranscriptKeyDown = useCallback((event: KeyboardEvent<HTMLDivElement>) => {
    if ((!firstRef.current && !restoringRef.current) || event.defaultPrevented || event.shiftKey || event.altKey || event.metaKey ||
        (event.target !== event.currentTarget && event.target !== earlier.current)) return;
    if (event.key === 'Home') {
      event.preventDefault();
      event.currentTarget.focus({preventScroll: true});
      prepend('home');
    } else if (!event.ctrlKey && (event.key === 'PageUp' || event.key === 'ArrowUp')) {
      if (event.target === earlier.current) event.currentTarget.focus({preventScroll: true});
      const pixels = event.key === 'PageUp' ? (ref.current?.clientHeight ?? 0) * 0.875 : 40;
      if (upwardInput(pixels)) event.preventDefault();
    }
  }, [prepend, upwardInput]);

  useLayoutEffect(() => {
    firstRef.current = first;
    const scroller = ref.current;
    const anchor = anchorRef.current;
    if (!scroller || anchor === undefined) return;
    anchorRef.current = undefined;
    const rememberAnchor = () => {
      lastTopRef.current = scroller.scrollTop;
      if (id && !followingRef.current) positions.set(id, {first, top: scroller.scrollTop});
    };
    if (anchor === 'top') {
      const goHome = () => {
        scroller.scrollTop = 0;
        followingRef.current = false;
        rememberAnchor();
      };
      const waitForGrowth = followingRef.current && scroller.scrollTop === 0;
      goHome();
      if (waitForGrowth) {
        // With no upward movement yet, Astryx can still be following. Give
        // growth from this commit time to produce a real scroll to interrupt.
        return afterScrollFrame(scroller, goHome, true);
      }
    } else {
      // Anchor to a surviving row rather than to growth at the other end
      // of the transcript (a streaming reply can resize in the same commit).
      if (anchor === 'bottom') scroller.scrollTop = scroller.scrollHeight;
      else if (anchor.row?.isConnected) {
        const shift = anchor.row.getBoundingClientRect().top - anchor.top;
        scroller.scrollTop += shift;
      } else scroller.scrollTop = scroller.scrollHeight - anchor.bottomOffset;
      rememberAnchor();
    }
    if (anchor === 'bottom' && first) {
      // A flexed message list can stay the same height after a short page
      // is added. Recheck after the commit even without a resize notification.
      const view = scroller.ownerDocument.defaultView!;
      const frame = view.requestAnimationFrame(fillHistory);
      return () => view.cancelAnimationFrame(frame);
    }
  }, [first, id, positions, fillHistory]);

  const completedJump = useRef<ActivityChatJump>(undefined);
  useLayoutEffect(() => {
    const scroller = ref.current;
    if (!ready || !id || !scroller || !jump || jumpIndex < 0 || completedJump.current === jump) return;
    if (first > jumpIndex) {
      setStart(jumpIndex);
      return;
    }
    // Let ChatLayout finish its mount/fill restore before positioning the requested row.
    return afterScrollFrame(scroller, () => {
      const target = transcript.current?.querySelector<HTMLElement>(
        `[data-activity-chat-anchor="${CSS.escape(jump.anchor)}"]`);
      if (!target) return;
      completedJump.current = jump;
      restoringRef.current = false;
      afterRestore.current = undefined;
      followingRef.current = false;
      target.scrollIntoView({block: 'center', inline: 'nearest', behavior: 'instant'});
      target.focus({preventScroll: true});
      lastTopRef.current = scroller.scrollTop;
      positions.set(id, {first, top: scroller.scrollTop});
    }, true);
  }, [id, ready, first, jump, jumpIndex, positions]);

  useEffect(() => {
    const scroller = ref.current;
    if (!id || !ready || !scroller) return;
    const saved = positions.get(id);
    lastTopRef.current = scroller.scrollTop;
    followingRef.current = saved === undefined;
    restoringRef.current = true;
    const view = scroller.ownerDocument.defaultView!;
    let stopRestore: (() => void) | undefined;
    let focusingEarlier = false;
    let touch: {x: number; y: number} | undefined;
    let queuedGesture = false;
    const preserveButtonFocus = (event: FocusEvent) => {
      // Blink can deliver the focus-induced scroll after the next rAF.
      focusingEarlier = event.target === earlier.current;
    };
    const clearButtonFocusScroll = () => { focusingEarlier = false; };
    const remember = () => {
      const {clientHeight, scrollTop} = scroller;
      if (!clientHeight) return;
      const movement = scrollTop - lastTopRef.current;
      if (!movement) return;
      const bottom = scroller.scrollHeight - clientHeight;
      // Blink can clamp the offset when the pane grows, then deliver scroll
      // after the draft has already reflowed and opened a new gap below it.
      const clamped = followingRef.current && viewportHeight.current > 0 && clientHeight > viewportHeight.current &&
        lastTopRef.current > bottom;
      lastTopRef.current = scrollTop;
      if (clamped) return;
      const remaining = bottom - scrollTop;
      const movedTowardHistory = movement < 0 && !focusingEarlier && remaining >= 1;
      clearButtonFocusScroll();
      if (restoringRef.current) {
        if (movedTowardHistory && !queuedGesture) queueUp(-movement);
        return;
      }
      const towardHistory = firstRef.current > 0 && movedTowardHistory && isNearHistoryEdge(scroller);
      if (remaining <= followThreshold && !towardHistory) {
        positions.delete(id);
        followingRef.current = true;
      } else if (movement < 0 || !followingRef.current) {
        // Don't save intermediate positions while Astryx is following new content.
        positions.set(id, {first: firstRef.current, top: scrollTop});
        followingRef.current = false;
        if (towardHistory) prepend('page');
      }
    };
    const overHistory = (event: Event) =>
      !(event.target as Element).closest('.composer-area, dialog, .transcript-activity-preview');
    const requestUp = (pixels: number) => {
      clearButtonFocusScroll();
      if (restoringRef.current) queuedGesture = true;
      upwardInput(pixels);
    };
    const onWheel = (event: WheelEvent) => {
      if (!firstRef.current && !restoringRef.current) return;
      const unit = event.deltaMode === 1 ? 40 : event.deltaMode === 2 ? scroller.clientHeight : 1;
      if (!event.ctrlKey && event.deltaY < 0 &&
          -event.deltaY >= Math.abs(event.deltaX) && overHistory(event)) requestUp(-event.deltaY * unit);
    };
    const onTouchStart = (event: TouchEvent) => {
      touch = undefined;
      if ((firstRef.current || restoringRef.current) && event.touches.length === 1 && overHistory(event)) {
        const point = event.touches[0];
        touch = {x: point.clientX, y: point.clientY};
      }
    };
    const onTouchMove = (event: TouchEvent) => {
      if (!touch || event.touches.length !== 1) return;
      const {clientX: x, clientY: y} = event.touches[0];
      if (y - touch.y > Math.abs(x - touch.x)) requestUp(y - touch.y);
      touch.x = x;
      touch.y = y;
    };
    const jumpToLatest = (event: MouseEvent) => {
      if (!(event.target as Element).closest('.astryx-chat-layout-scroll-button button')) return;
      // A switch during Astryx's jump animation should still return to latest.
      stopRestore?.();
      stopRestore = undefined;
      restoringRef.current = false;
      afterRestore.current = undefined;
      positions.delete(id);
      followingRef.current = true;
      lastTopRef.current = scroller.scrollTop;
    };
    stopRestore = afterScrollFrame(scroller, () => {
      if (!restoringRef.current) return;
      const requested = afterRestore.current;
      afterRestore.current = undefined;
      const up = requested && 'pixels' in requested ? requested.pixels : 0;
      const home = requested && 'mode' in requested && requested.mode === 'home';
      if (saved || up || home) {
        const top = home ? 0 : (saved?.top ?? scroller.scrollHeight - scroller.clientHeight) - up;
        scroller.scrollTo({top, behavior: 'instant'});
      }
      lastTopRef.current = scroller.scrollTop;
      restoringRef.current = false;
      if (saved || ((up || home) && !isNearBottom(scroller))) {
        followingRef.current = false;
        positions.set(id, {first: firstRef.current, top: scroller.scrollTop});
      }
      if (requested) {
        if ('mode' in requested) prepend(requested.mode);
        else if (isNearHistoryEdge(scroller)) prepend('page');
      } else {
        fillHistory();
      }
    });
    scroller.addEventListener('scroll', remember, {passive: true});
    scroller.addEventListener('focusin', preserveButtonFocus);
    scroller.addEventListener('focusout', clearButtonFocusScroll);
    scroller.addEventListener('pointerdown', clearButtonFocusScroll, {passive: true});
    scroller.addEventListener('wheel', onWheel, {passive: true});
    scroller.addEventListener('touchstart', onTouchStart, {passive: true});
    scroller.addEventListener('touchmove', onTouchMove, {passive: true});
    scroller.addEventListener('click', jumpToLatest, true);
    return () => {
      stopRestore?.();
      restoringRef.current = false;
      afterRestore.current = undefined;
      scroller.removeEventListener('scroll', remember);
      scroller.removeEventListener('focusin', preserveButtonFocus);
      scroller.removeEventListener('focusout', clearButtonFocusScroll);
      scroller.removeEventListener('pointerdown', clearButtonFocusScroll);
      scroller.removeEventListener('wheel', onWheel);
      scroller.removeEventListener('touchstart', onTouchStart);
      scroller.removeEventListener('touchmove', onTouchMove);
      scroller.removeEventListener('click', jumpToLatest, true);
    };
  }, [id, ready, positions, prepend, upwardInput, queueUp, fillHistory]);

  const hasEarlier = first > 0;
  useEffect(() => {
    const scroller = ref.current;
    const list = transcript.current;
    if (!ready || !hasEarlier || !scroller || !list) return;
    const observer = new ResizeObserver(fillHistory);
    observer.observe(scroller);
    observer.observe(list);
    return () => observer.disconnect();
  }, [ready, hasEarlier, fillHistory]);

  useEffect(() => {
    const previousAttachment = composerAttachedRef.current;
    composerAttachedRef.current = {id, ready, hasComposer};
    const scroller = ref.current;
    if (!id || !ready || !hasComposer || !scroller) return;
    const composer = scroller.querySelector('.composer-area');
    if (!composer) return;
    const reattached = previousAttachment?.id === id && previousAttachment.ready === true && !previousAttachment.hasComposer;
    if (reattached && !restoringRef.current && followingRef.current && scroller.clientHeight) {
      scroller.scrollTo({top: scroller.scrollHeight, behavior: 'instant'});
      lastTopRef.current = scroller.scrollTop;
      positions.delete(id);
    }
    const view = scroller.ownerDocument.defaultView!;
    viewportHeight.current = scroller.clientHeight;
    let previousComposerHeight = composer.getBoundingClientRect().height;
    let frame = 0;
    const observer = new view.ResizeObserver(() => {
      const height = scroller.clientHeight;
      const composerHeight = composer.getBoundingClientRect().height;
      const resized = height !== viewportHeight.current;
      viewportHeight.current = height;
      const growth = composerHeight - previousComposerHeight;
      previousComposerHeight = composerHeight;
      if (!height || (!resized && growth <= 0) || restoringRef.current || !followingRef.current) return;

      // A send can grow both the transcript and the composer. Let ChatLayout
      // follow the new messages rather than jumping ahead of its animation.
      const start = scroller.scrollTop;
      const bottom = scroller.scrollHeight - height;
      const gap = bottom - start;
      if (gap <= 0 || (!resized && gap > Math.ceil(growth))) return;

      // Reflow can also start ChatLayout's spring, even for a small gap.
      // Its first tick may be scheduled after ours in the same resize pass.
      // Only fill a stationary gap, never overtake the spring or a reader.
      view.cancelAnimationFrame(frame);
      frame = view.requestAnimationFrame(() => {
        frame = view.requestAnimationFrame(() => {
          if (restoringRef.current || !followingRef.current || scroller.scrollTop !== start) return;
          if (scroller.scrollHeight - scroller.clientHeight !== bottom) return;
          scroller.scrollTo({top: bottom, behavior: 'instant'});
          lastTopRef.current = scroller.scrollTop;
          positions.delete(id);
        });
      });
    });
    observer.observe(composer, {box: 'border-box'});
    observer.observe(scroller);
    return () => {
      observer.disconnect();
      view.cancelAnimationFrame(frame);
      viewportHeight.current = 0;
    };
  }, [id, ready, hasComposer, positions]);

  return {scroll: ref, transcript, first, earlier, revealHistory, showEarlier, onTranscriptClick, onTranscriptKeyDown};
}

type DelegatedChild = AgentItem & {childSessionId: string};

function isDelegatedChild(agent: AgentItem): agent is DelegatedChild {
  return Boolean(agent.childSessionId && agent.delegatedAccess);
}

function DelegatedTranscript({parentId, agent, positions, refresh, openChildSession}: {
  parentId: string; agent: DelegatedChild; positions: Map<string, ReadingPosition>;
  refresh: () => void; openChildSession: (id: string) => void;
}) {
  const id = agent.childSessionId;
  const [store] = useState(() => createTranscriptStore(id => window.omgui.transcript(id)));
  const {read: {data, error}, retry} = useTranscript(id, 0, false, store);
  const [stopping, setStopping] = useState(false);
  const [stopError, setStopError] = useState<string>();
  const messages = data?.messages;
  const {scroll, transcript, first, earlier, showEarlier, onTranscriptClick, onTranscriptKeyDown} =
    useTranscriptScroll(id, Boolean(messages?.length), false, positions, messages);
  const model = data?.model ?? agent.summary?.model;
  const harness = agent.harness && (harnessNames[agent.harness] ?? agent.harness);

  async function stop() {
    if (stopping) return;
    setStopping(true);
    setStopError(undefined);
    try {
      await window.omgui.sessionJobStop(parentId, agent.nodeId);
      refresh();
    } catch (cause) {
      setStopError(errorMessage(cause));
    } finally {
      setStopping(false);
    }
  }

  return <VStack as="section" role="tabpanel" aria-label={agent.title} gap={0} className="delegated-transcript">
    <HStack gap={2} wrap="wrap" vAlign="center" paddingInline={2} paddingBlock={1}>
      {harness && <Token size="sm" label={harness} />}
      <Token size="sm" label={model ?? 'Model not reported'} />
      {agent.delegatedAccess && <Token size="sm" label={agent.delegatedAccess} />}
      <Text type="supporting" role="status" color="secondary">
        {agent.waitingForInput ? 'Needs input' : agent.statusLabel}
      </Text>
      {data && <Button label="Open child session" variant="ghost" size="sm" onClick={() => openChildSession(id)} />}
      {agent.canStop && <Button label={stopping ? 'Stopping…' : 'Stop child'} variant="destructive" size="sm"
        isDisabled={stopping} onClick={() => void stop()} />}
    </HStack>
    {stopError && <Text type="supporting" role="alert">{stopError}</Text>}
    <ChatLayout ref={scroll} className="chat-layout" density="balanced" composer={null} onClick={onTranscriptClick}>
      <ChatMessageList ref={transcript} align="top" gap={4} aria-label="Delegated transcript"
        isStreaming={data?.working === true && !agent.waitingForInput} onKeyDown={onTranscriptKeyDown}>
        {!data && agent.running ? <Spinner label="Waiting for child transcript…" /> : error && !agent.output ? <ReadError message={error} retry={retry} /> : null}
        {!messages?.length && agent.output && <Text as="p">{agent.output}</Text>}
        {data && !messages?.length && <Text role="status" color="secondary">No transcript messages yet.</Text>}
        {first > 0 && <Button ref={earlier} label="Show earlier messages" variant="ghost" size="sm" onClick={showEarlier} />}
        {messages?.slice(first).map((message, index) =>
          <Message key={message.id} sessionId={id} {...message} autoExpandPreview={first + index === messages.length - 1}
            working={data?.working === true && message.role === 'tool'} />)}
        {!!data?.decisions.length && <Text type="supporting" color="secondary">Open the child session to answer its pending input.</Text>}
      </ChatMessageList>
    </ChatLayout>
  </VStack>;
}

type ChatProps = {
  options: Pick<ConversationOptions, 'title' | 'project' | 'harness' | 'newSession' | 'compactNav' | 'compactNew' |
    'topbarControls' | 'openChildSession' | 'activityChatJump'> & QueuedControls;
  read: TranscriptRead;
  messages?: Transcript['messages'];
  shown: boolean;
  detached: boolean;
  positions: Map<string, ReadingPosition>;
  needsInput: boolean;
  status?: string;
  canStart: boolean;
  isSummary: boolean;
  composer?: ReactNode;
  voiceTranscript: VoiceTranscriptStore;
  decisions?: ReactNode;
  retry: () => void;
};

function Conversation({options, read, messages, shown, detached, positions, needsInput, status, canStart, isSummary, composer, decisions, retry, voiceTranscript}: ChatProps) {
  const {title, project, harness, newSession, compactNav, compactNew, topbarControls, queued, withdrawQueued, openChildSession} = options;
  const {id, data, error: readFailed} = read;
  const {current: activity, refresh: refreshActivity} = useSessionActivity(id, shown, false);
  const children = useMemo(() => activity.snapshot?.agents.filter(isDelegatedChild).sort((a, b) => a.nodeId - b.nodeId),
    [activity.snapshot]);
  const [childTab, setChildTab] = useState('parent');
  const selectedChild = children?.find(child => child.childSessionId === childTab);
  const jump = options.activityChatJump?.sessionId === id ? options.activityChatJump : undefined;
  useLayoutEffect(() => { if (jump) setChildTab('parent'); }, [jump]);
  const jumpIndex = useMemo(() => jump && messages ? messages.findIndex(row => row.id === jump.anchor) : -1,
    [jump, messages]);
  const parentVisible = shown && !selectedChild;
  const getVoiceHistory = useCallback(() => voiceTranscript.getSnapshot(id), [id, voiceTranscript]);
  const voiceHistory = useSyncExternalStore(voiceTranscript.subscribe, getVoiceHistory);
  const working = data?.working ?? false;
  const emptyState = id ? (
    <VStack gap={2} hAlign="center" className="chat-empty">
      {shown && <JamProgramReviews sessionId={id} />}
      {data
        ? <Text color="secondary" role="status">{working ? 'Waiting for the first message…' : 'No messages yet'}</Text>
        : <Spinner label="Loading conversation…" />}
    </VStack>
  ) : (
    <VStack hAlign="center" className="chat-empty">
      <Heading level={2}>What should we work on?</Heading>
    </VStack>
  );
  const transcriptReady = data !== undefined;
  const hasMessages = Boolean(messages?.length || (transcriptReady && voiceHistory.length));
  const streamingVoice = transcriptReady && voiceHistory.some(block => !block.ended && block.turns.some(turn => !turn.isFinal));
  const {scroll, transcript, first, earlier, revealHistory, showEarlier, onTranscriptClick, onTranscriptKeyDown} =
    useTranscriptScroll(id, parentVisible && (hasMessages || Boolean(decisions)), Boolean(composer), positions,
      messages, jump, jumpIndex);
  const find = useConversationFind(parentVisible && Boolean(id && hasMessages), detached, transcript, scroll, revealHistory);
  useEffect(() => {
    const document = scroll.current?.ownerDocument;
    if (!parentVisible || !document) return;
    const copy = (event: ClipboardEvent) => copyTranscriptMath(event, document);
    document.addEventListener('copy', copy);
    return () => document.removeEventListener('copy', copy);
  }, [detached, scroll, parentVisible]);
  const messageRows = useMemo(() => {
    if (!messages) return;
    const latest = latestToolIndex(messages);
    const anchors = transcriptReady && voiceHistory.length ? voiceAnchors(messages, voiceHistory) : undefined;
    const rows: ReactNode[] = [];
    const appendVoice = (start: number, end = start) => {
      if (!anchors) return;
      for (let index = start; index <= end; index++) {
        const blocks = anchors.get(index);
        if (blocks) for (const block of blocks) rows.push(<VoiceHistoryBlock key={block.token} block={block} />);
      }
    };
    appendVoice(first - 1);
    for (let index = first; index < messages.length; index++) {
      const message = messages[index];
      if (message.role === 'sending' || message.role === 'queued') {
        const item = queued?.get(message.id);
        rows.push(<PendingMessage key={message.id} {...message} draft={item?.draft} withdrawing={item?.withdrawal !== undefined}
          onWithdraw={id && item ? action => withdrawQueued(id, message.id, action) : undefined} />);
        continue;
      }
      if (!id) continue;
      const history = activityHistory(messages, index, latest);
      if (history) {
        rows.push(<ActivityHistory key={`history:${message.id}`} messages={messages} sessionId={id}
          start={index} {...history} working={working} target={index <= jumpIndex && jumpIndex < history.end ? jump : undefined} />);
        appendVoice(index, history.end - 1);
        index = history.end - 1;
        continue;
      }
      const key = `${index === latest ? 'latest' : 'row'}:${message.id}`;
      const row = <Message key={key} sessionId={id} {...message}
        autoExpandPreview={index === latest || isLatestNotice(messages, index)} working={working && message.role === 'tool'} />;
      rows.push(index === jumpIndex ? <ChatSource key={key} anchor={message.id}>{row}</ChatSource> : row);
      appendVoice(index);
    }
    return rows;
  }, [id, first, messages, working, queued, withdrawQueued, transcriptReady, voiceHistory, jump, jumpIndex]);

  return (
    <Layout height="fill" role="main" padding={0} className="conversation" header={
      <LayoutHeader hasDivider padding={0} className="chat-header">
        <HStack gap={3} vAlign="center" className="chat-header-row" data-existing-session={Boolean(id)}>
          {compactNav}
          <StackItem size="fill" className="chat-details">
            <SessionContext id={id} title={<Heading level={1} className="chat-title" maxLines={1}>{title}</Heading>}
              project={project} harness={id ? harness : newSession.harness || null}
              context={data} newSession={newSession} canStart={canStart} isSummary={isSummary} />
          </StackItem>
          {!selectedChild && topbarControls}
          {!selectedChild && status && (
            <Text type="supporting" color="secondary" role="status" className="chat-status"
              data-tone={['Error', 'Disconnected', 'Unavailable'].includes(status) ? 'error' : needsInput ? 'waiting' : undefined}>{status}</Text>
          )}
          {find.trigger}
          {compactNew}
        </HStack>
        {find.panel}
        {jump && jumpIndex === -1 && transcriptReady && !read.revalidating && parentVisible &&
          <Text role="status" type="supporting" color="secondary">That activity source is no longer available in Chat.</Text>}
        {Boolean(children?.length) && <HStack paddingInline={2}>
          <TabList aria-label="Delegated sessions" size="sm" overflow="scroll" value={selectedChild?.childSessionId ?? 'parent'}
            onChange={setChildTab}>
            <Tab value="parent" label="Parent session" />
            {children?.map(child => <Tab key={child.childSessionId} value={child.childSessionId} label={child.title} />)}
          </TabList>
        </HStack>}
      </LayoutHeader>
    } content={
      <LayoutContent padding={0} isScrollable={false} className="chat-content">
        {id && shown && selectedChild ? <DelegatedTranscript key={selectedChild.childSessionId} parentId={id} agent={selectedChild}
          positions={positions} refresh={refreshActivity} openChildSession={openChildSession} /> : (
        <ChatLayout
          ref={scroll}
          className="chat-layout"
          onClick={onTranscriptClick}
          density="balanced"
          emptyState={emptyState}
          composer={composer}
        >
          {hasMessages || decisions || readFailed ? (
            <ChatMessageList ref={transcript} align="top" gap={4} aria-label="Transcript"
              isStreaming={streamingVoice || (working && !needsInput)}
              onKeyDown={onTranscriptKeyDown}>
              {readFailed && <ReadError message={readFailed} retry={retry} />}
              {first > 0 && <Button ref={earlier} label="Show earlier messages" variant="ghost" size="sm" onClick={showEarlier} />}
              {messageRows}
              {decisions}
              {id && shown && <JamProgramReviews sessionId={id} />}
            </ChatMessageList>
          ) : null}
        </ChatLayout>
        )}
      </LayoutContent>
    } />
  );
}

// The same live controls can move between Chat and separate tiles without
// remounting the textarea or discarding a decision's form/submission state.
function usePaneSlot(onAttach?: () => void) {
  const [host] = useState(() => document.createElement('div'));
  const attach = useCallback((slot: HTMLElement | null) => {
    if (!slot) return;
    slot.appendChild(host);
    onAttach?.();
    return () => {
      if (host.parentNode === slot) host.remove();
    };
  }, [host, onAttach]);
  return {host, attach};
}

type RenderConversationTile = (tile: Exclude<Tile, 'sidebar'>, visible: ReadonlySet<Tile>, detached: boolean) => ReactNode;
const ConversationTileContext = createContext<RenderConversationTile | null>(null);

export function ConversationTile({tile, visible, detached}: {tile: Exclude<Tile, 'sidebar'>; visible: ReadonlySet<Tile>; detached: boolean}) {
  return useContext(ConversationTileContext)!(tile, visible, detached);
}

export function ConversationTilesProvider({options, children}: {options: ConversationOptions; children: ReactNode}) {
  const {id, revision, sending, waiting, newSession, focusRequest, editor, answer} = options;
  const {outgoing, clearOutgoing, transcripts} = options;
  const {read, retry} = useTranscript(id, revision, sending, transcripts);
  const [positions] = useState(() => new Map<string, ReadingPosition>());
  const {data, error: readFailed, revision: readRevision, startedAt, revalidating} = read;
  const [voiceTranscript] = useState(createVoiceTranscriptStore);
  const [signal, setSignal] = useState<VoiceSignal | null>(null);
  const [voiceLabel, setVoiceLabel] = useState<string>();
  const voiceAfter = useMemo(() => {
    const messages = data?.messages;
    if (!messages) return;
    for (let index = messages.length - 1; index >= 0; index--) {
      const message = messages[index];
      if (message.role !== 'queued' && message.role !== 'sending') return message.id;
    }
  }, [data?.messages]);
  const working = data?.working ?? false;
  const projection = useMemo(() => outgoing?.length ? reconcileOutgoing(data?.messages ?? [], outgoing) : undefined,
    [data?.messages, outgoing]);
  useEffect(() => {
    if (id && outgoing && projection?.complete) clearOutgoing(id, outgoing);
  }, [id, outgoing, projection, clearOutgoing]);

  const [modelReady, setModelReady] = useState(false);
  const decisions = data?.decisions;
  const pending = decisions?.filter(decision => decision.status !== 'cancelled');
  const needsInput = Boolean(pending?.length || (working && data?.status === 'Waiting') || (!data && waiting));
  const starting = !id && newSession.starting;
  const cliReady = Boolean(newSession.harness && !newSession.starting && !newSession.loadFailed);
  const canStart = cliReady && (newSession.harness !== 'omp' || modelReady);
  const sendBlock = id
    ? options.reconnecting ? 'Wait for the session to reconnect before sending.'
      : data?.disconnect ? 'Reconnect this session before sending.'
      : readFailed ? 'The conversation is unavailable. Wait for it to reload and try again.'
      : !data || revalidating || readRevision !== revision ? 'The conversation is still loading. Try again when it is ready.'
      : needsInput ? pending?.length ? 'Answer the pending decision before sending.' : 'The session is waiting for your input.'
      : options.interrupting ? 'The session is interrupting. Try again once it stops.' : undefined
    : newSession.loadFailed ? 'Could not load harnesses. Retry loading them before sending.'
      : !newSession.harness ? newSession.harnesses ? 'No harness is available to start a session.' : 'Harnesses are still loading. Try again when they are ready.'
      : undefined;
  const canInterrupt = working && readRevision === revision && !revalidating && !readFailed && !options.interrupting;
  const canEscapeInterrupt = canInterrupt && !needsInput && !sending;
  const phase = options.interrupting ? 'interrupting' : starting ? 'starting'
    : readFailed || data?.disconnect ? undefined : needsInput ? 'waiting' : working ? 'working' : undefined;
  const status = readFailed ? 'Unavailable' : data?.disconnect ? 'Disconnected' : needsInput ? 'Needs you'
    : phase || sending ? undefined : data?.status.trim();
  const requestedFocus = useRef(0);
  const focusedRequest = useRef(0);
  const requestEditorFocus = useCallback(() => {
    const input = editor.current;
    const request = requestedFocus.current;
    if (!input?.isConnected || request === focusedRequest.current) return;
    input.ownerDocument.defaultView?.requestAnimationFrame(() => {
      if (!input.isConnected || request !== requestedFocus.current || request === focusedRequest.current) return;
      focusedRequest.current = request;
      input.focus({preventScroll: true});
    });
  }, [editor]);
  useLayoutEffect(() => {
    requestedFocus.current = focusRequest;
    requestEditorFocus();
  }, [focusRequest, requestEditorFocus]);

  const composer = usePaneSlot(requestEditorFocus);
  const voice = usePaneSlot();
  const voiceTrigger = usePaneSlot();
  const simpleWorking = phase === 'working' && !data?.composerActivity && startedAt !== undefined;
  const decision = usePaneSlot();
  const decisionSlot = decisions?.length ? <section className="decision-slot" ref={decision.attach} /> : null;
  const portals = (
    <>
      {createPortal(<Composer options={options} todos={data?.todos} commands={readFailed ? undefined : data?.commands}
        voice={<VStack ref={voice.attach} gap={0} className="live-voice-slot" />}
        glow={<ComposerGlow state={phase === 'working' || phase === 'waiting' ? phase : undefined} voice={signal} />}
        voiceTrigger={<HStack ref={voiceTrigger.attach} gap={0} className="session-control-voice-slot" />}
        voiceLabel={voiceLabel} simpleWorking={simpleWorking} startedAt={phase === 'working' ? startedAt : undefined}
        working={working} activeTurn={data?.activeTurn} cliReady={cliReady} canStart={canStart} onModelReady={setModelReady}
        sendBlock={sendBlock} sending={sending} feedback={options.sendFeedback}
        canInterrupt={canInterrupt} canEscapeInterrupt={canEscapeInterrupt} editor={editor}
        status={simpleWorking
          ? <HStack gap={0} className="composer-status" data-phase="working">
              <VisuallyHidden role="status">Working…</VisuallyHidden>
              <Elapsed key={startedAt} startedAt={startedAt} />
            </HStack>
          : <ComposerStatus phase={phase} canInterrupt={canEscapeInterrupt} transcript={readFailed ? undefined : data} />}
        recovery={data?.disconnect && <HStack gap={2} vAlign="center">
            <Text role="alert" type="supporting" className="action-error">
              Session disconnected: {data.disconnect} Check the transcript before resending.
            </Text>
            <Button label={options.reconnecting ? 'Reconnecting…' : 'Reconnect'} variant="secondary" size="sm"
              isDisabled={options.reconnecting || sending} onClick={options.reconnect} />
          </HStack>} />, composer.host)}
      {decisions?.length ? createPortal(<DecisionCards decisions={decisions} onAnswer={answer} />, decision.host, id) : null}
    </>
  );

  function renderTile(tile: Exclude<Tile, 'sidebar'>, visible: ReadonlySet<Tile>, detached: boolean) {
    const composerSlot = <>
      <section ref={composer.attach} />
      {!detached && createPortal(<LiveVoice session={id} controlsHost={voiceTrigger.host} after={voiceAfter}
        transcriptReady={data !== undefined && !revalidating} onTranscript={voiceTranscript.update} onSignal={setSignal}
        onLabel={setVoiceLabel} />, voice.host)}
    </>;
    // A visited tile can be parked in an offscreen grid mount. It should
    // never take the shared controls away from their visible destination.
    const shown = visible.has(tile);
    switch (tile) {
      case 'chat':
        return <Conversation key={id} options={options} read={read} shown={shown} detached={detached} positions={positions}
          messages={projection?.messages ?? data?.messages}
          needsInput={needsInput} status={status} canStart={canStart} isSummary={visible.has('composer')} retry={retry}
          voiceTranscript={voiceTranscript}
          composer={shown && !visible.has('composer') ? composerSlot : undefined}
          decisions={shown && !visible.has('decisions') ? decisionSlot : undefined} />;
      case 'composer':
        return (
          <section className="standalone-composer" aria-label="Session composer">
            <Text type="supporting" color="secondary" maxLines={1} className="pane-session-title">{options.title}</Text>
            {shown && (
              <>
                {readFailed && !visible.has('chat') && !visible.has('decisions') && <ReadError message={readFailed} retry={retry} />}
                <VStack gap={0} className="standalone-composer-context">
                  <SessionContext id={id} project={options.project} harness={id ? options.harness : newSession.harness || null}
                    context={data} newSession={newSession} canStart={canStart} />
                </VStack>
                {composerSlot}
              </>
            )}
          </section>
        );
      case 'decisions':
        return (
          <section className="standalone-decisions" aria-label="Pending decisions">
            <VStack gap={3}>
              <Heading level={2}>Pending decisions</Heading>
              <Text type="supporting" color="secondary" maxLines={1}>{options.title}</Text>
              {shown && (
                <>
                  {readFailed && !visible.has('chat') && <ReadError message={readFailed} retry={retry} />}
                  {decisionSlot}
                  {id ? <JamProgramReviews sessionId={id} empty={!decisionSlot && !readFailed && (data
                    ? <Text color="secondary" role="status">No pending decisions.</Text>
                    : <Spinner label="Loading decisions…" />)} />
                    : <Text color="secondary" role="status">No pending decisions.</Text>}
                </>
              )}
            </VStack>
          </section>
        );
    }
  }

  return <ConversationTileContext.Provider value={renderTile}>{children}{portals}</ConversationTileContext.Provider>;
}
