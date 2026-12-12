import {Button} from '@astryxdesign/core/Button';
import {useCallback, useEffect, useLayoutEffect, useRef, useState} from 'react';
import {createPortal} from 'react-dom';
import {attachTheme} from '../liveTheme';
import type {Tile} from '../../shared/layout';

export interface DetachedWindow {
  readonly popup: Window;
  readonly root: HTMLElement;
  readonly title: string;
}

interface OpenWindow extends DetachedWindow {
  dispose(): void;
}

const themeAttributes = ['class', 'lang', 'dir', 'data-astryx-theme', 'data-astryx-scheme', 'data-theme', 'data-omgui-reduce-motion'];

function prepareDocument(child: Document, title: string) {
  child.title = `${title} — Oh My GUI`;
  const policy = child.createElement('meta');
  policy.httpEquiv = 'Content-Security-Policy';
  policy.content = "script-src 'none'";
  child.head.append(policy);
  // The blank document inherits the opener's origin and CSP. Use the existing
  // bundled stylesheets, not scripts, inline CSS, or a second renderer entry.
  for (const source of document.head.querySelectorAll<HTMLLinkElement>('link[rel~="stylesheet"][href]')) {
    const link = child.createElement('link');
    link.rel = 'stylesheet';
    link.href = source.href;
    link.media = source.media;
    link.disabled = source.disabled;
    child.head.append(link);
  }
  // Vite injects nonce-bearing style elements instead of bundled links.
  const devStyles = process.env.NODE_ENV === 'development' ? new MutationObserver(syncStyles) : null;
  function syncStyles() {
    for (const style of child.head.querySelectorAll('style[data-vite-dev-id]')) style.remove();
    for (const style of document.head.querySelectorAll('style[data-vite-dev-id]')) {
      child.head.append(style.cloneNode(true));
    }
  }
  if (devStyles) {
    syncStyles();
    devStyles.observe(document.head, {childList: true, subtree: true});
  }
  const source = document.documentElement;
  const target = child.documentElement;
  const chatProperties = ['--omgui-chat-width', '--omgui-chat-text-scale'];
  function syncTheme() {
    for (const name of themeAttributes) {
      const value = source.getAttribute(name);
      if (value === null) target.removeAttribute(name);
      else target.setAttribute(name, value);
    }
    for (const name of chatProperties) {
      const value = source.style.getPropertyValue(name);
      if (value) target.style.setProperty(name, value);
      else target.style.removeProperty(name);
    }
  }
  syncTheme();
  const observer = new MutationObserver(syncTheme);
  observer.observe(source, {attributes: true, attributeFilter: [...themeAttributes, 'style']});
  const root = child.createElement('section');
  root.id = 'root';
  child.body.append(root);
  const detachTheme = attachTheme(target);
  return {root, dispose() { observer.disconnect(); devStyles?.disconnect(); detachTheme(); }};
}

export function useDetachedTiles(onRestore: (tile: Tile) => void) {
  const registry = useRef<Map<Tile, OpenWindow>>(null);
  const entries = registry.current ??= new Map<Tile, OpenWindow>();
  const [windows, setWindows] = useState<ReadonlyMap<Tile, DetachedWindow>>(() => new Map());
  const restore = useRef(onRestore);
  useLayoutEffect(() => { restore.current = onRestore; }, [onRestore]);

  const redock = useCallback((tile: Tile) => {
    const record = entries.get(tile);
    if (!record) return;
    entries.delete(tile);
    record.dispose();
    setWindows(new Map(entries));
    restore.current(tile);
  }, [entries]);

  const open = useCallback((tile: Tile, title: string): boolean => {
    const existing = entries.get(tile);
    if (existing && !existing.popup.closed) {
      existing.popup.focus();
      return true;
    }
    if (existing) redock(tile);

    // The isolated preload authorizes this exact, one-use window name. Keep
    // the open synchronous so the authorizing user activation remains valid.
    const name = window.omgui.authorizeTileWindow(tile);
    if (!name) return false;
    const popup = window.open('about:blank', name);
    if (!popup) return false;
    let child: Document | undefined;
    try {
      if (popup.location.href === 'about:blank') child = popup.document;
    } catch {
      // A window without same-origin DOM access cannot host a React portal.
    }
    if (!child) {
      popup.close();
      return false;
    }
    // The opener retains its Window reference; the popup needs no reference back.
    popup.opener = null;

    const {root, dispose} = prepareDocument(child, title);
    let closing = false;
    const closed = () => {
      closing = true;
      if (entries.get(tile) === record) redock(tile);
    };
    const record: OpenWindow = {
      popup, root, title,
      dispose() {
        dispose();
        if (!closing && !popup.closed) {
          popup.removeEventListener('pagehide', closed);
          popup.close();
        }
      },
    };
    popup.addEventListener('pagehide', closed, {once: true});
    entries.set(tile, record);
    setWindows(new Map(entries));
    return true;
  }, [entries, redock]);

  const disposeAll = useCallback(() => {
    for (const record of entries.values()) record.dispose();
    entries.clear();
  }, [entries]);
  const closeAll = useCallback(() => {
    if (!entries.size) return;
    disposeAll();
    setWindows(new Map());
  }, [disposeAll, entries]);

  useLayoutEffect(() => {
    // Also reconcile a native window destroyed without a DOM unload event.
    const onFocus = () => {
      for (const [tile, record] of entries) {
        if (record.popup.closed) redock(tile);
      }
    };
    window.addEventListener('focus', onFocus);
    return () => {
      window.removeEventListener('focus', onFocus);
      disposeAll();
    };
  }, [disposeAll, entries, redock]);

  const focus = useCallback((tile: Tile) => {
    const record = entries.get(tile);
    if (!record) return;
    if (record.popup.closed) redock(tile);
    else record.popup.focus();
  }, [entries, redock]);

  return {windows, open, focus, redock, closeAll};
}

export function DetachedTile({tile, window: detached, mount, onReturn, locked}: {
  tile: Tile;
  window: DetachedWindow;
  mount: HTMLElement;
  onReturn: () => void;
  locked: boolean;
}) {
  const body = useRef<HTMLElement>(null);
  useLayoutEffect(() => {
    // Move the stable tile portal container, so the workbench's existing React
    // subtree follows it instead of rendering a second copy in this window.
    const slot = body.current!;
    slot.append(mount);
    return () => { if (mount.parentNode === slot) mount.remove(); };
  }, [detached.root, mount]);

  return createPortal(
    <section className="detached-tile" data-detached-tile={tile} aria-label={detached.title}>
      <header className="detached-tile-header">
        <strong>{detached.title}</strong>
        <Button label="Return to workspace" size="sm" variant="ghost" isDisabled={locked} onClick={onReturn} />
      </header>
      <section className="detached-tile-body" ref={body} />
    </section>,
    detached.root,
  );
}
