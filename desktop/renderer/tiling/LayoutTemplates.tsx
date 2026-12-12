import {useState} from 'react';
import {Banner} from '@astryxdesign/core/Banner';
import {ClickableCard} from '@astryxdesign/core/ClickableCard';
import {Dialog, DialogHeader} from '@astryxdesign/core/Dialog';
import {HStack, VStack} from '@astryxdesign/core/Layout';
import {Text} from '@astryxdesign/core/Text';
import {TextInput} from '@astryxdesign/core/TextInput';
import type {ProfileLayoutTile} from '../../shared/profiles';
import {profilesStore, useProfileEditor} from '../profilesStore';
import {isBuiltinTile, type BuiltinTile} from '../../shared/layout';
import {TILE_CATALOG} from './catalog';

const pane = (tile: BuiltinTile): ProfileLayoutTile => ({tabs: [tile], active: 0});
const templates = [
  {
    name: 'Development',
    description: 'Files on the left quarter, Chat above Terminal on the right',
    main: {split: 'row', ratio: 1 / 4, a: pane('files'),
      b: {split: 'column', ratio: 2 / 3, a: pane('chat'), b: pane('terminal')}},
  },
  {
    name: 'Code review',
    description: 'Chat on the left third, Diff on the right two-thirds',
    main: {split: 'row', ratio: 1 / 3, a: pane('chat'), b: pane('diff')},
  },
  {name: 'Blank', description: 'One empty pane. Choose your first tile.', main: pane('blank')},
] satisfies {name: string; description: string; main: ProfileLayoutTile}[];

function Preview({node, flex = 1}: {node: ProfileLayoutTile; flex?: number}) {
  if ('split' in node) {
    const Stack = node.split === 'row' ? HStack : VStack;
    return <Stack gap={1} style={{flex}}>
      <Preview node={node.a} flex={node.ratio} />
      <Preview node={node.b} flex={1 - node.ratio} />
    </Stack>;
  }
  const tile = node.tabs[node.active];
  return <VStack align="center" justify="center" style={{flex, borderRadius: 'var(--radius-inner)',
    background: tile === 'chat' ? 'var(--color-accent-muted)' : 'var(--color-background-body)',
    border: tile === 'blank' ? 'thin dashed var(--color-border-emphasized)' : 'thin solid var(--color-border)'}}>
    <Text type="supporting" weight="medium">{tile === 'blank' ? 'Choose a tile' : isBuiltinTile(tile) && TILE_CATALOG[tile].title}</Text>
  </VStack>;
}

export function LayoutTemplates({initialName, switchProfile, onClose}: {
  initialName: string;
  switchProfile: (slug: string) => Promise<void>;
  onClose: () => void;
}) {
  const {snapshot, error, busy, mutate} = useProfileEditor();
  const [name, setName] = useState(initialName);
  const [created, setCreated] = useState<string>();

  function open(template: typeof templates[number]) {
    if (!snapshot?.active || created) return;
    void mutate(async () => {
      const result = await window.omgui.profilesCreate({
        name: name.trim() || template.name, sourceSlug: snapshot.activeSlug, chatFirstPreview: false,
        layout: {main: template.main, hidden: [], windows: []},
      });
      profilesStore().set(result.snapshot);
      setCreated(result.createdSlug);
      await switchProfile(result.createdSlug);
      onClose();
      return undefined;
    });
  }

  const close = (open: boolean) => { if (!open && !busy) onClose(); };
  const problem = error ?? snapshot?.activeError;
  return <Dialog isOpen aria-label="Layout templates" width="min(94vw, 48rem)" onOpenChange={close}>
    <VStack gap={3} width="100%">
      <DialogHeader title="Layout templates" hasDivider={false} onOpenChange={close} />
      <Text>Choose a layout to open it in a new profile. Switch back anytime in Profiles.</Text>
      <TextInput label="Profile name" isOptional placeholder="Use the template name" value={name} onChange={setName}
        isDisabled={busy || !!created} width="100%" />
      {problem && <Banner status="error" container="section" role="alert" collapsible={false}
        title={created ? `Created ${created}, but couldn't switch. Select Switch in Profiles to try again.` : 'Could not open layout'}
        description={problem} />}
      <HStack gap={3} wrap="wrap">
        {templates.map(template => <VStack key={template.name} style={{flex: '1 1 12rem'}}>
          <ClickableCard label={template.name} width="100%" padding={2} isDisabled={!snapshot?.active || busy || !!created}
            onClick={() => void open(template)}>
            <VStack gap={2}>
              <VStack role="img" aria-label={template.description} height="8rem">
                <Preview node={template.main} />
              </VStack>
              <Text weight="semibold" justify="center" display="block">{template.name}</Text>
            </VStack>
          </ClickableCard>
        </VStack>)}
      </HStack>
    </VStack>
  </Dialog>;
}
