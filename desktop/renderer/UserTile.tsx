import {Button} from '@astryxdesign/core/Button';
import {Stack, VStack} from '@astryxdesign/core/Layout';
import {List, ListItem} from '@astryxdesign/core/List';
import {Text} from '@astryxdesign/core/Text';
import {TextInput} from '@astryxdesign/core/TextInput';
import {useEffect, useLayoutEffect, useMemo, useRef, useState, type ReactNode} from 'react';
import {MAX_USER_TILE_SOURCE_BYTES, type TileEvent, type TileNode, type UserTileDef} from '../shared/api';
import type {UserTileInstance} from '../shared/layout';
import {fitsTileEventBudget} from '../shared/ipc';
import {MessageContent} from './ConversationContent';
import './userTile.css';

type View = {node: TileNode} | {error: string};
type LiveView = {node: TileNode; acknowledged: number} | {error: string};
type Emit = (event: TileEvent) => number | undefined;
type Interaction = {emit: Emit; acknowledged: number};
interface TileViewProps {
  node: TileNode;
  interaction?: Interaction;
}

interface Runner {
  emit: Emit;
  retry(): boolean;
  dispose(): void;
}

const refreshMs = 1_000;
const maxQueuedEvents = 64;
const ready = Promise.resolve(true);
// A replacement mount waits for the previous request to settle before it can
// send a different session or event to the same native instance.
const inFlight = new Map<UserTileInstance, Promise<boolean>>();

function startRunner(instance: UserTileInstance, session: string | null, revision: string, publish: (view: LiveView) => void,
  reportBackpressure: (full: boolean) => void): Runner {
  const queue: TileEvent[] = [];
  let accepted = 0;
  let timer: number | undefined;
  let busy = false;
  let disposed = false;

  function run(event: TileEvent | null) {
    // The queue contains exactly those accepted events newer than this request.
    const acknowledged = accepted - queue.length;
    window.clearTimeout(timer);
    busy = true;
    const request = (inFlight.get(instance) ?? ready).then(async () => {
      if (disposed) return false;
      try {
        const node = await window.omgui.runUserTile(instance, session, event, revision);
        if (!disposed) publish({node, acknowledged});
        return true;
      } catch (error) {
        if (!disposed) publish({error: error instanceof Error ? error.message : String(error)});
        return false;
      }
    });
    inFlight.set(instance, request);
    void request.then(ok => {
      if (inFlight.get(instance) === request) inFlight.delete(instance);
      busy = false;
      if (disposed) return;
      if (queue.length === maxQueuedEvents) reportBackpressure(false);
      if (!ok) {
        queue.length = 0;
        return;
      }
      const next = queue.shift();
      if (next) run(next);
      else if (session !== null) timer = window.setTimeout(() => run(null), refreshMs);
    });
  }

  run(null);
  return {
    emit(event) {
      if (disposed) return;
      if (busy && queue.length === maxQueuedEvents) {
        reportBackpressure(true);
        return;
      }
      const sequence = ++accepted;
      if (busy) queue.push(event);
      else run(event);
      return sequence;
    },
    retry() {
      if (disposed || busy) return false;
      run(null);
      return true;
    },
    dispose() {
      disposed = true;
      window.clearTimeout(timer);
      queue.length = 0;
    },
  };
}

const noProps: Record<string, unknown> = {};

function text(value: unknown) {
  return typeof value === 'string' ? value : undefined;
}

function length(value: unknown) {
  if (typeof value === 'number') return Math.max(0, value);
  return value === 'fill' ? '100%' : value === 'shrink' ? 'fit-content' : undefined;
}

function spacing(value: unknown) {
  switch (value) {
    case 'xs': return 1;
    case 's': return 2;
    case 'm': return 3;
    case 'l': return 4;
    case 'xl': return 6;
  }
}

function TileChildren({node, interaction}: TileViewProps) {
  return node.children?.map((child, index) => (
    <TileView key={child.id == null ? index : `id:${child.id}`} node={child} interaction={interaction} />
  ));
}

function TileInput({id, props, interaction}: {id: string; props: Record<string, unknown>; interaction?: Interaction}) {
  const [draft, setDraft] = useState<{value: string; sequence: number; wasControlled: boolean}>();
  const [rejectedDraft, setRejectedDraft] = useState<string>();
  const scriptValue = text(props.value);
  const emit = interaction?.emit;
  // A stale reply cannot replace a newer keystroke. Once acknowledged, a
  // scripted value wins; an input with no scripted value keeps its local text.
  const local = draft && interaction && (draft.sequence > interaction.acknowledged ||
    (scriptValue === undefined && !draft.wasControlled)) ? draft : undefined;
  if (draft && !local) setDraft(undefined);
  const displayed = local?.value ?? scriptValue ?? '';
  if (rejectedDraft !== undefined && rejectedDraft !== displayed) setRejectedDraft(undefined);

  const emitInput = emit && ((kind: 'change' | 'submit', value: string) => {
    const event = {kind, id, value};
    if (!fitsTileEventBudget(event)) {
      setRejectedDraft(displayed);
      return;
    }
    const sequence = emit(event);
    if (sequence !== undefined) setRejectedDraft(undefined);
    return sequence;
  });

  const label = text(props.label) ?? '';
  const inline = props.inline === true;
  const placeholder = text(props.placeholder);
  return <TextInput label={label} isLabelHidden={inline} placeholder={placeholder || (inline ? label : undefined)}
    type={props.secret === true ? 'password' : 'text'} value={displayed} isReadOnly={!emitInput}
    statusVariant="detached" status={rejectedDraft === displayed
      ? {type: 'warning', message: 'Input is too long. Use less text.'} : undefined}
    onChange={emitInput && (value => {
      const sequence = emitInput('change', value);
      if (sequence !== undefined) setDraft({value, sequence, wasControlled: scriptValue !== undefined});
    })}
    onKeyDown={emitInput && (event => {
      if (event.key !== 'Enter' || event.defaultPrevented ||
        event.nativeEvent.isComposing || event.nativeEvent.keyCode === 229) return;
      event.preventDefault();
      if (!event.repeat) emitInput('submit', event.currentTarget.value);
    })} />;
}

interface TileListItem {
  id: string;
  text: string;
  detail?: string;
  badge?: string;
  tone?: string;
}

function TileView({node, interaction}: TileViewProps): ReactNode {
  const emit = interaction?.emit;
  const props = node.props ?? noProps;
  const id = node.id;
  switch (node.type) {
    case 'column':
    case 'row':
    case 'card': {
      const card = node.type === 'card';
      const row = node.type === 'row';
      const align = props.align;
      return (
        <Stack className={card ? 'user-tile-card' : undefined}
          direction={row ? 'horizontal' : 'vertical'} gap={spacing(props.spacing) ?? 2}
          padding={spacing(props.padding) ?? (card ? 2 : 0)}
          align={align === 'start' || align === 'center' || align === 'end' ? align : row ? 'center' : 'stretch'}
          wrap={row && props.wrap === true ? 'wrap' : undefined}
          width={length(props.width)} height={length(props.height)} maxWidth="100%"
          data-surface={text(props.surface)} data-selected={props.selected === true ? true : undefined}>
          {card && id != null && (
            <Button size="sm" variant="ghost" label={text(props.label) ?? 'Open card'} isDisabled={!emit}
              onClick={() => emit?.({kind: 'press', id, value: null})} />
          )}
          <TileChildren node={node} interaction={interaction} />
        </Stack>
      );
    }
    case 'stack':
      return <section className="user-tile-stack"><TileChildren node={node} interaction={interaction} /></section>;
    case 'scroll':
      return <section className="user-tile-scroll" aria-label="Scrollable tile content" data-direction={text(props.direction)}
        tabIndex={0} style={{height: length(props.height)}}><TileChildren node={node} interaction={interaction} /></section>;
    case 'spacer':
      return <VStack aria-hidden="true" width={length(props.width)} height={length(props.height)} />;
    case 'divider':
      return <hr className="user-tile-divider" />;
    case 'section': {
      if (id == null) break;
      const open = props.open === true;
      return (
        <VStack as="section" gap={2} align="start">
          <Button size="sm" variant="ghost" label={text(props.title) ?? ''} aria-expanded={open} isDisabled={!emit}
            onClick={() => emit?.({kind: 'toggle', id, value: !open})} />
          {open && <TileChildren node={node} interaction={interaction} />}
        </VStack>
      );
    }
    case 'text': {
      const role = text(props.role);
      const Tag = role === 'title' ? 'h2' : role === 'heading' ? 'h3' : 'p';
      return <Tag className="user-tile-text" data-role={role} data-tone={text(props.tone)}
        data-wrap={props.wrap === false ? false : undefined} style={{width: length(props.width)}}>{text(props.text)}</Tag>;
    }
    case 'markdown':
      return <MessageContent role="assistant" text={text(props.text) ?? ''} />;
    case 'code':
      return <pre className="user-tile-code"><code>{text(props.text)}</code></pre>;
    case 'badge':
      return <Text type="supporting" className="user-tile-badge" data-tone={text(props.tone)}>{text(props.text)}</Text>;
    case 'button': {
      if (id == null) break;
      const tone = props.tone;
      const variant = tone === 'primary' || tone === 'ghost' ? tone : tone === 'danger' ? 'destructive' : 'secondary';
      return <Button label={text(props.label) ?? ''} size={props.compact === true ? 'sm' : 'md'}
        variant={variant} isDisabled={!emit || props.disabled === true}
        onClick={() => emit?.({kind: 'press', id, value: null})} />;
    }
    case 'checkbox':
    case 'toggle':
      if (id == null) break;
      return (
        <label className="user-tile-check">
          <input type="checkbox" role={node.type === 'toggle' ? 'switch' : undefined} disabled={!emit}
            checked={(node.type === 'toggle' ? props.on : props.checked) === true}
            onChange={event => emit?.({kind: 'toggle', id, value: event.currentTarget.checked})} />
          {text(props.label)}
        </label>
      );
    case 'input':
      if (id == null) break;
      return <TileInput key={id} id={id} props={props} interaction={interaction} />;
    case 'list': {
      if (id == null) break;
      const items = props.items as TileListItem[];
      return <List header={text(props.label)} edge="flush">
        {items.map(item => {
          const tone = item.tone ?? 'normal';
          return <ListItem key={item.id} label={<Text data-tone={tone}>{item.text}</Text>} description={item.detail}
            endContent={item.badge === undefined ? undefined : (
              <Text type="supporting" className="user-tile-badge" data-tone={tone}>{item.badge}</Text>
            )}
            isSelected={props.selected === item.id}
            onClick={emit && (() => emit({kind: 'select', id, value: item.id}))} />;
        })}
      </List>;
    }
    case 'empty':
      return <p className="user-tile-empty">{text(props.text)}</p>;
    case 'progress': {
      const label = text(props.label);
      const value = typeof props.value === 'number' ? props.value : 0;
      return <label className="user-tile-field">{label}<progress aria-label={label ?? 'Progress'} value={value} max={1} /></label>;
    }
    case 'spinner':
      return <p className="user-tile-spinner" role="status">{text(props.label) ?? 'Loading…'}</p>;
  }
  return <p className="user-tile-unsupported">Unsupported tile element: <code>{node.type}</code></p>;
}

export function UserTileBody({definition, instance, session, revision}: {
  definition: UserTileDef;
  instance: UserTileInstance;
  session: string | null;
  revision?: number;
}) {
  const selected = definition.granted && definition.sessionRead ? session : null;
  const refreshRevision = selected === null ? undefined : revision;
  // Tag results with a render scope so an old view never renders during the
  // commit that changes permission, script, or selected session.
  const scope = useMemo(() => ({instance, selected, revision: definition.revision}),
    [instance, selected, definition.revision, definition.granted, refreshRevision]);
  const runner = useRef<Runner | null>(null);
  const [result, setResult] = useState<{scope: typeof scope; view: LiveView} | null>(null);
  const [backpressure, setBackpressure] = useState<typeof scope | null>(null);

  useLayoutEffect(() => {
    const active = startRunner(scope.instance, scope.selected, scope.revision, view => setResult({scope, view}),
      full => setBackpressure(full ? scope : null));
    runner.current = active;
    return () => {
      active.dispose();
      runner.current = null;
    };
  }, [scope]);

  const view = result?.scope === scope ? result.view : null;
  return (
    <VStack className="user-tile-body" gap={2} padding={3}>
      {definition.sessionRead && !definition.granted && <p className="user-tile-empty">Session access not granted.</p>}
      {backpressure === scope && <p role="status">Tile is busy. Try again in a moment.</p>}
      {!view ? <p role="status">Loading tile…</p> : 'error' in view ? (
        <VStack gap={2} align="start">
          <p className="user-tile-error" role="alert">Could not run tile: {view.error}</p>
          <Button label="Retry tile" size="sm" onClick={() => { if (runner.current?.retry()) setResult(null); }} />
        </VStack>
      ) : <TileView node={view.node} interaction={selected === null ? {
        acknowledged: view.acknowledged, emit: event => runner.current?.emit(event),
      } : undefined} />}
    </VStack>
  );
}

const previewDelayMs = 250;
const previewEncoder = new TextEncoder();

export function UserTilePreview({source, sessionRead}: {source: string; sessionRead: boolean}) {
  const draft = useMemo(() => ({source, sessionRead}), [source, sessionRead]);
  const [result, setResult] = useState<{draft: typeof draft; view: View} | null>(null);
  const inProgress = useRef(Promise.resolve());
  const available = useMemo(() => source.length <= MAX_USER_TILE_SOURCE_BYTES && !!source.trim() &&
    previewEncoder.encode(source).byteLength <= MAX_USER_TILE_SOURCE_BYTES, [source]);

  useEffect(() => {
    if (!available) return;
    let disposed = false;
    const timer = window.setTimeout(() => {
      // Serialize preview jobs so rapid edits cannot pile up native compiles.
      inProgress.current = inProgress.current.then(async () => {
        if (disposed) return;
        let view: View;
        try {
          view = {node: await window.omgui.userTilePreview(draft.source, draft.sessionRead)};
        } catch (error) {
          view = {error: error instanceof Error ? error.message : String(error)};
        }
        if (!disposed) setResult({draft, view});
      });
    }, previewDelayMs);
    return () => {
      disposed = true;
      window.clearTimeout(timer);
    };
  }, [available, draft]);

  const view = result?.draft === draft ? result.view : null;
  return <VStack as="section" aria-label="Live preview" className="user-tile-preview" gap={2} padding={3}>
    <h3>Live preview</h3>
    <p>Shows the draft’s initial view without session data or interactive controls.</p>
    {!available ? <p>Enter Rhai source within the size limit to see a preview.</p>
      : !view ? <p role="status">Updating preview…</p>
      : 'error' in view ? <p className="user-tile-error" role="alert">Could not preview tile: {view.error}</p>
      : <VStack className="user-tile-body" gap={2} padding={3}><TileView node={view.node} /></VStack>}
  </VStack>;
}
