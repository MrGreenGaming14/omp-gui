import assert from 'node:assert/strict';
import {test} from 'node:test';
import type {SurfaceEntry, SurfaceInput, SurfacesSnapshot} from '../shared/surfaces';
import {
  activeSurface, browserNote, captureNote, followSurfaces, InputQueue, LAUNCHER, linkAt, nextZoom, placement, tabLabel,
  toSurface, wheelDelta,
} from './surfacesModel';

function entry(uri: string): SurfaceEntry {
  return {uri, name: uri, server: 'browser', mode: 'pixel', width: 800, height: 600, shared: false, version: 0, problem: null};
}

const key = (key: string, code: string, mods: Partial<Record<'shiftKey' | 'ctrlKey' | 'altKey' | 'metaKey', boolean>> = {}) =>
  ({key, code, shiftKey: false, ctrlKey: false, altKey: false, metaKey: false, ...mods});

test('the tile keeps the chosen surface while it is open, else shows the first, or the launcher', () => {
  const open = [entry('surface://browser/1'), entry('surface://docs/2')];
  assert.equal(activeSurface(open, 'surface://docs/2')?.uri, 'surface://docs/2');
  assert.equal(activeSurface(open, 'surface://browser/9')?.uri, 'surface://browser/1', 'a closed choice falls back');
  assert.equal(activeSurface(open, null)?.uri, 'surface://browser/1');
  assert.equal(activeSurface(open, LAUNCHER), null);
  assert.equal(activeSurface([], 'surface://docs/2'), null, 'with nothing open the launcher shows');
});

test('long surface names are shortened in tabs', () => {
  assert.equal(tabLabel('short.pdf'), 'short.pdf');
  assert.equal(tabLabel('a-very-long-document-name.pdf'), 'a-very-long-docum…');
  assert.equal(tabLabel('eighteen chars ok!'), 'eighteen chars ok!');
  assert.equal(tabLabel('sixteen letters  and more'), 'sixteen letters…', 'no space before the ellipsis');
  assert.equal([...tabLabel('😀'.repeat(30))].length, 18);
});

test('browser and capture notes describe surface behavior', () => {
  const snapshot: SurfacesSnapshot = {
    revision: '1', browser: {label: 'Google Chrome', sandbox: true}, capture: 'screencast',
    virtualDisplayUnavailable: null, capturePending: false, open: [], available: [],
  };
  assert.deepEqual(browserNote(snapshot), {text: 'Headless Google Chrome', warning: false});
  assert.equal(browserNote({...snapshot, browser: null}).warning, true);
  assert.match(browserNote({...snapshot, capture: 'virtualDisplay', browser: {label: 'Chromium', sandbox: false}}).text,
    /^Headed Chromium, without Chrome’s sandbox/);
  assert.equal(captureNote(snapshot), null);
  assert.deepEqual(captureNote({...snapshot, virtualDisplayUnavailable: 'needs Linux (Xvfb)'}),
    {text: 'Virtual display unavailable: needs Linux (Xvfb)', warning: true});
  assert.match(captureNote({...snapshot, capturePending: true})!.text, /open browser tabs keep the current capture/);
});

test('pointer positions map onto the fitted picture, and drags clamp to its edges', () => {
  const size = {width: 200, height: 100};
  const place = placement({width: 400, height: 400}, size)!;
  assert.deepEqual(place, {scale: 2, x: 0, y: 100});
  assert.deepEqual(toSurface({x: 100, y: 150}, place, size, false), {x: 50, y: 25});
  assert.equal(toSurface({x: 100, y: 50}, place, size, false), null, 'the letterbox is outside the surface');
  assert.deepEqual(toSurface({x: 450, y: 50}, place, size, true), {x: 199, y: 0});
  assert.equal(placement({width: 0, height: 10}, size), null);
});

test('wheel movement scales to surface pixels in the DOM direction', () => {
  assert.deepEqual(wheelDelta({deltaX: 0, deltaY: 100, deltaMode: 0}, 2, 500), {dx: 0, dy: 50});
  assert.deepEqual(wheelDelta({deltaX: -1, deltaY: 3, deltaMode: 1}, 1, 500), {dx: -40, dy: 120});
  assert.deepEqual(wheelDelta({deltaX: 0, deltaY: 1, deltaMode: 2}, 1, 500), {dx: 0, dy: 500});
  assert.equal(wheelDelta({deltaX: 0, deltaY: 1e9, deltaMode: 0}, 1, 500).dy, 100_000);
});

test('printable keys type text; other keys press and release only what was pressed', async () => {
  const sent: SurfaceInput[] = [];
  const queue = new InputQueue(async input => { sent.push(input); }, error => assert.fail(String(error)));
  assert.equal(queue.key(key('a', 'KeyA'), true), true);
  assert.equal(queue.key(key('a', 'KeyA'), false), false, 'a typed character sends no release');
  assert.equal(queue.key(key('a', 'KeyA', {ctrlKey: true}), true), true);
  assert.equal(queue.key(key('a', 'KeyA'), false), true);
  assert.equal(queue.key(key('a', 'KeyA'), false), false, 'the matching press is no longer held');
  assert.equal(queue.key(key('Enter', 'Enter'), true), true);
  assert.equal(queue.key(key(' ', 'Space'), true), true);
  assert.equal(queue.key(key('Dead', 'Quote'), true), false);
  assert.equal(queue.key(key('Escape', 'Escape'), false), false, 'a release without its press is dropped');
  await settled();
  assert.deepEqual(sent, [
    {kind: 'text', text: 'a'},
    {kind: 'key', key: 'a', code: 'KeyA', pressed: true, modifiers: {...noModifiers, ctrl: true}},
    keyRelease('a', 'KeyA'), keyPress('Enter', 'Enter'), {kind: 'text', text: ' '},
  ]);
});

test('queued input is sent in order, one at a time, with pointer moves collapsed', async () => {
  const sent: SurfaceInput[] = [];
  const failures: unknown[] = [];
  let release!: () => void;
  let finish!: () => void;
  const gate = new Promise<void>(resolve => { release = resolve; });
  const finished = new Promise<void>(resolve => { finish = resolve; });
  const queue = new InputQueue(async input => {
    if (sent.length === 0) await gate;
    sent.push(input);
    if (sent.length === 4) finish();
    if (input.kind === 'text') throw new Error('refused');
  }, error => failures.push(error));

  queue.push({kind: 'mouseMove', x: 1, y: 1});
  queue.push({kind: 'mouseMove', x: 2, y: 2});
  queue.push({kind: 'mouseMove', x: 3, y: 3});
  queue.push({kind: 'text', text: 'x'});
  queue.push({kind: 'mouseMove', x: 4, y: 4});
  assert.equal(queue.size, 3, 'moves behind the first collapse into the newest');
  release();
  await finished;
  assert.deepEqual(sent, [
    {kind: 'mouseMove', x: 1, y: 1},
    {kind: 'mouseMove', x: 3, y: 3},
    {kind: 'text', text: 'x'},
    {kind: 'mouseMove', x: 4, y: 4},
  ]);
  assert.equal(failures.length, 1, 'a refused input is reported and later input still goes');
});

test('zoom steps stay in range and links are found under a page point', () => {
  assert.equal(nextZoom(1, true), 1.25);
  assert.equal(nextZoom(1, false), 0.8);
  assert.equal(nextZoom(4, true), 4);
  assert.equal(nextZoom(0.25, false), 0.25);
  const links = [
    {x: 10, y: 10, width: 20, height: 10, page: 2, url: null},
    {x: 50, y: 50, width: 10, height: 10, page: null, url: 'https://example.com'},
  ];
  assert.deepEqual(linkAt(links, 55, 55), {link: links[1], index: 1});
  assert.deepEqual(linkAt(links, 15, 15)?.link.page, 2);
  assert.equal(linkAt(links, 0, 0), null);
});

const settled = () => new Promise(resolve => setImmediate(resolve));

const noModifiers = {shift: false, ctrl: false, alt: false, meta: false};
const keyPress = (key: string, code: string): SurfaceInput => ({kind: 'key', key, code, pressed: true, modifiers: noModifiers});
const keyRelease = (key: string, code: string): SurfaceInput => ({kind: 'key', key, code, pressed: false, modifiers: noModifiers});
const buttonPress = (x: number, y: number): SurfaceInput =>
  ({kind: 'mouseButton', x, y, button: 'left', pressed: true, modifiers: noModifiers});
const buttonRelease = (x: number, y: number): SurfaceInput =>
  ({kind: 'mouseButton', x, y, button: 'left', pressed: false, modifiers: noModifiers});

test('losing focus releases the keys and buttons the surface still holds, once', async () => {
  const sent: SurfaceInput[] = [];
  const queue = new InputQueue(async input => { sent.push(input); }, error => assert.fail(String(error)));
  queue.push(keyPress('Control', 'ControlLeft'));
  queue.push(buttonPress(10, 20));
  await settled();
  assert.equal(sent.length, 2);
  queue.releaseHeld();
  queue.releaseHeld();
  await settled();
  assert.deepEqual(sent.slice(2), [buttonRelease(10, 20), keyRelease('Control', 'ControlLeft')],
    'the newest press is let go first, and a second release sends nothing more');
});

test('a normal release is not sent twice when focus or capture is lost', async () => {
  const sent: SurfaceInput[] = [];
  const queue = new InputQueue(async input => { sent.push(input); }, error => assert.fail(String(error)));
  queue.push(keyPress('Shift', 'ShiftLeft'));
  queue.push(keyRelease('Shift', 'ShiftLeft'));
  await settled();
  queue.releaseHeld();
  await settled();
  assert.equal(sent.length, 2, 'focus loss has nothing left to release');

  queue.push(keyPress('Shift', 'ShiftLeft'));
  await settled();
  queue.releaseHeld();
  queue.push(keyRelease('Shift', 'ShiftLeft'));
  await settled();
  assert.deepEqual(sent.slice(2).map(input => input.kind === 'key' && input.pressed), [true, false],
    'the physical release arriving after the focus loss is dropped');
});

test('losing pointer capture releases only the button, where the pointer last was', async () => {
  const sent: SurfaceInput[] = [];
  const queue = new InputQueue(async input => { sent.push(input); }, error => assert.fail(String(error)));
  queue.push(keyPress('Shift', 'ShiftLeft'));
  queue.push(buttonPress(1, 2));
  queue.push({kind: 'mouseMove', x: 30, y: 40});
  await settled();
  assert.equal(queue.dragging, true);
  queue.releaseHeld('mouseButton');
  assert.equal(queue.dragging, false);
  assert.equal(queue.push(buttonRelease(50, 60)), false, 'a late pointerup has no matching press');
  await settled();
  assert.deepEqual(sent.at(-1), buttonRelease(30, 40));
  queue.releaseHeld();
  await settled();
  assert.deepEqual(sent.at(-1), keyRelease('Shift', 'ShiftLeft'), 'the held key is still released on focus loss');
});

test('a key still queued when focus is lost is pressed and released in order', async () => {
  const sent: SurfaceInput[] = [];
  let open!: () => void;
  const blocked = new Promise<void>(resolve => { open = resolve; });
  const queue = new InputQueue(async input => {
    if (sent.length === 0) await blocked;
    sent.push(input);
  }, error => assert.fail(String(error)));
  queue.push({kind: 'mouseMove', x: 1, y: 1});
  queue.push(keyPress('Shift', 'ShiftLeft'));
  queue.releaseHeld();
  open();
  await settled();
  assert.deepEqual(sent, [{kind: 'mouseMove', x: 1, y: 1}, keyPress('Shift', 'ShiftLeft'),
    keyRelease('Shift', 'ShiftLeft')]);
});

test('closing the queue drops stale input but releases what the surface received', async () => {
  const sent: SurfaceInput[] = [];
  let open!: () => void;
  const blocked = new Promise<void>(resolve => { open = resolve; });
  const queue = new InputQueue(async input => {
    if (sent.length === 0) await blocked;
    sent.push(input);
  }, error => assert.fail(String(error)));
  queue.push(keyPress('Control', 'ControlLeft'));
  queue.push({kind: 'mouseMove', x: 5, y: 6});
  queue.push(buttonPress(5, 6));
  queue.push({kind: 'text', text: 'x'});
  queue.push(keyPress('Alt', 'AltLeft'));
  queue.close();
  queue.push(keyPress('Shift', 'ShiftLeft'));
  open();
  await settled();
  assert.deepEqual(sent, [keyPress('Control', 'ControlLeft'), keyRelease('Control', 'ControlLeft')],
    'the press in flight is released; input never sent is dropped, including a queued press');
});

test('closing keeps a release queued behind a delivered press', async () => {
  const sent: SurfaceInput[] = [];
  let open!: () => void;
  const blocked = new Promise<void>(resolve => { open = resolve; });
  const queue = new InputQueue(async input => {
    if (sent.length === 0) await blocked;
    sent.push(input);
  }, error => assert.fail(String(error)));
  queue.push(keyPress('Tab', 'Tab'));
  queue.push(keyRelease('Tab', 'Tab'));
  queue.push({kind: 'text', text: 'y'});
  queue.close();
  open();
  await settled();
  assert.deepEqual(sent, [keyPress('Tab', 'Tab'), keyRelease('Tab', 'Tab')]);
});

test('closing owes one release per delivered press, even when the same button is pressed again', async () => {
  for (const releasedAgain of [false, true]) {
    const sent: SurfaceInput[] = [];
    const queue = new InputQueue(async input => { sent.push(input); }, error => assert.fail(String(error)));
    queue.push(buttonPress(1, 2));
    queue.push(buttonRelease(3, 4));
    queue.push(buttonPress(5, 6));
    if (releasedAgain) queue.push(buttonRelease(7, 8));
    queue.close();
    await settled();
    assert.deepEqual(sent, [buttonPress(1, 2), buttonRelease(3, 4)]);
    assert.equal(queue.dragging, false);
  }
});

test('key repeats reach the surface but blur owes one release and consumes no late keyup', async () => {
  const sent: SurfaceInput[] = [];
  const queue = new InputQueue(async input => { sent.push(input); }, error => assert.fail(String(error)));
  const enter = key('Enter', 'Enter');
  queue.key(enter, true);
  queue.key(enter, true);
  queue.releaseHeld();
  assert.equal(queue.key(enter, false), false);
  await settled();
  assert.deepEqual(sent, [keyPress('Enter', 'Enter'), keyPress('Enter', 'Enter'), keyRelease('Enter', 'Enter')]);
});

test('a closing surface releases through its own queue, never the surface shown next', async () => {
  const first: SurfaceInput[] = [];
  const second: SurfaceInput[] = [];
  const older = new InputQueue(async input => { first.push(input); }, error => assert.fail(String(error)));
  const newer = new InputQueue(async input => { second.push(input); }, error => assert.fail(String(error)));
  older.push(keyPress('Meta', 'MetaLeft'));
  await settled();
  older.close();
  newer.push(keyPress('Shift', 'ShiftLeft'));
  await settled();
  assert.deepEqual(first.map(input => input.kind === 'key' && input.pressed), [true, false]);
  assert.deepEqual(second.map(input => input.kind === 'key' && input.pressed), [true]);
});

function snapshot(revision: string): SurfacesSnapshot {
  return {
    revision, browser: null, capture: 'screencast', virtualDisplayUnavailable: null, capturePending: false, open: [], available: [],
  };
}

test('surface reads stop with the session and a result that lands afterwards is dropped', async () => {
  const reads: (string | null)[] = [];
  const answers: ((value: SurfacesSnapshot | null) => void)[] = [];
  const shown: SurfacesSnapshot[] = [];
  let clears = 0;
  let running = true;
  const loop = followSurfaces(
    revision => new Promise<SurfacesSnapshot | null>(resolve => { reads.push(revision); answers.push(resolve); }),
    next => shown.push(next),
    () => { clears += 1; },
    error => assert.fail(`unexpected failure: ${String(error)}`),
    async () => {},
    () => running,
  );

  answers.shift()!(snapshot('1'));
  await settled();
  assert.deepEqual(reads, [null, '1'], 'the next read passes the revision back');
  assert.deepEqual(shown.map(next => next.revision), ['1']);
  assert.equal(clears, 1);

  running = false;
  answers.shift()!(snapshot('2'));
  await loop;
  assert.deepEqual(shown.map(next => next.revision), ['1'], 'the stopped tile never shows the old session’s surfaces');
});

test('a failed surface read is reported and retried from no revision', async () => {
  const attempts: (string | null)[] = [];
  const errors: unknown[] = [];
  let answer: ((value: SurfacesSnapshot | null) => void) | null = null;
  let retries = 0;
  let running = true;
  const loop = followSurfaces(
    revision => {
      attempts.push(revision);
      return attempts.length === 1
        ? Promise.reject(new Error('offline'))
        : new Promise<SurfacesSnapshot | null>(resolve => { answer = resolve; });
    },
    () => assert.fail('a failed read shows nothing'),
    () => {},
    error => errors.push(error),
    async () => { retries += 1; },
    () => running,
  );

  await settled();
  assert.deepEqual(errors.map(error => (error as Error).message), ['offline']);
  assert.equal(retries, 1);
  assert.deepEqual(attempts, [null, null], 'a retry reads from no revision');
  running = false;
  answer!(null);
  await loop;
});
