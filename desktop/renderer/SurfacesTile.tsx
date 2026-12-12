import {useCallback, useEffect, useMemo, useRef, useState} from 'react';
import {Banner} from '@astryxdesign/core/Banner';
import {Button} from '@astryxdesign/core/Button';
import {HStack, VStack} from '@astryxdesign/core/Layout';
import {List, ListItem} from '@astryxdesign/core/List';
import {SegmentedControl, SegmentedControlItem} from '@astryxdesign/core/SegmentedControl';
import {Tab, TabList} from '@astryxdesign/core/TabList';
import {Heading, Text} from '@astryxdesign/core/Text';
import {TextInput} from '@astryxdesign/core/TextInput';
import {
  SURFACE_FRAME_WAIT_MS,
  SURFACES_WAIT_MS,
  type SurfaceDocument,
  type SurfaceEntry,
  type SurfaceOffer,
  type SurfacePage,
  type SurfacesApi,
  type SurfacesSnapshot,
} from '../shared/surfaces';
import {
  activeSurface, browserNote, captureNote, followSurfaces, InputQueue, kindLabel, LAUNCHER, linkAt, modifiers,
  mouseButton, nextZoom, placement, tabLabel, toSurface, wheelDelta,
} from './surfacesModel';
import './surfaces.css';

const RETRY_MS = 2_000;
const RERENDER_MS = 150;

function errorMessage(error: unknown): string {
  return error instanceof Error && error.message ? error.message : String(error);
}

function delay(ms: number): Promise<void> {
  return new Promise(resolve => window.setTimeout(resolve, ms));
}

async function drawPicture(canvas: HTMLCanvasElement, bytes: Uint8Array, mime: string): Promise<void> {
  const blob = new Blob([new Uint8Array(bytes.buffer as ArrayBuffer, bytes.byteOffset, bytes.byteLength)], {type: mime});
  const bitmap = await createImageBitmap(blob);
  try {
    if (canvas.width !== bitmap.width) canvas.width = bitmap.width;
    if (canvas.height !== bitmap.height) canvas.height = bitmap.height;
    canvas.getContext('2d')?.drawImage(bitmap, 0, 0);
  } finally {
    bitmap.close();
  }
}

export function SurfacesTile({sessionId, isVisible, isDetached, api}: {
  sessionId: string | null;
  isVisible: boolean;
  isDetached: boolean;
  api?: SurfacesApi;
}) {
  // Surfaces belong to the session that opened them, so switching sessions starts the
  // tile over: the previous session's tabs, choice and in-flight actions never show
  // under the new one while its first read is still on its way.
  return <SurfacesPane key={sessionId ?? ''} sessionId={sessionId} isVisible={isVisible} isDetached={isDetached} api={api} />;
}

function SurfacesPane({sessionId, isVisible, isDetached, api}: {
  sessionId: string | null;
  isVisible: boolean;
  isDetached: boolean;
  api?: SurfacesApi;
}) {
  const backend = api ?? window.omgui;
  const [snapshot, setSnapshot] = useState<SurfacesSnapshot | null>(null);
  const [loadError, setLoadError] = useState<string | null>(null);
  const [choice, setChoice] = useState<string | null>(null);
  const [pending, setPending] = useState<string | null>(null);
  const [actionError, setActionError] = useState<string | null>(null);
  const [refresh, setRefresh] = useState(0);

  useEffect(() => {
    if (!isVisible) return;
    let disposed = false;
    void followSurfaces(
      revision => backend.surfacesSnapshot(sessionId, revision, revision === null ? 0 : SURFACES_WAIT_MS),
      next => setSnapshot(next),
      () => setLoadError(null),
      error => setLoadError(errorMessage(error)),
      () => delay(RETRY_MS),
      () => !disposed,
    );
    return () => { disposed = true; };
  }, [backend, isVisible, isDetached, sessionId, refresh]);

  const open = useMemo(() => snapshot?.open ?? [], [snapshot]);
  const active = activeSurface(open, choice);

  const run = useCallback(async (label: string, action: () => Promise<SurfaceEntry | null | void>) => {
    setPending(label);
    setActionError(null);
    try {
      const entry = await action();
      if (entry) setChoice(entry.uri);
      setRefresh(value => value + 1);
    } catch (error) {
      setActionError(errorMessage(error));
      setChoice(LAUNCHER);
    } finally {
      setPending(null);
    }
  }, []);

  const close = useCallback((entry: SurfaceEntry) => {
    void run('Closing', async () => {
      await backend.surfacesClose(sessionId, entry.uri);
      setChoice(null);
    });
  }, [backend, run, sessionId]);

  return (
    <VStack as="section" className="surfaces-tile" aria-label="Surfaces" width="100%" height="100%" minHeight={0}>
      <HStack className="surfaces-strip" gap={2} align="center" paddingInline={2} paddingBlock={1}>
        <TabList aria-label="Open surfaces" size="sm" overflow="scroll" value={active?.uri ?? LAUNCHER}
          onChange={value => setChoice(value)}>
          {open.map(entry => (
            <Tab key={entry.uri} value={entry.uri} label={tabLabel(entry.name)} />
          ))}
          <Tab value={LAUNCHER} label="Open…" />
        </TabList>
        {active && <Button label={`Close ${tabLabel(active.name)}`} size="sm" variant="ghost" onClick={() => close(active)} />}
      </HStack>
      {loadError && <Banner status="error" container="section" role="alert" collapsible={false}
        title="Could not read the surfaces" description={loadError} />}
      {active
        ? (active.mode === 'pixel'
          ? <PixelSurface key={active.uri} api={backend} sessionId={sessionId} entry={active} isVisible={isVisible} />
          : <DocumentSurface key={active.uri} api={backend} sessionId={sessionId} entry={active} isVisible={isVisible} />)
        : <Launcher api={backend} sessionId={sessionId} snapshot={snapshot} pending={pending} error={actionError} run={run} />}
    </VStack>
  );
}

function Launcher({api, sessionId, snapshot, pending, error, run}: {
  api: SurfacesApi;
  sessionId: string | null;
  snapshot: SurfacesSnapshot | null;
  pending: string | null;
  error: string | null;
  run: (label: string, action: () => Promise<SurfaceEntry | null | void>) => Promise<void>;
}) {
  const [url, setUrl] = useState('');
  const [address, setAddress] = useState('');
  const [password, setPassword] = useState('');
  if (!snapshot) {
    return <Text as="p" role="status" color="secondary">Starting surfaces…</Text>;
  }
  const browser = browserNote(snapshot);
  const capture = captureNote(snapshot);
  const vms = snapshot.available.filter(offer => offer.server === 'vm');
  const declared = snapshot.available.filter(offer => offer.server !== 'vm');
  const busy = pending !== null;
  const openUrl = () => {
    const page = url.trim();
    if (page && snapshot.browser && !busy) void run(`Opening ${page}`, () => api.surfacesOpenUrl(sessionId, page));
  };
  const connect = () => {
    const target = address.trim();
    if (!target || busy) return;
    const secret = password;
    setPassword('');
    void run(`Connecting to ${target}`, () => api.surfacesConnect(sessionId, target, secret));
  };
  const openOffer = (offer: SurfaceOffer) => {
    if (!busy) void run(`Opening ${offer.name}`, () => api.surfacesOpenAvailable(sessionId, offer.uri));
  };

  return (
    <VStack className="surfaces-body" gap={4} padding={3} minHeight={0} isScrollable>
      {error && <Banner status="error" container="section" role="alert" collapsible={false} title="The surface didn’t open" description={error} />}
      {pending && <Text as="p" role="status" color="secondary">{pending}…</Text>}

      <VStack as="section" aria-label="Browser" gap={2}>
        <Heading level={3}>Browser</Heading>
        <HStack gap={2} align="end" wrap="wrap">
          <TextInput label="Page address" isLabelHidden placeholder="Search or enter a URL" type="url" size="sm" width="100%"
            value={url} onChange={setUrl} onEnter={openUrl} isDisabled={!snapshot.browser}
            containerClassName="surfaces-field" />
          <Button label="Open" size="sm" variant="primary" isDisabled={!snapshot.browser || !url.trim() || busy} onClick={openUrl} />
        </HStack>
        <Text type="supporting" className={browser.warning ? 'surfaces-warning' : undefined} color={browser.warning ? undefined : 'secondary'}>
          {browser.text}
        </Text>
        <SegmentedControl label="Capture" size="sm" value={snapshot.capture} onChange={value => {
          if ((value === 'screencast' || value === 'virtualDisplay') && value !== snapshot.capture) {
            void run('Changing the browser capture', () => api.surfacesSetCapture(value));
          }
        }}>
          <SegmentedControlItem value="screencast" label="Headless screencast" />
          <SegmentedControlItem value="virtualDisplay" label="Headed on a virtual display"
            isDisabled={snapshot.virtualDisplayUnavailable !== null} />
        </SegmentedControl>
        {capture && <Text type="supporting" className={capture.warning ? 'surfaces-warning' : undefined}
          color={capture.warning ? undefined : 'secondary'}>{capture.text}</Text>}
      </VStack>

      <VStack as="section" aria-label="Document" gap={2}>
        <Heading level={3}>Document</Heading>
        <HStack gap={2} align="center" wrap="wrap">
          <Button label="Open a file…" size="sm" variant="secondary" isDisabled={busy}
            onClick={() => void run('Opening the file', () => api.surfacesOpenFile(sessionId))} />
        </HStack>
        <Text type="supporting" color="secondary">
          PDF, XLSX, DOCX, PPTX, PNG, JPEG, GIF, WebP and BMP. Pages render here, so scrolling and zoom stay local.
          HTML files open in the browser. A file that changes on disk reloads.
        </Text>
      </VStack>

      <VStack as="section" aria-label="VM or desktop (VNC)" gap={2}>
        <Heading level={3}>VM or desktop (VNC)</Heading>
        <TextInput label="VNC server" isLabelHidden placeholder="host:port, e.g. localhost:5900" size="sm" width="100%"
          value={address} onChange={setAddress} onEnter={connect} autoComplete="off" />
        <HStack gap={2} align="end" wrap="wrap">
          <TextInput label="VNC password" isLabelHidden placeholder="Password (if the server asks)" type="password" size="sm"
            value={password} onChange={setPassword} onEnter={connect} autoComplete="off" containerClassName="surfaces-field" />
          <Button label="Connect" size="sm" variant="primary" isDisabled={!address.trim() || busy} onClick={connect} />
        </HStack>
        {vms.length > 0 && <OfferList offers={vms} busy={busy} onOpen={openOffer} />}
      </VStack>

      <VStack as="section" aria-label="From MCP servers" gap={2}>
        <Heading level={3}>From MCP servers</Heading>
        {declared.length > 0
          ? <OfferList offers={declared} busy={busy} onOpen={openOffer} />
          : <Text type="supporting" color="secondary">No MCP server declares a surface.</Text>}
      </VStack>
    </VStack>
  );
}

function OfferList({offers, busy, onOpen}: {offers: SurfaceOffer[]; busy: boolean; onOpen: (offer: SurfaceOffer) => void}) {
  return (
    <List edge="flush" hasDividers>
      {offers.map(offer => (
        <ListItem key={offer.uri} label={offer.name} isDisabled={busy}
          description={`${offer.server} · ${offer.width > 0 ? `${offer.width}×${offer.height}` : offer.mode}`}
          onClick={() => onOpen(offer)} />
      ))}
    </List>
  );
}

function PixelSurface({api, sessionId, entry, isVisible}: {
  api: SurfacesApi;
  sessionId: string | null;
  entry: SurfaceEntry;
  isVisible: boolean;
}) {
  const canvas = useRef<HTMLCanvasElement>(null);
  const [problem, setProblem] = useState<string | null>(null);
  const [size, setSize] = useState<{width: number; height: number} | null>(null);
  const sizeRef = useRef(size);
  sizeRef.current = size;
  const uri = entry.uri;

  // A queue belongs to this surface only while the tile shows it: hiding the tile or
  // leaving the surface lets go of held input and stops input the surface never saw.
  const queue = useMemo(() => new InputQueue(
    input => api.surfacesInput(sessionId, uri, input),
    error => setProblem(errorMessage(error)),
  ), [api, isVisible, sessionId, uri]);

  useEffect(() => () => queue.close(), [queue]);

  useEffect(() => {
    if (!isVisible) return;
    let disposed = false;
    void (async () => {
      let generation: number | null = null;
      while (!disposed) {
        try {
          const frame = await api.surfacesFrame(sessionId, uri, generation, SURFACE_FRAME_WAIT_MS);
          if (disposed) return;
          if (!frame) continue;
          generation = frame.generation;
          setProblem(frame.problem);
          if (frame.data && canvas.current) {
            await drawPicture(canvas.current, frame.data, frame.mime);
            setSize(current => current?.width === frame.width && current.height === frame.height
              ? current : {width: frame.width, height: frame.height});
          }
        } catch (error) {
          if (disposed) return;
          setProblem(errorMessage(error));
          generation = null;
          await delay(RETRY_MS);
        }
      }
    })();
    // Unmounting or hiding the tile stops the host composing this surface's frames.
    return () => {
      disposed = true;
      void api.surfacesRelease(sessionId, uri).catch(() => {});
    };
  }, [api, isVisible, sessionId, uri]);

  // The surface follows the tile's size, as a browser window would.
  useEffect(() => {
    const element = canvas.current;
    const view = element?.ownerDocument.defaultView;
    if (!element || !view || !isVisible) return;
    let timer: number | undefined;
    let last = '';
    const observer = new view.ResizeObserver(() => {
      view.clearTimeout(timer);
      timer = view.setTimeout(() => {
        const width = Math.round(element.clientWidth);
        const height = Math.round(element.clientHeight);
        if (width < 1 || height < 1 || `${width}x${height}` === last) return;
        last = `${width}x${height}`;
        queue.push({kind: 'resize', width: Math.min(width, 8_192), height: Math.min(height, 8_192)});
      }, RERENDER_MS);
    });
    observer.observe(element);
    return () => {
      observer.disconnect();
      view.clearTimeout(timer);
    };
  }, [isVisible, queue]);

  const surfacePoint = useCallback((event: {clientX: number; clientY: number}, clamp: boolean) => {
    const element = canvas.current;
    const picture = sizeRef.current;
    if (!element || !picture) return null;
    const box = element.getBoundingClientRect();
    const place = placement({width: box.width, height: box.height}, picture);
    if (!place) return null;
    const point = toSurface({x: event.clientX - box.left, y: event.clientY - box.top}, place, picture, clamp);
    return point && {point, place};
  }, []);

  // React's wheel listener is passive; the surface takes the scroll, so the tile must not.
  useEffect(() => {
    const element = canvas.current;
    if (!element) return;
    const wheel = (event: WheelEvent) => {
      const at = surfacePoint(event, false);
      if (!at) return;
      event.preventDefault();
      const {dx, dy} = wheelDelta(event, at.place.scale, element.clientHeight);
      queue.push({kind: 'scroll', x: at.point.x, y: at.point.y, dx, dy, modifiers: modifiers(event)});
    };
    element.addEventListener('wheel', wheel, {passive: false});
    return () => element.removeEventListener('wheel', wheel);
  }, [queue, surfacePoint]);

  const onPointer = (event: React.PointerEvent<HTMLCanvasElement>, pressed: boolean | null) => {
    const button = mouseButton(event.button);
    if (pressed === null) {
      const at = surfacePoint(event, queue.dragging);
      if (at) queue.push({kind: 'mouseMove', x: at.point.x, y: at.point.y});
      return;
    }
    if (!button) return;
    const at = surfacePoint(event, !pressed);
    if (!at) return;
    event.preventDefault();
    if (pressed) {
      event.currentTarget.focus();
      event.currentTarget.setPointerCapture(event.pointerId);
    }
    queue.push({kind: 'mouseButton', x: at.point.x, y: at.point.y, button, pressed, modifiers: modifiers(event)});
  };

  const onKey = (event: React.KeyboardEvent<HTMLCanvasElement>, pressed: boolean) => {
    if (queue.key(event, pressed)) event.preventDefault();
  };

  // Losing focus or the pointer ends the gesture on the surface, whose own release never
  // arrives when the pointer is captured elsewhere or let go outside the canvas.

  return (
    <VStack className="surfaces-body" gap={1} padding={2} minHeight={0}>
      {problem && <Banner status="warning" container="section" role="status" collapsible={false} title={problem} />}
      {entry.problem && <Banner status="warning" container="section" role="status" collapsible={false} title={entry.problem} />}
      <canvas ref={canvas} className="surfaces-pixels" width={0} height={0} tabIndex={0} role="img"
        aria-label={`${entry.name}, live ${kindLabel(entry.server, entry.mode)} surface. Click to type into it.`}
        onPointerDown={event => onPointer(event, true)}
        onPointerUp={event => onPointer(event, false)}
        onPointerMove={event => onPointer(event, null)}
        onPointerCancel={() => queue.releaseHeld('mouseButton')}
        onLostPointerCapture={() => queue.releaseHeld('mouseButton')}
        onContextMenu={event => event.preventDefault()}
        onKeyDown={event => onKey(event, true)}
        onKeyUp={event => onKey(event, false)}
        onBlur={() => queue.releaseHeld()} />
      <Text type="supporting" color="secondary" hasTabularNumbers>
        {kindLabel(entry.server, entry.mode)}{size ? ` · ${size.width}×${size.height}` : ' · Waiting for the first frame…'}
        {entry.shared ? ' · Shared with every session' : ''}
      </Text>
    </VStack>
  );
}

function DocumentSurface({api, sessionId, entry, isVisible}: {
  api: SurfacesApi;
  sessionId: string | null;
  entry: SurfaceEntry;
  isVisible: boolean;
}) {
  const [doc, setDoc] = useState<SurfaceDocument | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [zoom, setZoom] = useState(1);
  const pages = useRef(new Map<number, HTMLCanvasElement>());

  useEffect(() => {
    if (!isVisible) return;
    let disposed = false;
    api.surfacesDocument(sessionId, entry.uri).then(next => {
      if (!disposed) { setDoc(next); setError(null); }
    }, failure => {
      if (!disposed) setError(errorMessage(failure));
    });
    return () => { disposed = true; };
  }, [api, entry.uri, entry.version, isVisible, sessionId]);

  const goTo = (page: number) => pages.current.get(page)?.scrollIntoView({block: 'start'});

  return (
    <VStack className="surfaces-body" gap={2} padding={2} minHeight={0}>
      <HStack gap={2} align="center" wrap="wrap">
        <Button label="Zoom out" size="sm" variant="ghost" isDisabled={zoom <= 0.25} onClick={() => setZoom(value => nextZoom(value, false))} />
        <Text type="supporting" hasTabularNumbers>{Math.round(zoom * 100)}%</Text>
        <Button label="Zoom in" size="sm" variant="ghost" isDisabled={zoom >= 4} onClick={() => setZoom(value => nextZoom(value, true))} />
        <Button label="Actual size" size="sm" variant="ghost" isDisabled={zoom === 1} onClick={() => setZoom(1)} />
        {doc && <Text type="supporting" color="secondary">
          {doc.format.toUpperCase()} · {doc.pages.length} {doc.pages.length === 1 ? 'page' : 'pages'}
        </Text>}
      </HStack>
      {error && <Banner status="error" container="section" role="alert" collapsible={false} title="Could not show the document" description={error} />}
      {entry.problem && <Banner status="warning" container="section" role="status" collapsible={false} title={entry.problem} />}
      <VStack className="surfaces-pages" gap={3} align="center" minHeight={0} isScrollable>
        {doc?.pages.map((page, index) => (
          <DocumentPage key={`${doc.version}:${index}`} api={api} sessionId={sessionId} uri={entry.uri}
            version={doc.version} index={index} page={page} zoom={zoom} name={entry.name}
            register={element => { if (element) pages.current.set(index, element); else pages.current.delete(index); }}
            goTo={goTo} onError={setError} />
        ))}
      </VStack>
    </VStack>
  );
}

function DocumentPage({api, sessionId, uri, version, index, page, zoom, name, register, goTo, onError}: {
  api: SurfacesApi;
  sessionId: string | null;
  uri: string;
  version: number;
  index: number;
  page: SurfacePage;
  zoom: number;
  name: string;
  register: (element: HTMLCanvasElement | null) => void;
  goTo: (page: number) => void;
  onError: (message: string) => void;
}) {
  const canvas = useRef<HTMLCanvasElement | null>(null);
  const [shown, setShown] = useState(false);

  useEffect(() => {
    const element = canvas.current;
    const view = element?.ownerDocument.defaultView;
    if (!element || !view) return;
    const observer = new view.IntersectionObserver(([entry]) => setShown(entry?.isIntersecting ?? false), {rootMargin: '50%'});
    observer.observe(element);
    return () => observer.disconnect();
  }, []);

  useEffect(() => {
    const element = canvas.current;
    const view = element?.ownerDocument.defaultView;
    if (!shown || !element || !view) return;
    let disposed = false;
    const scale = Math.min(8, Math.max(0.05, zoom * view.devicePixelRatio));
    const timer = view.setTimeout(() => {
      api.surfacesPage(sessionId, uri, version, index, scale)
        .then(png => disposed ? undefined : drawPicture(element, png, 'image/png'))
        .catch(error => { if (!disposed) onError(errorMessage(error)); });
    }, RERENDER_MS);
    return () => {
      disposed = true;
      view.clearTimeout(timer);
    };
  }, [api, index, onError, sessionId, shown, uri, version, zoom]);

  const pagePoint = (event: React.MouseEvent<HTMLCanvasElement>) => {
    const box = event.currentTarget.getBoundingClientRect();
    if (box.width <= 0 || box.height <= 0) return null;
    return linkAt(page.links, (event.clientX - box.left) / box.width * page.width, (event.clientY - box.top) / box.height * page.height);
  };

  return (
    <canvas ref={element => { canvas.current = element; register(element); }} className="surfaces-page" width={0} height={0}
      role="img" aria-label={`${name}, page ${index + 1}`}
      style={{width: page.width * zoom, height: page.height * zoom}}
      onPointerMove={event => { event.currentTarget.dataset.link = pagePoint(event) ? 'true' : 'false'; }}
      onClick={event => {
        const hit = pagePoint(event);
        if (!hit) return;
        if (hit.link.page !== null) goTo(hit.link.page);
        else void api.surfacesOpenLink(sessionId, uri, version, index, hit.index).catch(error => onError(errorMessage(error)));
      }} />
  );
}
