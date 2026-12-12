import {parseSessionId} from './sessionId';
import {requestsFor} from './request';

export type UsageMode = 'history' | 'live';
export const USAGE_REFRESH_MS = 300_000;

export interface UsageLimit {
  label: string;
  window: string;
  fraction: number | null;
  resetsAt: number | null;
  reportedAt: number | null;
}

export interface UsageAccount {
  label: string;
  status: 'report' | 'signed-in' | 'unlinked-report' | 'unlinked-sign-in';
  limits: UsageLimit[];
  savedResets: number;
  usableResets: number;
  /** Why a reported usable reset cannot currently be redeemed here. */
  resetUnavailable?: 'invalid-credential' | 'refresh-required';
  /** Host-issued ticket deadline, never a credential identifier. */
  resetExpiresAt?: number;
  resetTarget: string | null;
}

export interface UsageProvider {
  id: string;
  name: string;
  accounts: UsageAccount[];
  capacity: string | null;
}

export interface UsageReport {
  generatedAt: number | null;
  showSummary: boolean;
  providers: UsageProvider[];
  reportError: string | null;
}
export interface SessionUsageMetric {
  /** Null is unreported, distinct from a measured zero. */
  value: number | null;
  partial: boolean;
}

export interface SessionUsage {
  cost: SessionUsageMetric;
  tokens: SessionUsageMetric;
}

export function parseSessionUsage(json: string): SessionUsage {
  const value = JSON.parse(json) as Record<string, unknown>;
  const metric = (key: 'cost' | 'tokens'): SessionUsageMetric => {
    const row = value?.[key] as Record<string, unknown> | undefined;
    if (!row || typeof row.partial !== 'boolean' ||
      !(row.value === null || typeof row.value === 'number' && Number.isFinite(row.value) && row.value >= 0 &&
        (key === 'cost' || Number.isSafeInteger(row.value)))) {
      throw new TypeError('Invalid session usage');
    }
    return {value: row.value as number | null, partial: row.partial};
  };
  return {cost: metric('cost'), tokens: metric('tokens')};
}


export interface UsageApi {
  usageReport(mode: UsageMode, refresh: boolean): Promise<UsageReport>;
  usageRedeemReset(target: string): Promise<void>;
  sessionUsage(id: string): Promise<SessionUsage>;
}

const request = requestsFor<UsageApi>();

export const usageRequests = {
  usageReport: request('usageReport', 2, ([mode, refresh]) => {
    if ((mode !== 'history' && mode !== 'live') || typeof refresh !== 'boolean') {
      throw new TypeError('Invalid usage request');
    }
    return [mode, refresh];
  }),
  usageRedeemReset: request('usageRedeemReset', 1, ([target]) => {
    if (typeof target !== 'string' || !/^[\da-f]{8}-(?:[\da-f]{4}-){3}[\da-f]{12}$/.test(target)) {
      throw new TypeError('Invalid usage reset ticket');
    }
    return [target];
  }),
  sessionUsage: request('sessionUsage', 1, ([id]) => [parseSessionId(id)]),
};
