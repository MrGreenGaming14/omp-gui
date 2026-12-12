import assert from 'node:assert/strict';
import {test} from 'node:test';
import {createActionSession} from './actionSession';

test('a run can move the target away from the session selected before it started', () => {
  const session = createActionSession('old-session');
  session.move(null);
  assert.equal(session.resolve(), null, 'session.new targets the new-session draft');
  session.move('next-session');
  assert.equal(session.resolve(), 'next-session');
});

test('an unresolved navigation fails closed instead of reusing the previous selection', () => {
  const session = createActionSession('old-session');
  session.move(undefined);
  assert.throws(() => session.resolve(), /could not resolve the destination session/);
});

test('two prompts after New Session send to the same newly launched session', async () => {
  const session = createActionSession('old-session');
  session.move(null);

  const launched = await session.promptTarget(async () => 'new-session');
  const subsequent = await session.promptTarget(async () => assert.fail('started a second session'));

  assert.deepEqual([launched, subsequent], ['new-session', 'new-session']);
});

test('a cancelled launch does not route a prompt back to the previous session', async () => {
  const session = createActionSession('old-session');
  session.move(null);
  await assert.rejects(session.promptTarget(async () => undefined), /could not start the destination session/);
  assert.equal(session.resolve(), null);
});

test('a late launch from one run cannot change the destination of another', async () => {
  const first = createActionSession(null);
  const launching = first.promptTarget(async () => 'launched');
  const second = createActionSession('current');
  assert.equal(second.resolve(), 'current');
  second.move('next-session');
  assert.equal(await launching, 'launched');
  assert.equal(second.resolve(), 'next-session');
});
