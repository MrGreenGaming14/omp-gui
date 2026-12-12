import assert from 'node:assert/strict';
import {test} from 'node:test';
import {
  parseRustSharingStatus,
  parseStopTicket,
  parseWorkloadGroupId,
  parseWorkloadSnapshot,
  parseWorkloadStopTicket,
  processManagerRequests,
} from './processManager';

const validTicket = '0123456789abcdef0123456789abcdef';

const baseUsage = {
  tasks: 2,
  memory: 4096,
  resident: 2048,
  cpuUsec: 150_000,
  taskLimitHits: 0,
  memoryThrottles: 1,
  oomKills: 0,
};

const baseSnapshot = {
  sampledMs: 1_200,
  sampledAtUnixMs: 1_700_000_000_000,
  protection: {
    kind: 'active',
    limits: {tasks: 8192, memoryHigh: 100_000, memoryMax: 200_000, cpuPercent: 400},
  },
  pressure: {
    available: true,
    state: 'watch',
    enforce: false,
    sampleSeq: 4,
    sampledAtUnixMs: 1_700_000_000_000,
    hostHeadroomPct: 24.5,
    cgroupHeadroomPct: 50.0,
    psiScope: 'omgui',
    memorySomeAvg10Pct: 5.5,
    memoryFullAvg10Pct: 0.25,
    memoryCurrentBytes: 101_000,
    memoryHighBytes: 100_000,
    swapCurrentBytes: 1999,
    swapMaxBytes: 2000,
    memoryHighEvents: 2312276,
    memoryHighDelta: 80,
    oomKillCount: 0,
    lastReason: 'sustained_memory_stalls',
  },
  admission: {delegates: 2, launchReviews: 1, jamAgents: 3, jamPrograms: 4, recovering: false, shadowWouldDefer: 0},
  largestGroupId: '12',
  total: baseUsage,
  groups: [
    {
      id: '12',
      owner: {kind: 'session', sessionId: 'omgui-1', title: 'Fix bug'},
      label: 'Session: Fix bug (omgui-1)',
      state: 'working',
      stateDetail: 'cargo test…',
      paused: false,
      canInterrupt: true,
      canPause: false,
      canResume: false,
      canStop: true,
      usage: baseUsage,
    },
  ],
};

test('validates workload group IDs, stop tickets, and IPC request arity', () => {
  assert.equal(parseWorkloadGroupId('1'), '1');
  assert.equal(parseWorkloadGroupId('18446744073709551615'), '18446744073709551615');
  for (const bad of [null, 1, '', '0', '01', '-1', '1\n', '1a', '18446744073709551616', '../1']) {
    assert.throws(() => parseWorkloadGroupId(bad), /Invalid workload group ID/);
    assert.throws(() => processManagerRequests.processManagerInterrupt.parse([bad]), /Invalid workload group ID/);
    assert.throws(() => processManagerRequests.processManagerPause.parse([bad]), /Invalid workload group ID/);
    assert.throws(() => processManagerRequests.processManagerResume.parse([bad]), /Invalid workload group ID/);
    assert.throws(() => processManagerRequests.processManagerRequestStop.parse([bad]), /Invalid workload group ID/);
    assert.throws(() => processManagerRequests.processManagerConfirmStop.parse([bad, validTicket]), /Invalid workload group ID/);
  }

  assert.equal(parseStopTicket(validTicket), validTicket);
  for (const bad of [null, '', 'short', '0123456789ABCDEF0123456789ABCDEF', 'g'.repeat(32)]) {
    assert.throws(() => parseStopTicket(bad), /Invalid workload stop confirmation/);
    assert.throws(() => processManagerRequests.processManagerConfirmStop.parse(['12', bad]), /Invalid workload stop confirmation/);
  }

  assert.deepEqual(processManagerRequests.processManagerSnapshot.parse([]), []);
  assert.throws(() => processManagerRequests.processManagerSnapshot.parse(['/tmp/other']), /expects 0 arguments/);
  assert.throws(() => processManagerRequests.processManagerInterrupt.parse(['12', '/tmp/other']), /expects 1 arguments/);
  assert.throws(() => processManagerRequests.processManagerConfirmStop.parse(['12']), /expects 2 arguments/);
  assert.deepEqual(
    processManagerRequests.processManagerConfirmStop.parse(['12', validTicket]),
    ['12', validTicket],
  );
});

test('Rust status retains route diagnostics and configured paths but not native-only fields', () => {
  const status = {state: 'active', reason: 'Connected', servers: 1, consumers: 2,
    executable: '/toolchain/rust-analyzer', workspaces: ['/checkout', '/sibling']};
  for (const state of ['off', 'ready', 'active', 'unavailable']) {
    const source = {...status, state, environmentOverride: true, token: 'secret'};
    assert.deepEqual(parseRustSharingStatus(JSON.stringify(source), false), {...status, state, environmentOverride: false});
  }
  for (const invalid of [{state: 'enabled'}, {reason: 1}, {servers: -1}, {consumers: 0.5},
    {workspaces: [true]}, {executable: {}}, {workspaces: ['x'.repeat(4097)]}]) {
    assert.throws(() => parseRustSharingStatus(JSON.stringify({...status, ...invalid}), false));
  }
});

test('supports absent memory history and preserves only consistent, non-identifying peak samples after exit', () => {
  const record = {groupId: '9', sampledAtUnixMs: 1_700_000_000_000, exited: true,
    peakBytes: 100, analyzerBytes: 60, compilerBytes: 30, agentBytes: 10, otherBytes: 0};
  const parse = (recentMemory?: unknown) => parseWorkloadSnapshot(JSON.stringify({...baseSnapshot, recentMemory}));
  assert.equal(parse().recentMemory, undefined);
  assert.deepEqual(parse([{...record, args: ['private'], pid: 42}]).recentMemory, [record]);
  for (const invalid of [null, {}, [null], [{...record, groupId: '0'}], [{...record, sampledAtUnixMs: 1e20}],
    [{...record, exited: 1}], [{...record, analyzerBytes: -1}], [{...record, peakBytes: 90}],
    [{...record, otherBytes: '0'}], Array(33).fill(record)]) {
    assert.throws(() => parse(invalid));
  }
});

test('parses workload snapshots and strips unexpected fields', () => {
  const withExtras = {
    ...baseSnapshot,
    secretPath: '/proc/1/environ',
    pressure: {...baseSnapshot.pressure, raw: 'ignore'},
    admission: {...baseSnapshot.admission, raw: 'ignore'},
    groups: [
      {
        ...baseSnapshot.groups[0],
        pidList: [1234],
        owner: {...baseSnapshot.groups[0].owner, secret: true},
        usage: {...baseUsage, extra: 99},
      },
      {
        id: '13',
        owner: {kind: 'terminal', terminalId: '3', label: 'repo'},
        label: 'Terminal 3: repo',
        state: 'paused',
        stateDetail: 'Paused',
        paused: true,
        canInterrupt: false,
        canPause: false,
        canResume: true,
        canStop: true,
        usage: baseUsage,
      },
    ],
  };

  const parsed = parseWorkloadSnapshot(JSON.stringify(withExtras));
  assert.equal(parsed.groups.length, 2);
  assert.equal('secretPath' in parsed, false);
  assert.equal('raw' in parsed.pressure, false);
  assert.deepEqual(parsed.admission, baseSnapshot.admission);
  assert.equal(parsed.largestGroupId, '12');
  assert.equal('pidList' in parsed.groups[0], false);
  assert.equal('secret' in parsed.groups[0].owner, false);
  assert.equal('extra' in parsed.groups[0].usage, false);
  assert.equal(parsed.groups[1].owner.kind, 'terminal');
  assert.equal(parsed.groups[1].paused, true);

  const unavailable = parseWorkloadSnapshot(
    JSON.stringify({
      ...baseSnapshot,
      protection: {kind: 'unavailable', reason: 'Windows host'},
      pressure: {
        available: false,
        state: 'normal',
        enforce: false,
        sampleSeq: 0,
        sampledAtUnixMs: null,
        hostHeadroomPct: null,
        cgroupHeadroomPct: null,
        psiScope: null,
        memorySomeAvg10Pct: null,
        memoryFullAvg10Pct: null,
        memoryCurrentBytes: null,
        memoryHighBytes: null,
        swapCurrentBytes: null,
        swapMaxBytes: null,
        memoryHighEvents: null,
        memoryHighDelta: null,
        oomKillCount: null,
        lastReason: null,
      },
      admission: null,
      largestGroupId: null,
      groups: [],
    }),
  );
  assert.equal(unavailable.protection.kind, 'unavailable');
  assert.equal(unavailable.pressure.available, false);
  assert.equal(unavailable.pressure.memoryHighEvents, null);
  assert.equal(unavailable.pressure.memoryHighDelta, null);
  assert.equal(unavailable.pressure.oomKillCount, null);
  assert.equal(unavailable.admission, null);
  assert.equal(unavailable.largestGroupId, null);
});

test('preserves reclaim counters independently of kernel OOM events', () => {
  const pressure = {...baseSnapshot.pressure, state: 'hold', lastReason: 'sustained_workload_reclaim'};
  const parsed = parseWorkloadSnapshot(JSON.stringify({...baseSnapshot, pressure}));
  assert.deepEqual(parsed.pressure, pressure);

  // The first sample can report a real zero count without a prior sample for a delta.
  const firstSample = parseWorkloadSnapshot(JSON.stringify({
    ...baseSnapshot,
    pressure: {...baseSnapshot.pressure, state: 'normal', sampleSeq: 1, lastReason: null,
      memoryHighEvents: 0, memoryHighDelta: null, swapCurrentBytes: 0, swapMaxBytes: 0},
  })).pressure;
  assert.equal(firstSample.memoryHighEvents, 0);
  assert.equal(firstSample.memoryHighDelta, null);
  assert.equal(firstSample.swapCurrentBytes, 0);
  assert.equal(firstSample.swapMaxBytes, 0);
});

test('rejects malformed workload snapshots and stop tickets', () => {
  for (const invalid of [
    null,
    [],
    {...baseSnapshot, sampledMs: -1},
    {...baseSnapshot, sampledAtUnixMs: 1.5},
    {...baseSnapshot, protection: {kind: 'unknown'}},
    {...baseSnapshot, protection: {kind: 'active', limits: {...baseSnapshot.protection.limits, tasks: -1}}},
    {...baseSnapshot, pressure: {...baseSnapshot.pressure, state: 'panic'}},
    {...baseSnapshot, pressure: {...baseSnapshot.pressure, hostHeadroomPct: 101}},
    {...baseSnapshot, pressure: {...baseSnapshot.pressure, lastReason: 'other'}},
    {...baseSnapshot, pressure: {...baseSnapshot.pressure, memoryHighDelta: -1}},
    {...baseSnapshot, pressure: {...baseSnapshot.pressure, psiScope: 'other'}},
    {...baseSnapshot, pressure: {...baseSnapshot.pressure, swapMaxBytes: 'max'}},
    {...baseSnapshot, admission: {...baseSnapshot.admission, delegates: 0.5}},
    {...baseSnapshot, admission: {...baseSnapshot.admission, recovering: 1}},
    {...baseSnapshot, largestGroupId: '13'},
    {...baseSnapshot, groups: [{...baseSnapshot.groups[0], usage: {...baseUsage, tasks: 0}}]},
    {...baseSnapshot, total: {...baseUsage, oomKills: -1}},
    {...baseSnapshot, groups: [{...baseSnapshot.groups[0], id: '0'}]},
    {...baseSnapshot, groups: [{...baseSnapshot.groups[0], state: 'killed'}]},
    {...baseSnapshot, groups: [{...baseSnapshot.groups[0], owner: {kind: 'pid', pid: 42}}]},
    {...baseSnapshot, groups: [{...baseSnapshot.groups[0], canStop: 'yes'}]},
    {...baseSnapshot, groups: Array(257).fill(baseSnapshot.groups[0])},
    {...baseSnapshot, groups: [{...baseSnapshot.groups[0], stateDetail: '\uD800'}]},
    {...baseSnapshot, groups: [{...baseSnapshot.groups[0], label: 'x'.repeat(4097)}]},
    {...baseSnapshot, pressure: {...baseSnapshot.pressure, memoryFullAvg10Pct: -0.5}},
  ]) {
    assert.throws(() => parseWorkloadSnapshot(JSON.stringify(invalid)));
  }

  assert.deepEqual(
    parseWorkloadStopTicket(JSON.stringify({ticket: validTicket, groupId: '9', label: 'Job: build', extra: 1})),
    {ticket: validTicket, groupId: '9', label: 'Job: build'},
  );
  assert.throws(() => parseWorkloadStopTicket(JSON.stringify({ticket: 'bad', groupId: '9', label: 'Job'})), /confirmation/);
  assert.throws(() => parseWorkloadStopTicket(JSON.stringify({ticket: validTicket, groupId: '0', label: 'Job'})), /group ID/);
});
