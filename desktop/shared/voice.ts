import {parseSessionId} from './sessionId';
import {requestsFor} from './request';
import {hexToken, nullableString} from './validation';

const phases = ['connecting', 'listening', 'working', 'speaking', 'muted', 'error', 'stopping', 'ended'] as const;
export type VoicePhase = typeof phases[number];

export interface VoiceTurn {
  role: 'user' | 'assistant';
  turn: string;
  text: string;
  isFinal: boolean;
}

export interface VoiceStatus {
  phase: VoicePhase;
  voice: string | null;
  sdpAnswer?: string;
  muted: boolean;
  mutePending: boolean;
  input: number;
  output: number;
  started: boolean;
  turns: VoiceTurn[];
  error: string | null;
}

export interface VoiceApi {
  voiceAvailable(session: string): Promise<boolean>;
  voiceStart(session: string, token: string, sdpOffer?: string): Promise<void>;
  voiceStatus(session: string, token: string): Promise<VoiceStatus | null>;
  voiceMute(session: string, token: string, muted: boolean): Promise<void>;
  voiceStop(session: string, token: string): Promise<VoiceStatus | null>;
}

const request = requestsFor<VoiceApi>();

function scope([session, token]: readonly unknown[]): [session: string, token: string] {
  const id = hexToken(token, 'live voice token');
  return [parseSessionId(session), id];
}

export const voiceRequests = {
  voiceAvailable: request('voiceAvailable', 1, ([session]) => [parseSessionId(session)]),
  voiceStart: {
    channel: 'omgui:voiceStart' as const,
    parse(args: readonly unknown[]): [string, string, string?] {
      if (args.length === 2) return scope(args);
      const offer = args[2];
      if (args.length !== 3 || typeof offer !== 'string' || offer.length > 65536 || !offer.startsWith('v=0\r\n')) {
        throw new TypeError('Invalid live voice offer');
      }
      return [...scope(args), offer];
    },
  },
  voiceStatus: request('voiceStatus', 2, scope),
  voiceMute: request('voiceMute', 3, args => {
    const muted = args[2];
    if (typeof muted !== 'boolean') throw new TypeError('Invalid live voice mute state');
    return [...scope(args), muted];
  }),
  voiceStop: request('voiceStop', 2, scope),
};

function isStatus(value: unknown): value is VoiceStatus {
  if (!value || typeof value !== 'object') return false;
  const {phase, voice, muted, mutePending, input, output, started, turns, error} = value as Record<string, unknown>;
  const answer = (value as Record<string, unknown>).sdpAnswer;
  if (answer !== undefined && (typeof answer !== 'string' || !answer || answer.length > 65536)) return false;
  return phases.some(item => item === phase) && nullableString(voice) &&
    typeof muted === 'boolean' && typeof mutePending === 'boolean' && isLevel(input) && isLevel(output) &&
    typeof started === 'boolean' && nullableString(error) && Array.isArray(turns) && turns.every(isTurn);
}

function isLevel(level: unknown): level is number {
  return typeof level === 'number' && level >= 0 && level <= 1;
}

function isTurn(value: unknown): value is VoiceTurn {
  if (!value || typeof value !== 'object') return false;
  const {role, turn, text, isFinal} = value as Record<string, unknown>;
  return (role === 'user' || role === 'assistant') && typeof turn === 'string' &&
    /^(?:0|[1-9]\d{0,19})$/.test(turn) && typeof text === 'string' && typeof isFinal === 'boolean';
}

export function parseVoiceStatus(raw: string | null | undefined): VoiceStatus | null {
  if (raw == null) return null;
  const value: unknown = JSON.parse(raw);
  if (!isStatus(value)) throw new TypeError('Invalid live voice status');
  return value;
}
