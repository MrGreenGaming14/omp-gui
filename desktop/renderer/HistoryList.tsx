import {useEffect, useMemo, useState, type ReactNode} from 'react';
import {Badge} from '@astryxdesign/core/Badge';
import {Button} from '@astryxdesign/core/Button';
import {HStack, VStack} from '@astryxdesign/core/Layout';
import {List} from '@astryxdesign/core/List';
import {Heading, Text} from '@astryxdesign/core/Text';
import {TextInput} from '@astryxdesign/core/TextInput';

type Pins = ReadonlySet<string> | null;
type Title = 'Projects' | 'Sessions';

export function useHistoryList<T>(rows: readonly T[], pins: Pins, filter: (rows: readonly T[], query: string, pins: Pins) => T[]) {
  const [query, setQuery] = useState('');
  const [now, setNow] = useState(() => Date.now());
  useEffect(() => {
    const timer = window.setInterval(() => setNow(Date.now()), 60_000);
    return () => window.clearInterval(timer);
  }, []);
  const filtered = useMemo(() => filter(rows, query, pins), [filter, rows, query, pins]);
  return {query, setQuery, now, filtered};
}

export function ListHeader({title, count, children, onRefresh, loading}: {
  title: Title; count: number; children: ReactNode; onRefresh: () => void; loading?: boolean;
}) {
  return (
    <HStack gap={2} align="center" justify="between" wrap="wrap">
      <HStack gap={2} align="center">
        <Heading level={2}>{title}</Heading>
        <Badge label={count} />
      </HStack>
      <HStack gap={2} align="center" wrap="wrap">
        {children}
        <Button label="Refresh" size="sm" variant="ghost" isLoading={loading} onClick={onRefresh} />
      </HStack>
    </HStack>
  );
}

export function ListNotice({children, error}: {children: string; error?: boolean}) {
  return (
    <VStack role={error ? 'alert' : 'status'} style={error ? {color: 'var(--color-text-error)'} : undefined}>
      <Text type="supporting" color={error ? 'inherit' : 'secondary'}>{children}</Text>
    </VStack>
  );
}

export function HistoryList({title, query, setQuery, placeholder, controls, loading, error, onRetry, children}: {
  title: Title; query: string; setQuery: (query: string) => void; placeholder: string; controls?: ReactNode;
  loading: boolean | 'refreshing'; error?: string; onRetry: () => void; children: ReactNode[];
}) {
  const noun = title.toLowerCase();
  return (
    <>
      <TextInput label={`Search ${noun}`} isLabelHidden placeholder={placeholder} value={query} width="100%" onChange={setQuery} />
      {controls}
      {error && (
        <HStack gap={2} align="center" wrap="wrap">
          <ListNotice error>{error}</ListNotice>
          <Button label="Retry" size="sm" variant="secondary" onClick={onRetry} />
        </HStack>
      )}
      {loading === true && <Text role="status" type="supporting" color="secondary">Loading {noun}…</Text>}
      {!loading && !children.length ? (
        <Text color="secondary">{query.trim() ? `No matching ${noun}.` : `No ${noun} yet.`}</Text>
      ) : (!loading || title === 'Sessions') && (
        <List edge="flush" density="compact" hasDividers>{children}</List>
      )}
    </>
  );
}

export function PinButton({id, pinned, onPin, variant = 'ghost'}: {
  id: string; pinned: boolean | undefined; onPin: (id: string, pinned: boolean) => Promise<void>; variant?: 'ghost' | 'secondary';
}) {
  return <Button label={pinned ? 'Unpin' : 'Pin'} size="sm" variant={variant}
    isDisabled={pinned === undefined} onClick={() => void onPin(id, !pinned)} />;
}
