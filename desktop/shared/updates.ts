import {requestsFor} from './request';

export const updateProductNames = {
  app: 'Oh My GUI', omp: 'omp', claude: 'Claude Code', codex: 'Codex', agy: 'Antigravity', opencode: 'OpenCode',
} as const;
export type UpdateProductId = keyof typeof updateProductNames;
export type ManagedUpdateProduct = Exclude<UpdateProductId, 'opencode'>;
export type UpdateChannel = 'stable' | 'nightly';

interface UpdateGateReport {
  from: string;
  to: string;
  checks: {label: string; verdict: 'pass' | 'harmful' | 'unrun'; details: string[]}[];
}

export interface UpdateProduct {
  id: UpdateProductId;
  label: string;
  source: string;
  current: string | null;
  installed: string;
  offered: string | null;
  newest: string | null;
  changelog: string;
  lastCheckUnix: number | null;
  staged: string[];
  held: string | null;
  action: 'download' | 'install' | null;
  blocked: string | null;
  gateReport: UpdateGateReport | null;
  error: string | null;
}

export interface UpdatesOverview {
  products: UpdateProduct[];
  channel: UpdateChannel;
  checkIntervalSecs: number;
  githubRequestsLeft: number | null;
  warnings: string[];
}

export interface UpdatesApi {
  updatesOverview(): Promise<UpdatesOverview>;
  updatesCheck(): Promise<UpdatesOverview>;
  updatesSetChannel(channel: UpdateChannel): Promise<UpdatesOverview>;
  updatesDownload(id: ManagedUpdateProduct, version: string): Promise<UpdatesOverview>;
  updatesInstall(id: ManagedUpdateProduct, version: string): Promise<UpdatesOverview | null>;
}

const request = requestsFor<UpdatesApi>();

export function isManagedUpdateProduct(value: unknown): value is ManagedUpdateProduct {
  return value === 'app' || value === 'omp' || value === 'claude' || value === 'codex' || value === 'agy';
}

function isUpdateChannel(value: unknown): value is UpdateChannel {
  return value === 'stable' || value === 'nightly';
}

function parseTarget([id, version]: readonly unknown[]): [ManagedUpdateProduct, string] {
  if (!isManagedUpdateProduct(id) || typeof version !== 'string' || version.length > 256 ||
      !/^\d+\.\d+\.\d+(?:-[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?(?:\+[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?$/.test(version) ||
      /[^0-9A-Za-z+.-]/.test(version)) {
    throw new TypeError('Invalid update target');
  }
  return [id, version];
}

export const updatesRequests = {
  updatesOverview: request('updatesOverview', 0, (): [] => []),
  updatesCheck: request('updatesCheck', 0, (): [] => []),
  updatesSetChannel: request('updatesSetChannel', 1, ([channel]): [UpdateChannel] => {
    if (!isUpdateChannel(channel)) throw new TypeError('Invalid app update channel');
    return [channel];
  }),
  updatesDownload: request('updatesDownload', 2, parseTarget),
  updatesInstall: request('updatesInstall', 2, parseTarget),
};

function record(value: unknown): value is Record<string, unknown> {
  return value !== null && typeof value === 'object' && !Array.isArray(value);
}
function optionalText(value: unknown): value is string | null {
  return value === null || typeof value === 'string';
}
function textList(value: unknown): value is string[] {
  return Array.isArray(value) && value.every(item => typeof item === 'string');
}
function natural(value: unknown): value is number {
  return typeof value === 'number' && Number.isSafeInteger(value) && value >= 0;
}
function gateReport(value: unknown): value is UpdateGateReport | null {
  return value === null || (record(value) && typeof value.from === 'string' && typeof value.to === 'string' &&
    Array.isArray(value.checks) && value.checks.every(check => record(check) && typeof check.label === 'string' &&
      (check.verdict === 'pass' || check.verdict === 'harmful' || check.verdict === 'unrun') && textList(check.details)));
}
function product(value: unknown): value is UpdateProduct {
  return record(value) && typeof value.id === 'string' && Object.hasOwn(updateProductNames, value.id) &&
    typeof value.label === 'string' && typeof value.source === 'string' && typeof value.installed === 'string' &&
    typeof value.changelog === 'string' && optionalText(value.current) && optionalText(value.offered) &&
    optionalText(value.newest) && optionalText(value.held) && optionalText(value.blocked) && optionalText(value.error) &&
    (value.lastCheckUnix === null || natural(value.lastCheckUnix)) && textList(value.staged) && gateReport(value.gateReport) &&
    (value.action === null || (value.blocked === null && isManagedUpdateProduct(value.id) && typeof value.offered === 'string' &&
      (value.action === 'download' || value.action === 'install')));
}
export function parseUpdatesOverview(json: string): UpdatesOverview {
  const value: unknown = JSON.parse(json);
  if (!record(value) || !Array.isArray(value.products) || !value.products.every(product) ||
      !isUpdateChannel(value.channel) || !natural(value.checkIntervalSecs) || value.checkIntervalSecs < 1 ||
      (value.githubRequestsLeft !== null && !natural(value.githubRequestsLeft)) || !textList(value.warnings)) {
    throw new TypeError('Invalid native update overview');
  }
  return {
    products: value.products,
    channel: value.channel,
    checkIntervalSecs: value.checkIntervalSecs,
    githubRequestsLeft: value.githubRequestsLeft,
    warnings: value.warnings,
  };
}

export function updateCount(products: readonly UpdateProduct[]): number {
  return products.filter(product => product.current !== null && (product.offered !== null || product.held !== null)).length;
}
