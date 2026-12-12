import {useCallback, useEffect, useRef, useState, type ReactNode} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {Dialog, DialogHeader} from '@astryxdesign/core/Dialog';
import {Icon, type IconName} from '@astryxdesign/core/Icon';
import {HStack, VStack} from '@astryxdesign/core/Layout';
import {Text} from '@astryxdesign/core/Text';
import {useToast} from '@astryxdesign/core/Toast';
import type {ButtonAction, PreparedButton, ProfileButton, ProfileButtonContext} from '../shared/profiles';
import {analyzePreparedButton, executeMappedActions, type RendererActionHost} from './buttonActions';
import {profileError} from './profilesStore';

// Profile icon names (Lucide files) that have an Astryx glyph; other buttons show their label.
const BUTTON_ICONS: Readonly<Record<string, IconName>> = {
  'arrow-up': 'arrowUp', check: 'check', 'chevron-down': 'chevronDown', 'chevron-left': 'chevronLeft',
  'chevron-right': 'chevronRight', 'circle-check': 'success', 'circle-x': 'error', clock: 'clock', timer: 'clock',
  ellipsis: 'moreHorizontal', 'external-link': 'externalLink', layout: 'viewColumns', mic: 'microphone',
  panels: 'viewColumns', search: 'search', square: 'stop', 'triangle-alert': 'warning', wrench: 'wrench',
};

export function buttonIcon(button: Pick<ProfileButton, 'icon'>): IconName | undefined {
  return button.icon && Object.hasOwn(BUTTON_ICONS, button.icon) ? BUTTON_ICONS[button.icon] : undefined;
}

type ButtonRun = {id: string; cancel?: () => void};
type Pending = {button: ProfileButton; prepared: PreparedButton; answer(approved: boolean): void};
type ShellAction = {kind: 'shell'; value: string};

function describeAction(action: ButtonAction): string {
  if (action.kind === 'set') return `Set ${action.key} = ${action.value}`;
  switch (action.kind) {
    case 'command': return `Run command ${action.value}`;
    case 'prompt': return action.value.trim() ? `Send prompt: ${action.value}` : 'Send an empty prompt (no-op)';
    case 'insert': return `Insert into the draft: ${action.value}`;
    case 'shell': return `Shell: ${action.value}`;
    case 'open': return `Open tile ${action.value}`;
    case 'close': return `Close tile ${action.value}`;
    case 'focus': return `Focus tile ${action.value}`;
    case 'theme': return `Switch to theme ${action.value}`;
    case 'profile': return `Switch to profile ${action.value}`;
    case 'notify': return `Show notice: ${action.value}`;
    case 'copy': return `Copy to the clipboard: ${action.value}`;
  }
}

/**
 * Runs profile buttons through the native compiler. Every plan is short-lived and belongs
 * to this window; shell commands and imported effects are confirmed before any run.
 */
export function useButtonRunner(
  host: () => Omit<RendererActionHost, 'notify' | 'runShell'>,
  slug: string | null,
  context: () => ProfileButtonContext,
) {
  const toast = useToast();
  const running = useRef<ButtonRun | undefined>(undefined);
  const [pending, setPending] = useState<Pending>();

  useEffect(() => () => {
    running.current?.cancel?.();
    running.current = undefined;
  }, []);

  const run = useCallback(async (button: ProfileButton) => {
    if (!slug) {
      toast({body: 'No active profile to run this button from.', type: 'error'});
      return;
    }
    // One run at a time: sequential navigation and prompts share one destination.
    if (running.current) {
      toast({body: running.current.id === button.id
        ? `Button “${button.label}” is already running.`
        : 'Wait for the running button to finish.'});
      return;
    }

    const runState: ButtonRun = {id: button.id};
    running.current = runState;
    let plan: PreparedButton | undefined;
    try {
      const controls = host();
      const prepared = await window.omgui.profilesPrepareButton(slug, button.id, context());
      plan = prepared;
      if (running.current !== runState) return;
      const analysis = analyzePreparedButton(prepared);
      if (!analysis.runnable) {
        toast({body: `Button “${button.label}” can't run here. ${analysis.reason}`, type: 'error'});
        return;
      }
      if (analysis.needsConfirmation) {
        const approved = await new Promise<boolean>(answer => {
          runState.cancel = () => answer(false);
          setPending({button, prepared, answer});
        });
        if (running.current !== runState) return;
        setPending(undefined);
        if (!approved) return;
      }
      let actions = analysis.actions;
      if (prepared.origin === 'imported') {
        // The main process checks the plan's window, TTL, and imported command policy
        // immediately before any imported effect runs.
        plan = await window.omgui.profilesConfirmButton(prepared.id);
        if (running.current !== runState) return;
        const confirmed = analyzePreparedButton(plan);
        if (!confirmed.runnable) throw new Error(confirmed.reason);
        actions = confirmed.actions;
      }
      const planId = plan.id;
      await executeMappedActions(actions, {
        ...controls,
        notify: text => toast({body: text}),
        runShell: index => window.omgui.profilesRunButtonShell(planId, index),
      });
    } catch (error) {
      toast({body: `Button “${button.label}”: ${profileError(error)}`, type: 'error'});
    } finally {
      if (plan) void window.omgui.profilesFinishButton(plan.id).catch(() => {});
      if (running.current === runState) running.current = undefined;
    }
  }, [context, host, slug, toast]);

  const shellActions = pending?.prepared.actions.filter(
    (action): action is ShellAction => action.kind === 'shell',
  ) ?? [];
  const otherActions = pending?.prepared.actions.filter(action => action.kind !== 'shell') ?? [];
  const imported = pending?.prepared.origin === 'imported';
  const dialog: ReactNode = pending && (
    <Dialog
      aria-label={imported ? 'Run imported button' : 'Run shell command'}
      isOpen
      width="min(90vw, 30rem)"
      onOpenChange={open => { if (!open) pending.answer(false); }}
    >
      <VStack gap={3}>
        <DialogHeader
          title={imported ? 'Run imported button?' : 'Run shell command?'}
          onOpenChange={open => { if (!open) pending.answer(false); }}
        />
        <Text as="p">
          {imported
            ? `“${pending.button.label}” comes from an imported profile. Review exactly what it will do before it runs.`
            : `“${pending.button.label}” runs shell commands outside Oh My GUI.`}
        </Text>
        {shellActions.length > 0 && (
          <VStack gap={1}>
            <Text weight="semibold">Shell command{shellActions.length === 1 ? '' : 's'}</Text>
            {shellActions.map((action, index) => (
              <Text key={index} type="code" className="buttons-step-code">{action.value}</Text>
            ))}
            <Text type="supporting" color="secondary">Working folder</Text>
            <Text type="code" className="buttons-step-code">{pending.prepared.shellCwd}</Text>
          </VStack>
        )}
        {imported && otherActions.length > 0 && (
          <VStack gap={1}>
            <Text weight="semibold">Other effects from this imported button</Text>
            {otherActions.map((action, index) => (
              <Text key={index} type="code" className="buttons-step-code">{describeAction(action)}</Text>
            ))}
          </VStack>
        )}
        <HStack gap={2} hAlign="end">
          <Button label="Cancel" size="sm" variant="ghost" onClick={() => pending.answer(false)} />
          <Button label="Run once" size="sm" variant="primary" onClick={() => pending.answer(true)} />
        </HStack>
      </VStack>
    </Dialog>
  );
  return {run, dialog};
}

/** One place's profile buttons. */
export function ProfileButtonBar({buttons, label, run}: {buttons: readonly ProfileButton[]; label: string; run: (button: ProfileButton) => void}) {
  if (!buttons.length) return null;
  return (
    <HStack gap={1} vAlign="center" wrap="wrap" role="toolbar" aria-label={label} className="profile-button-bar">
      {buttons.map(button => {
        const icon = buttonIcon(button);
        return (
          <Button key={button.id} label={button.label} tooltip={button.tooltip || button.label} size="sm" variant="ghost"
            isIconOnly={button.iconOnly && icon !== undefined} icon={icon && <Icon icon={icon} size="sm" />}
            onClick={() => run(button)} />
        );
      })}
    </HStack>
  );
}
