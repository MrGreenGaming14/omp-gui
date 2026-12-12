import assert from 'node:assert/strict';
import {test} from 'node:test';
import type {ProfilesSnapshot} from '../shared/profiles';
import {createProfilesStore} from './profilesStore';

function snapshot(slug: string): ProfilesSnapshot {
  return {
    activeSlug: slug,
    profiles: [{slug, name: slug, isActive: true}],
    active: null,
    activeError: null,
    notices: [],
  };
}

function deferred<T>() {
  let resolve!: (value: T) => void;
  let reject!: (reason?: unknown) => void;
  const promise = new Promise<T>((accept, decline) => { resolve = accept; reject = decline; });
  return {promise, resolve, reject};
}

test('refresh publishes loading, the snapshot, and a read error', async () => {
  const pending = deferred<ProfilesSnapshot>();
  const store = createProfilesStore(() => pending.promise);
  let notifications = 0;
  const unsubscribe = store.subscribe(() => { notifications++; });

  assert.equal(store.getState().loading, false);
  const refresh = store.refresh();
  assert.equal(store.getState().loading, true);
  pending.resolve(snapshot('work'));
  await refresh;
  assert.equal(store.getState().loading, false);
  assert.deepEqual(store.getState().snapshot, snapshot('work'));
  assert.ok(notifications >= 2);

  store.set(snapshot('other'));
  assert.equal(store.getState().snapshot?.activeSlug, 'other');
  unsubscribe();
});

test('a profile edit beats a refresh that started before it', async () => {
  const pending = deferred<ProfilesSnapshot>();
  const store = createProfilesStore(() => pending.promise);
  const refresh = store.refresh();
  store.set(snapshot('newer'));
  pending.resolve(snapshot('older'));
  await refresh;
  assert.equal(store.getState().snapshot?.activeSlug, 'newer');
  assert.equal(store.getState().error, undefined);
  assert.equal(store.getState().loading, false);
});

test('a failed refresh surfaces the message and later reads recover', async () => {
  let fail = true;
  const store = createProfilesStore(async () => {
    if (fail) throw new Error('No profiles');
    return snapshot('work');
  });
  await store.refresh();
  assert.equal(store.getState().error, 'No profiles');
  assert.equal(store.getState().loading, false);

  fail = false;
  await store.refresh();
  assert.equal(store.getState().error, undefined);
  assert.equal(store.getState().snapshot?.activeSlug, 'work');
});

test('a template owns the profile through creation and switch, even after its view leaves', async () => {
  const switching = deferred<ProfilesSnapshot>();
  const store = createProfilesStore(async () => snapshot('original'));
  const leave = store.subscribe(() => {});
  const create = store.edit(async () => {
    store.set(snapshot('original'));
    await store.refresh();
    store.set(await switching.promise);
  });
  leave();
  await store.refresh();
  assert.equal(store.getState().busy, true);
  const saveButton = () => store.edit(async () => store.set(snapshot('wrong')), 'original');
  await assert.rejects(saveButton(), /in progress/);
  switching.resolve(snapshot('created'));
  await create;
  await assert.rejects(saveButton(), /active profile changed/);
  assert.equal(store.getState().snapshot?.activeSlug, 'created');
});

test('a failed edit releases the profile immediately for another action', async () => {
  const store = createProfilesStore(async () => snapshot('original'));
  await assert.rejects(store.edit(async () => { throw new Error('Save failed'); }), /Save failed/);
  await store.edit(async () => store.set(snapshot('retry')));
  assert.equal(store.getState().snapshot?.activeSlug, 'retry');
  assert.equal(store.getState().busy, false);
});
