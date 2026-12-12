import {useEffect, useState, useSyncExternalStore, type ReactNode} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {Card} from '@astryxdesign/core/Card';
import {HStack, StackItem, VStack} from '@astryxdesign/core/Layout';
import {Heading, Text} from '@astryxdesign/core/Text';
import {TextInput} from '@astryxdesign/core/TextInput';
import type {AccountLoginPrompt, AccountLoginState, AccountProviderEntry, AccountsApi} from '../shared/accounts';
import {errorMessage} from './sessionActivityModel';
import {
  AccountsStore, groupProviders, providerKeyId, providerPresentation,
  removalActionLabel, reviewingSignOut, signInActionLabel, type AccountFlow,
} from './accountsModel';
import './accounts.css';

const stores = new WeakMap<AccountsApi, AccountsStore>();

function LoginPrompt({prompt, api, sessionId}: {
  prompt: AccountLoginPrompt; api: AccountsApi; sessionId: string;
}) {
  const [draft, setDraft] = useState('');
  const [submitting, setSubmitting] = useState(false);
  const [error, setError] = useState<string>();
  const canSubmit = !submitting && draft.trim().length > 0;

  async function submit() {
    if (!canSubmit) return;
    setSubmitting(true);
    setError(undefined);
    try {
      // Only the login stream replaces the prompt. A late acknowledgement
      // belongs to this draft, not the next prompt or a new login.
      await api.accountsLoginInput(sessionId, draft);
      setDraft('');
    } catch (cause) {
      setError(errorMessage(cause));
    } finally {
      setSubmitting(false);
    }
  }

  return (
    <form onSubmit={event => {
      event.preventDefault();
      void submit();
    }}>
      <VStack gap={1}>
        <Text type="label">{prompt.message}</Text>
        {error && <Text type="supporting" role="alert" className="accounts-tone-danger">{error}</Text>}
        <HStack gap={2} align="center" wrap="wrap">
          <StackItem size="fill">
            <TextInput
              label={prompt.message}
              isLabelHidden
              placeholder={prompt.placeholder ?? ''}
              value={draft}
              isDisabled={submitting}
              width="100%"
              onChange={setDraft}
              onEnter={() => void submit()}
            />
          </StackItem>
          <Button type="submit" label="Submit" size="sm" variant="primary" isDisabled={!canSubmit} />
        </HStack>
      </VStack>
    </form>
  );
}

function BrowserLogin({login, api}: {login: AccountLoginState; api: AccountsApi}) {
  const [actionNote, setActionNote] = useState<string>();
  const [copies, setCopies] = useState(0);
  useEffect(() => {
    if (!copies) return;
    const timer = window.setTimeout(() => setCopies(0), 2_000);
    return () => window.clearTimeout(timer);
  }, [copies]);

  async function handleUrl(copy: boolean) {
    try {
      if (copy) {
        await api.accountsLoginCopyUrl(login.sessionId);
        setCopies(count => count + 1);
      } else {
        await api.accountsLoginOpenUrl(login.sessionId);
      }
      setActionNote(undefined);
    } catch (error) {
      setActionNote(errorMessage(error));
    }
  }

  return (
    <>
      {login.displayUrl && (
        <>
          <pre className="accounts-url"><code>{login.displayUrl}</code></pre>
          <HStack gap={2} wrap="wrap">
            {login.hasCopyUrl && (
              <Button label={copies ? 'Copied' : 'Copy'} size="sm" variant="ghost" onClick={() => void handleUrl(true)} />
            )}
            <Button label="Open browser" size="sm" variant="primary" onClick={() => void handleUrl(false)} />
          </HStack>
        </>
      )}
      {login.instructions && <Text type="label">{login.instructions}</Text>}
      {login.progress && <Text type="supporting" color="secondary">{login.progress}</Text>}
      {actionNote && <Text type="supporting" role="alert" className="accounts-tone-danger">{actionNote}</Text>}
      <Text type="label" color="secondary">Waiting for sign in to finish in the browser…</Text>
      {login.prompt && (
        <LoginPrompt key={login.prompt.message} prompt={login.prompt} api={api} sessionId={login.sessionId} />
      )}
    </>
  );
}

function ProviderFlow({entry, flow, store}: {
  entry: AccountProviderEntry; flow: AccountFlow; store: AccountsStore;
}) {
  let content: ReactNode;
  let button: 'Cancel' | 'Dismiss' | null = 'Dismiss';
  switch (flow.phase) {
    case 'opening':
    case 'starting':
      button = flow.phase === 'opening' ? null : 'Cancel';
      content = <>
        <Text type="label" color="secondary">Waiting for the sign in URL…</Text>
        {flow.phase === 'starting' && flow.progress && <Text type="supporting" color="secondary">{flow.progress}</Text>}
      </>;
      break;
    case 'browser':
      button = 'Cancel';
      content = <BrowserLogin key={flow.sessionId} login={flow} api={store.api} />;
      break;
    case 'succeeded':
      content = <Text type="label" className="accounts-tone-ok">
        {flow.account ? `Signed in as ${flow.account}` : 'Signed in'}
      </Text>;
      break;
    case 'failed':
      content = <Text type="label" role="alert" className="accounts-tone-danger">
        {`Sign in failed: ${flow.error ?? 'Unknown error'}`}
      </Text>;
      break;
    case 'cancelled':
      content = <Text type="label" color="secondary">Sign in cancelled</Text>;
      break;
    case 'reading':
      button = 'Cancel';
      content = <Text type="label" color="secondary">Reading the stored sign ins…</Text>;
      break;
    case 'confirm':
      button = 'Cancel';
      content = <>
        <Text type="label">Remove which sign in?</Text>
        <ul className="accounts-credentials">
          {flow.credentials.map(credential => (
            <li key={credential.ticket}>
              <HStack gap={2} align="center" justify="between" wrap="wrap">
                <StackItem size="fill">
                  <VStack gap={0.5} className="accounts-credential-about">
                    <Text weight="semibold">{credential.label}</Text>
                    <Text type="supporting" color="secondary">{credential.detail}</Text>
                  </VStack>
                </StackItem>
                {credential.active && (
                  <Text type="supporting" className="accounts-tone-ok">In use</Text>
                )}
                <Button
                  label="Remove"
                  size="sm"
                  variant="destructive"
                  onClick={() => void store.remove(entry.key, flow, credential.ticket)}
                />
              </HStack>
            </li>
          ))}
        </ul>
      </>;
      break;
    case 'removing':
      button = null;
      content = <Text type="label" color="secondary">Signing out…</Text>;
      break;
    case 'done':
      content = <Text type="label" className={`accounts-tone-${flow.tone}`}>{flow.message}</Text>;
      break;
  }
  return (
    <VStack gap={flow.phase === 'browser' || flow.phase === 'confirm' ? 2 : 1} className="accounts-flow">
      {content}
      {button && (
        <HStack gap={2} wrap="wrap">
          <Button label={button} size="sm" variant="ghost" onClick={() => store.close(providerKeyId(entry.key), flow)} />
        </HStack>
      )}
    </VStack>
  );
}

function ProviderRow({entry, flow, store}: {
  entry: AccountProviderEntry; flow?: AccountFlow; store: AccountsStore;
}) {
  const {active, statusLabel, detail} = providerPresentation(entry);
  const signInLabel = signInActionLabel(entry, flow);
  const removalLabel = signInLabel !== null ? removalActionLabel(entry) : null;
  const blocked = reviewingSignOut(flow);

  return (
    <article className="accounts-row" aria-label={entry.name}>
      <HStack gap={2} align="center" justify="between" wrap="wrap">
        <HStack gap={2} align="center" wrap="wrap">
          <VStack aria-hidden="true" className="accounts-dot" data-active={active ? 'true' : 'false'} />
          <Text weight="semibold">{entry.name}</Text>
          <Text type="supporting" className={active ? 'accounts-tone-ok' : 'accounts-tone-muted'}>
            {statusLabel}
          </Text>
        </HStack>
        {(signInLabel !== null || removalLabel !== null) && (
          <HStack gap={2} align="center" wrap="wrap">
            {signInLabel !== null && (
              <Button label={signInLabel} size="sm" variant="secondary" isDisabled={blocked}
                onClick={() => void store.start(entry, 'login')} />
            )}
            {removalLabel !== null && (
              <Button label={removalLabel} size="sm" variant="secondary" isDisabled={blocked}
                onClick={() => void store.start(entry, 'signOut')} />
            )}
          </HStack>
        )}
      </HStack>
      {detail && <Text type="supporting" color="secondary">{detail}</Text>}
      {flow && <ProviderFlow entry={entry} flow={flow} store={store} />}
    </article>
  );
}

function accountsStore(api: AccountsApi) {
  let store = stores.get(api);
  if (!store) {
    store = new AccountsStore(api);
    stores.set(api, store);
  }
  return store;
}

export function AccountsPanel({api = window.omgui}: {api?: AccountsApi}) {
  const store = accountsStore(api);
  const state = useSyncExternalStore(store.subscribe, store.getState);
  const {error: loadError, flows} = state;
  const loading = state.loading === 'initial';
  const groups = groupProviders(state.providers);

  return (
    <section className="accounts-panel" aria-label="Accounts and sign-in">
      <HStack gap={2} align="center" justify="between" wrap="wrap">
        <Heading level={2}>Accounts</Heading>
        <Button
          label="Refresh"
          size="sm"
          variant="secondary"
          isLoading={state.loading === 'refresh'}
          isDisabled={loading}
          onClick={() => void store.refresh()}
        />
      </HStack>

      {loading && state.providers.length === 0 ? (
        <Text as="p" role="status" color="secondary">Reading sign in status…</Text>
      ) : loadError && state.providers.length === 0 ? (
        <VStack gap={2} hAlign="start">
          <Text as="p" role="alert" className="accounts-tone-danger">{loadError}</Text>
          <Button label="Retry" size="sm" variant="secondary" onClick={() => void store.refresh(true)} />
        </VStack>
      ) : (
        <>
          {loadError && (
            <Text as="p" role="alert" type="supporting" className="accounts-tone-danger">{loadError}</Text>
          )}
          {groups.length === 0 ? (
            <Text as="p" color="secondary">No providers</Text>
          ) : (
            <VStack gap={3} className="accounts-groups">
              {groups.map(group => (
                <Card key={group.harnessName}>
                  <section className="accounts-group" aria-label={group.harnessName}>
                    <Heading level={3}>{group.harnessName}</Heading>
                    <VStack gap={3}>
                      {group.entries.map(entry => {
                        const id = providerKeyId(entry.key);
                        return <ProviderRow key={id} entry={entry} flow={flows[id]} store={store} />;
                      })}
                    </VStack>
                  </section>
                </Card>
              ))}
            </VStack>
          )}
        </>
      )}
    </section>
  );
}
