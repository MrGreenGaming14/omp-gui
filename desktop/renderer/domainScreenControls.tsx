import {useCallback, useEffect, useId, useMemo, useRef, useState, type ReactNode, type RefObject} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {VStack} from '@astryxdesign/core/Layout';
import {Heading, Text} from '@astryxdesign/core/Text';
import type {ModelCatalog} from '../shared/domainScreens';
import {setLaunchModelChoice} from './SessionControls';
import './preferences.css';

export type SessionTarget = {session: string | null; harness: string | null; project?: string | null};
export const POLL_MS = 1_500;
export type PollTarget = RefObject<HTMLElement | null>;

/** Read in the background without replacing the focused form or its draft. A hidden workbench tile pauses the poll. */
export function useDomainResource<T>(load: (isCurrent: () => boolean, revision: string | null) => Promise<T | null> | undefined,
  poll?: PollTarget, policy?: Set<() => void> | (() => Promise<string>)) {
  const stamp = typeof policy === 'function' ? policy : undefined;
  const deferred = typeof policy === 'object' ? policy : undefined;
  const [state, setState] = useState<{load: typeof load; value?: T; error?: string}>();
  const [refresh, setRefresh] = useState(0);
  const generation = useRef(0);
  const revision = useRef<string | null>(null);
  const setValue = useCallback((next: T) => {
    generation.current++;
    // Metadata can skip a poll, but only the captured file revision can authorize an edit.
    if (stamp) {
      revision.current = next && typeof next === 'object' && 'stamp' in next && typeof next.stamp === 'string' ? next.stamp : null;
    } else {
      revision.current = next && typeof next === 'object' && 'revision' in next && typeof next.revision === 'string' ? next.revision : null;
    }
    setState({load, value: next});
  }, [load, stamp]);
  useEffect(() => {
    let active = true;
    let reading = false;
    // Only a visible result (including an error) or an accepted Save satisfies this refresh.
    const refreshGeneration = generation.current;
    // The portal can move between documents even while a request is in flight.
    const visible = () => !poll || poll.current?.ownerDocument.hidden === false;
    async function read() {
      if (reading || !visible()) return;
      reading = true;
      const started = generation.current;
      // A one-shot request belongs to its mounted scope even if it finishes while hidden.
      const isCurrent = () => active && started === generation.current && (!!deferred || visible());
      try {
        if (stamp && started !== refreshGeneration && (revision.current === await stamp() || !isCurrent())) return;
        // The first read in each scope or explicit refresh needs a full result.
        const request = load(isCurrent, started === refreshGeneration ? null : revision.current);
        if (!request) return; // Another reader is still busy; leave the current value and error alone.
        const next = await request;
        if (!isCurrent() || next === null) return;
        setValue(next);
      } catch (cause) {
        if (!isCurrent()) return;
        generation.current++;
        // After a failed conditional read, require a full reply to clear the error.
        if (!stamp) revision.current = null;
        setState(current => ({load, value: current?.load === load ? current.value : undefined, error: String(cause)}));
      } finally { reading = false; }
    }
    if (deferred && !visible()) deferred.add(read);
    else void read();
    const timer = poll && !deferred ? setInterval(read, POLL_MS) : undefined;
    return () => { active = false; deferred?.delete(read); clearInterval(timer); };
  }, [load, poll, deferred, refresh, setValue, stamp]);
  return {
    value: state?.load === load ? state.value : undefined,
    error: state?.load === load ? state.error : undefined,
    reload: () => setRefresh(current => current + 1),
    setValue,
  };
}

export function Screen({title, children, embedded = false, ref}: {
  title: string; children: ReactNode; embedded?: boolean; ref?: RefObject<HTMLElement | null>;
}) {
  const body = <><Heading level={2}>{title}</Heading>{children}</>;
  return embedded ? body : <VStack ref={ref} className="preferences-panel standalone-domain" gap={3} role="region" aria-label={title}>{body}</VStack>;
}

export function Feedback({error, notice}: {error?: string; notice?: string}) {
  return <>{error && <Text as="p" role="alert" className="preferences-error">{error}</Text>}
    {notice && <Text as="p" role="status">{notice}</Text>}</>;
}

export function ResourceStatus({error, reload, loading}: {error?: string; reload: () => void; loading: boolean}) {
  if (error) return <><Feedback error={error} /><Button label="Retry" size="sm" onClick={reload} /></>;
  return loading ? <Text as="p" role="status">Loading…</Text> : null;
}

export function useApplyModel({session, harness, project}: SessionTarget) {
  const [notice, setNotice] = useState<string>();
  const [error, setError] = useState<string>();
  const [busy, setBusy] = useState(false);
  useEffect(() => { setNotice(undefined); setError(undefined); }, [session, harness, project]);
  return {
    notice, error, busy, enabled: harness === 'omp',
    async apply(kind: 'model' | 'role', value: string) {
      if (harness !== 'omp' || busy) return;
      setBusy(true);
      setError(undefined);
      setNotice(undefined);
      try {
        if (session) {
          const warning = await window.omgui.sessionControlsSet(session, {kind, value});
          setNotice(warning ?? `Selected ${value} for the current session.`);
        } else {
          setLaunchModelChoice(harness, kind, value, project);
          setNotice(`Selected ${value} for the next omp session.`);
        }
      } catch (cause) { setError(String(cause)); }
      finally { setBusy(false); }
    },
  };
}

export function ModelSelectors({catalog, value, placeholder, onChange}: {
  catalog?: ModelCatalog; value: string; placeholder: string; onChange: (value: string) => void;
}) {
  const id = useId();
  const suggestions = useMemo(() => <datalist id={id}>
    {catalog?.roles.map(({role}) => <option key={`@${role}`} value={`@${role}`} />)}
    {catalog?.models.map(({selector}) => <option key={selector} value={selector} />)}
  </datalist>, [catalog, id]);
  return <>
    <label>Model selectors<input value={value} list={id} placeholder={placeholder} onChange={event => onChange(event.currentTarget.value)} /></label>
    {suggestions}
  </>;
}

export function splitSelectors(value: string) {
  return value.split(/[\n,]/).map(item => item.trim()).filter(Boolean);
}
