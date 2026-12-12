import type {IconName} from '@astryxdesign/core/Icon';
import type {BuiltinTile} from '../../shared/layout';

export type TileIcon = IconName | 'chat' | 'notes' | 'folder' | 'script';

/**
 * What a built-in tile does while no pane or window shows it. The workbench is the only owner of this policy.
 * - `own`: always rendered with its `shown` flag; the tile stops its own work (Terminal unmounts to stop its shell,
 *   the session tree keeps its collapsed rows).
 * - `slots`: always rendered so Chat and the standalone controls hand back shared portal slots; effects pause.
 * - `retain`: keeps its last tree with effects running, so Notes never reloads over an unsaved note and the
 *   sidebar never takes focus again.
 * - `pause`: keeps its last tree with effects paused; they start again, and reload the tile, when it is shown.
 */
export type TileLifecycle = 'own' | 'slots' | 'retain' | 'pause';

export const TILE_CATALOG = {
  sidebar: {title: 'Sidebar', icon: 'viewColumns', lifecycle: 'retain'},
  chat: {title: 'Chat', icon: 'chat', lifecycle: 'slots'},
  composer: {title: 'Composer', icon: 'arrowUp', lifecycle: 'slots'},
  decisions: {title: 'Decisions', icon: 'checkDouble', lifecycle: 'slots'},
  notes: {title: 'Notes', icon: 'notes', lifecycle: 'retain'},
  files: {title: 'Files', icon: 'folder', lifecycle: 'pause'},
  terminal: {title: 'Terminal', icon: 'script', lifecycle: 'own'},
  'process-manager': {title: 'Process Manager', icon: 'arrowsUpDown', lifecycle: 'own'},
  surfaces: {title: 'Surfaces', icon: 'viewColumns', lifecycle: 'own'},
  diff: {title: 'Diff', icon: 'viewColumns', lifecycle: 'pause'},
  jam: {title: 'Jam', icon: 'folder', lifecycle: 'pause'},
  'jam.board': {title: 'Jam Board', icon: 'chat', lifecycle: 'pause'},
  'jam.graph': {title: 'Jam Graph', icon: 'viewColumns', lifecycle: 'pause'},
  agents: {title: 'Live Agents', icon: 'viewColumns', lifecycle: 'own'},
  jobs: {title: 'Background Jobs', icon: 'clock', lifecycle: 'own'},
  session: {title: 'Session tree', icon: 'arrowsUpDown', lifecycle: 'own'},
  'session-activity': {title: 'Session Activity', icon: 'clock', lifecycle: 'own'},
  btw: {title: 'Side questions', icon: 'chat', lifecycle: 'own'},
  harnesses: {title: 'Harnesses', icon: 'wrench', lifecycle: 'own'},
  tools: {title: 'Tools', icon: 'wrench', lifecycle: 'pause'},
  usage: {title: 'Usage', icon: 'clock', lifecycle: 'pause'},
  'screen.updates': {title: 'Updates', icon: 'arrowUp', lifecycle: 'pause'},
  appearance: {title: 'Appearance', icon: 'wrench', lifecycle: 'pause'},
  sandbox: {title: 'Sandbox', icon: 'folder', lifecycle: 'pause'},
  'screen.sessions': {title: 'Sessions', icon: 'viewColumns', lifecycle: 'pause'},
  'screen.projects': {title: 'Projects', icon: 'folder', lifecycle: 'pause'},
  'screen.models': {title: 'Models', icon: 'viewColumns', lifecycle: 'pause'},
  'screen.agents': {title: 'Agent Definitions', icon: 'notes', lifecycle: 'pause'},
  'screen.workflows': {title: 'Workflows', icon: 'arrowsUpDown', lifecycle: 'pause'},
  profiles: {title: 'Profiles', icon: 'wrench', lifecycle: 'pause'},
  buttons: {title: 'Buttons', icon: 'script', lifecycle: 'pause'},
  peers: {title: 'Peers', icon: 'arrowsUpDown', lifecycle: 'pause'},
  'screen.peers': {title: 'Peers screen', icon: 'viewColumns', lifecycle: 'pause'},
  'remote-shell': {title: 'Remote shell', icon: 'script', lifecycle: 'pause'},
  blank: {title: 'Blank', icon: 'viewColumns', lifecycle: 'pause'},
} satisfies Record<BuiltinTile, {title: string; icon: TileIcon; lifecycle: TileLifecycle}>;
