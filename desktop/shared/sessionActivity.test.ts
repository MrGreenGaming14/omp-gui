import assert from 'node:assert/strict';
import {test} from 'node:test';
import {
  SESSION_ACTIVITY_MAX_QUESTION_LENGTH,
  parseAgentTranscriptPayload,
  parseAgentTranscriptPreview,
  parseBtwRecord,
  parseBtwSnapshot,
  parseHarnessesOverview,
  parseNodeId,
  parseRewindResult,
  parseSessionActivitySnapshot,
  parseSessionTreeSnapshot,
  sessionActivityRequests,
} from './sessionActivity';

const sessionId = '0123456789abcdef0123456789abcdef';

test('sessionActivityRequests validates channels, arity, IDs, questions, and executable paths', () => {
  assert.deepEqual(sessionActivityRequests.sessionActivity.parse([sessionId]), [sessionId]);
  assert.deepEqual(sessionActivityRequests.sessionTimeline.parse([sessionId, null]), [sessionId, null]);
  assert.deepEqual(sessionActivityRequests.sessionTimeline.parse([sessionId, '0']), [sessionId, '0']);
  assert.deepEqual(sessionActivityRequests.sessionTimeline.parse([sessionId, '18446744073709551615']),
    [sessionId, '18446744073709551615']);
  for (const revision of ['01', '18446744073709551616', -1, 0, undefined]) {
    assert.throws(() => sessionActivityRequests.sessionTimeline.parse([sessionId, revision]));
  }
  assert.throws(() => sessionActivityRequests.sessionTimeline.parse(['../../journal', null]));
  assert.deepEqual(sessionActivityRequests.sessionAgentTranscript.parse([sessionId, 7]), [sessionId, 7]);
  assert.deepEqual(sessionActivityRequests.sessionAgentDetach.parse([sessionId, 2]), [sessionId, 2]);
  assert.deepEqual(sessionActivityRequests.sessionJobStop.parse([sessionId, 3]), [sessionId, 3]);
  assert.deepEqual(sessionActivityRequests.sessionTree.parse([sessionId]), [sessionId]);
  assert.deepEqual(sessionActivityRequests.sessionTreeFork.parse([sessionId, 4]), [sessionId, 4]);
  assert.deepEqual(sessionActivityRequests.sessionTreeRewind.parse([sessionId, 5]), [sessionId, 5]);
  assert.deepEqual(sessionActivityRequests.sessionBtw.parse([sessionId]), [sessionId]);
  assert.deepEqual(
    sessionActivityRequests.sessionBtwAsk.parse([sessionId, 'What failed?', null]),
    [sessionId, 'What failed?', null],
  );
  assert.deepEqual(
    sessionActivityRequests.sessionBtwAsk.parse([sessionId, 'Explain more', 'btw-1']),
    [sessionId, 'Explain more', 'btw-1'],
  );
  assert.deepEqual(sessionActivityRequests.sessionBtwCancel.parse([sessionId, null]), [sessionId, null]);
  assert.deepEqual(sessionActivityRequests.harnessesOverview.parse([]), []);
  assert.deepEqual(sessionActivityRequests.harnessesSetDefault.parse(['claude-code']), ['claude-code']);
  assert.deepEqual(sessionActivityRequests.harnessesChooseExecutable.parse(['omp']), ['omp']);
  assert.deepEqual(sessionActivityRequests.harnessesResetExecutable.parse(['omp']), ['omp']);
  // The renderer can't hand the host a program path.
  assert.throws(() => sessionActivityRequests.harnessesChooseExecutable.parse(['omp', '/tmp/evil']));

  assert.throws(() => sessionActivityRequests.sessionActivity.parse([sessionId, 1]));
  assert.throws(() => sessionActivityRequests.sessionActivity.parse(['bad/session']));
  assert.throws(() => sessionActivityRequests.sessionActivity.parse(['.hidden']));
  assert.throws(() => sessionActivityRequests.sessionActivity.parse(['']));
  assert.throws(() => sessionActivityRequests.sessionJobStop.parse([sessionId, 0]));
  assert.throws(() => sessionActivityRequests.sessionJobStop.parse([sessionId, 1.5]));
  assert.throws(() => sessionActivityRequests.sessionBtwAsk.parse([sessionId, '   ', null]));
  assert.throws(() =>
    sessionActivityRequests.sessionBtwAsk.parse([
      sessionId,
      'x'.repeat(SESSION_ACTIVITY_MAX_QUESTION_LENGTH + 1),
      null,
    ]),
  );
  assert.throws(() => sessionActivityRequests.sessionBtwAsk.parse([sessionId, 'hi', 'bad\nrec']));
  assert.throws(() => sessionActivityRequests.harnessesSetDefault.parse(['omp/evil']));
  assert.throws(() => parseNodeId(-1));
});

test('parseSessionActivitySnapshot accepts valid payload and rejects malformed variants', () => {
  const payload = {
    sessionId,
    waitBlocked: true,
    nowMs: 1_700_000_000_000,
    agents: [
      {
        nodeId: 11,
        id: 'reviewer',
        childSessionId: sessionId,
        presence: 'live',
        title: 'reviewer: inspect auth',
        fullTitle: 'reviewer: inspect auth middleware',
        statusLabel: 'Running',
        tone: 'accent',
        running: true,
        pending: false,
        waitingForInput: false,
        waitingOn: true,
        delegatedAccess: 'read-only',
        detached: false,
        elapsedMs: 4200,
        output: 'line 1\nline 2',
        outputPreview: 'line 2',
        canOpen: true,
        canOpenSession: true,
        hasTranscript: true,
        canDetach: true,
        canStop: true,
        summary: {
          model: 'anthropic/claude-sonnet-4-5',
          modelShort: 'claude-sonnet-4-5',
          totalTokens: 1200,
          contextTokens: 900,
          contextWindow: 200000,
          contextPercent: 1,
          cost: 0.012,
          costLabel: '$0.0120',
          activity: 'reading auth.rs',
        },
        details: {
          sections: [
            {
              title: 'Identity',
              fields: [
                {label: 'Agent ID', value: 'reviewer'},
                {label: 'Started', value: 'just now', timestampMs: 1_699_999_995_800},
              ],
            },
          ],
        },
      },
    ],
    jobs: [
      {
        nodeId: 12,
        title: 'cargo test',
        statusLabel: 'Failed',
        tone: 'danger',
        running: false,
        exitCode: 101,
        elapsedMs: 9100,
        detached: false,
        waitingOn: false,
        canStop: false,
        output: 'test failed',
        outputPreview: 'test failed',
      },
    ],
  };

  const parsed = parseSessionActivitySnapshot(JSON.stringify(payload));
  assert.equal(parsed.waitBlocked, true);
  assert.equal(parsed.agents[0]?.details?.sections[0]?.title, 'Identity');
  assert.equal(parsed.jobs[0]?.exitCode, 101);

  assert.throws(() => parseSessionActivitySnapshot(JSON.stringify({...payload, waitBlocked: 'yes'})));
  assert.throws(() =>
    parseSessionActivitySnapshot(
      JSON.stringify({...payload, agents: [{...payload.agents[0], presence: 'unknown'}]}),
    ),
  );
  assert.throws(() =>
    parseSessionActivitySnapshot(
      JSON.stringify({...payload, jobs: [{...payload.jobs[0], nodeId: 0}]}),
    ),
  );
});

test('parseAgentTranscriptPayload validates embedded transcript payloads', () => {
  const parsed = parseAgentTranscriptPayload(
    JSON.stringify({
      title: 'reviewer',
      transcript: {
        messages: [{id: 'm1', role: 'assistant', text: 'Done'}],
        status: 'idle',
        working: false,
        decisions: [],
      },
    }),
  );
  assert.equal(parsed.title, 'reviewer');
  assert.equal(parsed.transcript.messages[0]?.text, 'Done');
  assert.throws(() => parseAgentTranscriptPayload(JSON.stringify({title: 'x'})));
});

test('parseAgentTranscriptPreview keeps tool disclosures and rejects malformed rows', () => {
  const activity = {kind: 'command', label: 'Ran npm test', status: 'done', durationMs: 4,
    preview: {kind: 'command', input: 'npm test', output: 'ok'}} as const;
  assert.deepEqual(parseAgentTranscriptPreview(JSON.stringify([
    {id: '1', role: 'assistant', text: 'one\n\nthree'}, {id: '2', role: 'tool', text: '', activity},
  ])), [{id: '1', role: 'assistant', text: 'one\n\nthree'}, {id: '2', role: 'tool', text: '', activity}]);
  assert.throws(() => parseAgentTranscriptPreview(JSON.stringify({messages: []})), /Invalid transcript messages/);
  assert.throws(() => parseAgentTranscriptPreview(JSON.stringify([{id: 1, role: 'user', text: ''}])), /index 0/);
  assert.throws(() => parseAgentTranscriptPreview(JSON.stringify([
    {id: '1', role: 'tool', text: '', activity: {...activity, kind: 'shell'}},
  ])), /Invalid transcript activity/);
});

test('parseSessionTreeSnapshot and parseRewindResult enforce strict contracts', () => {
  const tree = parseSessionTreeSnapshot(
    JSON.stringify({
      currentId: sessionId,
      rows: [
        {
          rowId: `session:${sessionId}`,
          kind: 'session',
          depth: 0,
          sessionId,
          label: 'Main session',
          harness: 'omp',
          delegated: false,
          isCurrent: true,
          onPath: true,
          hasChildren: true,
        },
        {
          rowId: `turn:${sessionId}:5`,
          kind: 'turn',
          depth: 1,
          sessionId,
          label: 'Check tile parity',
          delegated: false,
          isCurrent: false,
          onPath: false,
          hasChildren: false,
          turnNodeId: 5,
          seq: 1,
        },
      ],
    }),
  );
  assert.equal(tree.rows.length, 2);
  assert.equal(tree.rows[1]?.turnNodeId, 5);
  assert.throws(() =>
    parseSessionTreeSnapshot(
      JSON.stringify({
        currentId: sessionId,
        rows: [{rowId: 'bad', kind: 'invalid', depth: 0, sessionId, label: 'x', delegated: false, isCurrent: false, onPath: false, hasChildren: false}],
      }),
    ),
  );

  assert.deepEqual(
    parseRewindResult(JSON.stringify({status: 'ok', draft: 'Restore me', message: null})),
    {status: 'ok', draft: 'Restore me', message: null},
  );
  assert.deepEqual(
    parseRewindResult(JSON.stringify({status: 'recovery', draft: 'Recovered', message: 'Preserved original'})),
    {status: 'recovery', draft: 'Recovered', message: 'Preserved original'},
  );
  assert.throws(() => parseRewindResult(JSON.stringify({status: 'broken', draft: null, message: null})));
});

test('parseBtwSnapshot, parseBtwRecord, and parseHarnessesOverview reject invalid records', () => {
  const recordJson = JSON.stringify({
    id: 'btw-1',
    question: 'Why did build fail?',
    answer: 'Missing export.',
    status: 'done',
    error: null,
    followUps: [{question: 'Which file?', answer: 'lib.rs', status: 'done', error: null}],
    updatedAt: 1700000,
  });
  const rec = parseBtwRecord(recordJson);
  assert.equal(rec.followUps.length, 1);

  const btw = parseBtwSnapshot(
    JSON.stringify({
      available: true,
      bound: true,
      running: false,
      reason: null,
      records: [JSON.parse(recordJson)],
    }),
  );
  assert.equal(btw.records[0]?.id, 'btw-1');
  assert.throws(() => parseBtwSnapshot(JSON.stringify({available: true, bound: true, running: false, reason: 42, records: []})));

  const harnesses = parseHarnessesOverview(
    JSON.stringify({
      defaultId: 'omp',
      harnesses: [
        {
          id: 'omp',
          label: 'omp',
          program: 'omp',
          serverUrl: false,
          isDefault: true,
          available: true,
          status: 'ready',
          version: '19.4.4',
          detail: 'Installed',
          executable: '/usr/bin/omp',
          configured: null,
          recoveryHint: null,
        },
      ],
    }),
  );
  assert.equal(harnesses.defaultId, 'omp');
  assert.equal(harnesses.harnesses[0]?.status, 'ready');
  assert.throws(() =>
    parseHarnessesOverview(
      JSON.stringify({
        defaultId: 'omp',
        harnesses: [{...harnesses.harnesses[0], status: 'exploding'}],
      }),
    ),
  );
});
