import {accountsRequests, type AccountsApi} from './accounts';
import {jamRequests, type JamApi} from './jam';
import {peersRequests, type PeersApi} from './peers';
import {remoteShellRequests, type RemoteShellApi} from './remoteShell';
import {preferencesRequests, type PreferencesApi} from './preferences';
import {profilesRequests, type ProfilesApi} from './profiles';
import {processManagerRequests, type ProcessManagerApi} from './processManager';
import {projectsRequests, type ProjectsApi} from './projects';
import {projectToolsRequests, type ProjectToolsApi} from './projectTools';
import {sessionActivityRequests, type SessionActivityApi} from './sessionActivity';
import {sessionControlsRequests, type SessionControlsApi} from './sessionControls';
import {sessionsRequests, type SessionsApi} from './sessions';
import {surfacesRequests, type SurfacesApi} from './surfaces';
import {updatesRequests, type UpdatesApi} from './updates';
import {usageRequests, type UsageApi} from './usage';
import {voiceRequests, type VoiceApi} from './voice';
import {themeRequests, type ThemeApi} from './theme';
import {domainScreensRequests, type DomainScreensApi} from './domainScreens';
import {toolsRequests, type ToolsApi} from './tools';
import type {Request} from './request';

export type FeatureApi = AccountsApi & JamApi & PeersApi & PreferencesApi & ProfilesApi & ProcessManagerApi & ProjectsApi & ProjectToolsApi & RemoteShellApi & SessionActivityApi & SessionControlsApi & SessionsApi & SurfacesApi & UpdatesApi & UsageApi & VoiceApi & ThemeApi & DomainScreensApi & ToolsApi;

export const features = {
  ...accountsRequests, ...preferencesRequests, ...profilesRequests, ...processManagerRequests, ...projectsRequests, ...sessionActivityRequests, ...sessionControlsRequests,
  ...sessionsRequests, ...surfacesRequests, ...updatesRequests, ...usageRequests, ...voiceRequests, ...projectToolsRequests, ...jamRequests,
  ...themeRequests, ...peersRequests, ...remoteShellRequests, ...domainScreensRequests, ...toolsRequests,
} satisfies {[K in keyof FeatureApi]: Request<Parameters<FeatureApi[K]>, K>};
