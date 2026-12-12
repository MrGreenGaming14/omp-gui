// Run from desktop with: xvfb-run -a node renderer/interactionPerformance.browser.mjs
import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdtemp, rm, writeFile} from 'node:fs/promises';
import {createRequire} from 'node:module';
import {tmpdir} from 'node:os';
import {dirname, join} from 'node:path';
import {fileURLToPath} from 'node:url';

if (process.versions.electron) {
  const {app, BrowserWindow} = createRequire(import.meta.url)('electron');
  const file = process.argv.at(-1);
  app.setPath('userData', join(dirname(file), 'electron'));
  app.disableHardwareAcceleration();
  void app.whenReady().then(async () => {
    const window = new BrowserWindow({width: 1200, height: 850});
    await window.loadFile(file);
    const run = source => window.webContents.executeJavaScript(source);
    const mouse = (type, x, y) => window.webContents.sendInputEvent({type, x, y, button: 'left', clickCount: 1});
    const separator = '[role=separator]';
    await run(`until(() => $('${separator}') && $('[aria-label="Zoom level"]'))`);

    let [x, y] = await run(`point('${separator}')`);
    const initial = await run(`value('${separator}')`);
    mouse('mouseDown', x, y);
    await run('until(() => pointerId !== 0)');
    assert.equal(await run(`edit(() => {
      pointer('pointermove', '${separator}', ${x + 25}, ${y});
      pointer('pointermove', '${separator}', ${x + 55}, ${y});
      return value('${separator}');
    })`), initial, 'the pointer burst does not change layout before a frame');
    await run(`until(() => Number(value('${separator}')) > Number('${initial}'))`);
    assert.equal(await run('saved.length'), 0, 'previewing a drag does not persist it');
    mouse('mouseUp', x + 95, y);
    await run('until(() => saved.length === 1)');
    const committed = await run(`value('${separator}')`);
    assert.equal(Number(committed), await run(`Math.round(100 * saved[0].root.ratio)`));
    assert.ok(Number(committed) > Number(initial) + 6, 'capture commits the final, off-handle pointer position');

    [x, y] = await run(`point('${separator}')`);
    const lastPress = await run('presses');
    mouse('mouseDown', x, y);
    await run(`until(() => presses > ${lastPress})`);
    await run(`edit(() => {
      pointer('pointermove', '${separator}', ${x - 100}, ${y});
      pointer('pointercancel', '${separator}', ${x - 100}, ${y});
    })`);
    mouse('mouseUp', x - 100, y);
    await run('settle()');
    assert.equal(await run(`value('${separator}')`), committed, 'cancel discards an unpainted preview');
    assert.equal(await run('saved.length'), 1, 'cancel does not persist a ratio');

    await run(`edit(() => key('.jam-graph-viewport', '0'))`);
    assert.equal(await run('zoom()'), '100%');
    const burst = await run(`edit(() => {
      const horizontal = wheel(0, 50);
      const regular = wheel(-48);
      const pinch = wheel(-48, 0, true);
      return [horizontal, regular, pinch, zoom()];
    })`);
    assert.deepEqual(burst, [false, true, true, '100%'], 'only handled wheel and pinch zoom events are consumed');
    await run(`until(() => zoom() === '122%')`);
    await run(`edit(() => key('.jam-graph-viewport', '+'))`);
    assert.equal(await run('zoom()'), '153%', 'keyboard zoom starts from the complete wheel burst');

    const canvas = '.jam-graph-viewport';
    [x, y] = await run(`(() => {
      const rect = $('${canvas}').getBoundingClientRect();
      return [Math.round(rect.right - 20), Math.round(rect.bottom - 60)];
    })()`);
    const origin = await run('cameraX()');
    const beforePan = await run('presses');
    mouse('mouseDown', x, y);
    await run(`until(() => presses > ${beforePan})`);
    assert.deepEqual(await run(`edit(() => {
      pointer('pointermove', '${canvas}', ${x - 20}, ${y});
      pointer('pointermove', '${canvas}', ${x - 30}, ${y});
      return [cameraX(), wheel(-48)];
    })`), [origin, false], 'a pending pan waits for a frame and does not hijack wheel events');
    await run(`until(() => Math.abs(cameraX() - (${origin} - 30)) < .1)`);
    mouse('mouseUp', x - 65, y);
    await run(`until(() => Math.abs(cameraX() - (${origin} - 65)) < .1)`);

    const node = '[data-node-id=first]';
    await run(`edit(() => key('.jam-graph-viewport', '0'))`);
    [x, y] = await run(`point('${node}')`);
    const beforeNodePress = await run('presses');
    mouse('mouseDown', x, y);
    await run(`until(() => presses > ${beforeNodePress})`);
    await run(`edit(() => pointer('pointermove', '${node}', ${x + 5}, ${y + 6}))`);
    mouse('mouseUp', x + 60, y + 24);
    await run('until(() => actions.length === 1)');
    const position = await run('actions[0].position');
    const expected = await run('expectedPlacement(60, 24)');
    assert.ok(position.every((value, i) => Math.abs(value - expected[i]) < 1e-6), 'node placement uses pointerup, not the last frame');
    assert.equal(await run(`$('${node}').getAttribute('aria-pressed')`), 'false', 'a drag does not select the node');

    await run(`edit(() => { key('.jam-graph-viewport', '+'); })`);
    await run(`edit(() => tab('Notes').click())`);
    await run(`until(() => $('[aria-label="Project notes"] textarea'))`);
    await run(`edit(() => type('[aria-label="Project notes"] textarea', 'unsaved notes'))`);
    await run(`edit(() => tab('Jam Graph').click())`);
    assert.equal(await run('zoom()'), '125%', 'a previously visible conditional tile keeps its camera');
    const view = label => run(`edit(() => [...document.querySelectorAll('.jam-graph-views button')]
      .find(button => button.textContent.trim() === '${label}').click())`);
    const visibleNodes = () => run(`Array.from(document.querySelectorAll('.jam-graph-stage .jam-graph-node-name'), el => el.textContent)`);
    const current = ['first', 'second', 'first@3', 'second@2'];
    assert.deepEqual(await visibleNodes(), current, 'keep current nodes, live visits and failures on the canvas');
    await view('Show 2 completed visits');
    await run(`edit(() => $('[data-node-id="first@2"]').click())`);
    assert.equal(await run(`$('.jam-graph-details h3').textContent`), 'first@2');
    await view('Outline');
    assert.deepEqual(await visibleNodes(), [...current, 'first@2', 'retired']);
    await view('Hide completed visits');
    assert.deepEqual(await visibleNodes(), current);
    assert.equal(await run(`$('.jam-graph-details') === null`), true, 'close the inspector for a hidden visit');
    await view('Canvas');
    assert.deepEqual(await visibleNodes(), current);
    assert.equal(await run('actions.length'), 1, 'view changes do not edit the saved graph layout');
    await run(`edit(() => tab('Notes').click())`);
    await run('settle()');
    assert.equal(await run(`$('[aria-label="Project notes"] textarea').value`), 'unsaved notes', 'tab changes cannot reload over an unsaved note');

    const reveal = await run(`(() => {
      const output = Array.from({length: 20}, (_, n) => 'line ' + n).join('\\n');
      showPreview(output);
      const partial = $('[aria-label="Tool output"]').textContent;
      document.documentElement.dataset.omguiReduceMotion = 'true';
      return {partial, output};
    })()`);
    assert.notEqual(reveal.partial, reveal.output, 'the live preview starts with an animated prefix');
    await run('settle()');
    assert.equal(await run(`$('[aria-label="Tool output"]').textContent`), reveal.output, 'turning on reduced motion flushes the rest of the preview');
    assert.ok(await run('atEnd()'), 'newly revealed lines scroll into view while following');
    await run(`$('.transcript-activity-preview').scrollTop = 0; settle()`);
    await run(`showPreview(${JSON.stringify(reveal.output + '\nlast line')}); settle()`);
    assert.equal(await run(`$('.transcript-activity-preview').scrollTop`), 0, 'growth does not override a user scrolling back');
    await run(`showPreview('first\\nsecond\\n  \\n'); settle()`);
    const contrast = await run(`Array.from($('.transcript-activity-preview').querySelectorAll('code'))
      .filter(line => line.textContent.trim()).map(line => Number(getComputedStyle(line).opacity))`);
    assert.equal(contrast.pop(), 1, 'the last nonblank line stays at full contrast');
    assert.ok(contrast.length === 2 && contrast.every(alpha => alpha >= 0.5 && alpha <= 0.7),
      'earlier command and output lines remain readable but noticeably dimmer');
    for (const kind of ['edit', 'write']) {
      await run(`showFile('${kind}', ${JSON.stringify(reveal.output)}); settle()`);
      assert.ok(await run('atEnd()'), `${kind} follows new file content`);
      assert.ok(await run(`(() => {
        const rows = Array.from(call(0).querySelectorAll('code')).filter(row => row.textContent.trim());
        return getComputedStyle(rows.at(-1)).opacity === '1' && getComputedStyle(rows.at(-2)).opacity < 1;
      })()`), `${kind} emphasizes only the last line`);
    }

    await run(`document.documentElement.dataset.omguiReduceMotion = 'false'; showCalls(0, 'running'); settle()`);
    const frames = await run(`(() => {
      const status = $('#preview .transcript-activity-status');
      const [animation] = status.getAnimations({subtree: true});
      animation.pause();
      return [0.15, 0.5, 0.85].map(phase => {
        animation.currentTime = phase * animation.effect.getTiming().duration;
        return [getComputedStyle(status, '::after').clipPath, status.getBoundingClientRect().width];
      });
    })()`);
    assert.equal(new Set(frames.map(([clip]) => clip)).size, 3, 'a silent call cycles through three dot counts');
    assert.equal(new Set(frames.map(([, width]) => width)).size, 1, 'the status keeps its width across frames');
    for (const status of ['pending', 'awaiting-approval', 'denied', 'cancelled', 'error', 'done']) {
      await run(`showCalls(0, '${status}'); settle()`);
      assert.equal(await run(`$('#preview').getAnimations({subtree: true}).some(a => a instanceof CSSAnimation)`),
        false, `${status} calls do not signal execution`);
    }
    await run(`document.documentElement.dataset.omguiReduceMotion = 'true'`);
    await run(`showCalls(20); settle()`);
    assert.ok(await run('atEnd(call(0)) && atEnd(call(1))'), 'search and read output open at the live tail');
    assert.equal(await run('call(0).textContent'), reveal.output + '\n',
      'one expansion includes the full available output');
    assert.equal(await run(`(() => {
      const prefix = call(0).querySelector('pre').firstElementChild;
      const opacity = Number(getComputedStyle(prefix).opacity);
      return opacity >= 0.5 && opacity <= 0.7 && prefix.textContent;
    })()`), reveal.output.slice(0, reveal.output.lastIndexOf('\n') + 1), 'the final newline does not mute the latest result');
    await run(`call(0).scrollTop = 0; settle()`);
    await run(`showCalls(30); settle()`);
    assert.ok(await run('call(0).scrollTop === 0 && atEnd(call(1))'), 'each disclosure follows independently');
    await run(`call(0).scrollTop = call(0).scrollHeight; settle()`);
    await run(`showCalls(35); settle()`);
    assert.ok(await run('atEnd(call(0))'), 'returning to the bottom resumes following');
    await run(`call(0).scrollTop = 0; settle()`);
    await run(`showCalls(40, 'done'); settle()`);
    assert.ok(await run('call(0).scrollTop === 0 && atEnd(call(1))'), 'completion respects both reading positions');
    if (process.env.OMGUI_SCREENSHOT) {
      await run(`call(1).scrollIntoView({block: 'end'}); settle()`);
      await writeFile(process.env.OMGUI_SCREENSHOT, (await window.webContents.capturePage()).toPNG());
    }
    await run(`document.querySelectorAll('.transcript-activity-trigger')[1].click(); settle()`);
    assert.equal(await run(`document.querySelectorAll('#preview .transcript-activity-preview').length`), 1,
      'collapsing a call leaves only its sibling viewport');
    await run(`document.querySelectorAll('.transcript-activity-trigger')[1].click(); settle()`);
    assert.equal(await run('call(1).scrollTop'), 0, 'reopening a completed call starts at the top');
    await run(`showText('\\x1b[31mfirst\\nlast\\x1b[0m'); settle()`);
    assert.ok(await run(`(() => {
      const el = call(0), pre = el.querySelector('pre');
      const first = pre.firstElementChild.firstElementChild, last = pre.lastElementChild;
      return el.clientHeight === el.scrollHeight && pre.textContent === 'first\\nlast'
        && getComputedStyle(first).color === getComputedStyle(last).color
        && getComputedStyle(last).color !== getComputedStyle(pre).color;
    })()`), 'short output fits and preserves ANSI color across the contrast change');
    await run(`showText('x'.repeat(5000)); settle()`);
    assert.ok(await run(`call(0).scrollWidth === call(0).clientWidth && call(0).scrollHeight > call(0).clientHeight
      && call(0).textContent === 'x'.repeat(5000)`), 'long unbroken results wrap without a second disclosure');

    await run(`showMessages('irc', 'irc'); settle()`);
    assert.deepEqual(await run('visibleIrc()'), ['Message 2'], 'only the latest IRC body is visible in loaded history');
    await run(`showMessages('irc', 'irc', 'irc'); settle()`);
    assert.deepEqual(await run('visibleIrc()'), ['Message 3'], 'a new IRC message folds its predecessor');
    await run(`showMessages('irc', 'irc', 'irc', 'assistant'); settle()`);
    assert.deepEqual(await run('visibleIrc()'), [], 'an assistant response folds the last IRC message');
    await run(`$('.transcript-irc button').click(); settle()`);
    assert.deepEqual(await run('visibleIrc()'), ['Message 1'], 'older messages can be opened individually');
    await run(`$('.transcript-irc button').click(); settle()`);
    assert.deepEqual(await run('visibleIrc()'), []);
    await run(`showMessages('jam', 'irc', 'jam'); settle()`);
    assert.deepEqual(await run('visibleIrc()'), ['Message 3'], 'Jam pings fold like IRC messages');
    await run(`showMessages('jam', 'irc', 'jam', 'user'); settle()`);
    assert.deepEqual(await run('visibleIrc()'), [], 'a newer message folds the last Jam ping');

    await run(`showComposer('ultrathink ' + 'a line of text\\n'.repeat(24)); settle()`);
    const sizes = await run(`(() => {
      const input = $('.composer-input'), mirror = $('.composer-keyword-mirror');
      input.scrollTop = 56;
      return [input.clientWidth, mirror.clientWidth, input.clientHeight, mirror.clientHeight];
    })()`);
    assert.equal(sizes[0], sizes[1], 'the mirror excludes the native scrollbar');
    assert.equal(sizes[2], sizes[3], 'the mirror matches a height-limited textarea');
    await run('settle()');
    const offsets = await run(`[$('.composer-input').scrollTop, $('.composer-keyword-mirror').scrollTop]`);
    assert.ok(offsets[0] > 0);
    assert.equal(offsets[0], offsets[1], 'highlighted text follows native textarea scrolling');

    await run(`remoteViews('panel', 'screen'); settle()`);
    assert.equal(await run('peerReads'), 1, 'two panes join the same pending read');
    await run(`initialPeers.resolve(peerSnapshot()); until(() => $('#screen textarea'))`);
    await run(`edit(() => type('#screen textarea', 'keep me')); remoteViews('panel'); settle()`);
    await run(`remoteViews('screen'); settle()`);
    assert.equal(await run(`$('#screen textarea').value`), 'keep me', 'revealing a session is not a new session');
    await run(`remoteButton('Send').click(); remoteViews(); settle()`);
    await run(`send.reject(Error('refused')); remoteViews('screen'); until(() => $('#screen [role=alert]'))`);
    assert.equal(await run(`$('#screen textarea').value`), 'keep me', 'a refused send retains the draft');
    await run(`remoteButton('Send').click(); send.resolve(); until(() => !$('#screen textarea').value)`);
    assert.deepEqual(await run('sent'), [['1', 'keep me'], ['1', 'keep me']], 'only explicit presses send');
    assert.equal(await run(`remoteButton('Close').getAttribute('aria-disabled')`), null, 'the send settled');

    await run(`window.late = Promise.withResolvers(); remoteViews('screen', 'panel'); until(() => $('#panel button'))`);
    await run(`peerScreen = {kind:'folder', id:'2', folder:'shared', entries:[], path:'', canWrite:true,
      file:{path:'draft', binary:false}}; remoteButton('Check peers now').click();
      until(() => $('#screen textarea')?.value === 'original')`);
    await run(`late.resolve({...peerSnapshot(), screen:{kind:'panel'}}); delete window.late; settle()`);
    assert.equal(await run(`$('#screen textarea')?.value`), 'original', 'a pending read cannot undo an action reply');
    await run(`edit(() => type('#screen textarea', 'unsaved')); remoteViews(); settle()`);
    await run(`remoteViews('screen'); settle()`);
    assert.equal(await run(`$('#screen textarea').value`), 'unsaved', 'a same-file wake cannot overwrite an edit');
    await run(`remoteViews(); peerScreen = {...peerScreen, id:'3'}; remoteViews('screen');
      until(() => $('#screen textarea')?.value === 'replacement')`);

    await run(`remoteViews('shell'); until(() => $('#shell pre')?.textContent === 'start')`);
    await run(`edit(() => type('#shell textarea', 'first')); remoteButton('Run command').click(); remoteViews(); settle()`);
    await run(`write.resolve(); remoteViews('shell'); until(() => $('#shell pre')?.textContent === 'startend')`);
    assert.equal(await run(`$('#shell textarea').value`), '', 'confirmed input clears while hidden');
    await run(`edit(() => type('#shell textarea', 'next')); remoteButton('Run command').click();
      remoteButton('beta · shell').click(); settle()`);
    await run(`edit(() => type('#shell textarea', 'next')); write.resolve(); settle()`);
    assert.equal(await run(`$('#shell textarea').value`), 'next', 'even an identical edit on another shell survives');
    assert.deepEqual(await run('commands'), [['1', 'first'], ['1', 'next']]);

    await run(`roles('tile', 'dialog'); until(() => $('#tile textarea') && $('#dialog textarea'))`);
    assert.equal(await run('roleReads'), 1);
    await run(`edit(() => type('#tile textarea', 'test/large')); roles('dialog');
      edit(() => type('#dialog label:last-of-type textarea', 'test/new')); remoteButton('Save model role').click();
      until(() => $('#dialog [role=status]')?.textContent === 'Model role saved.')`);
    await run(`roles('tile'); settle()`);
    assert.equal(await run(`$('#tile textarea').value`), 'test/large');
    await run(`remoteButton('Save model role').click(); until(() => $('#tile [role=alert]'))`);
    assert.deepEqual(await run('role.fallbacks'), ['test/new'], 'waking a dirty editor cannot authorize overwriting a sibling save');
    assert.equal(await run(`$('#tile textarea').value`), 'test/large', 'conflict preserves the local candidate');
    await run(`remoteButton('Refresh').click(); until(() => $('#tile label:last-of-type textarea').value === 'test/new')`);
    await run(`edit(() => type('#tile textarea', 'test/large')); remoteButton('Save model role').click();
      until(() => $('#tile [role=status]')?.textContent === 'Model role saved.')`);
    assert.deepEqual(await run('role.candidates'), ['test/large']);

    await run(`remoteButton('New role').click(); until(() => $('#tile input'))`);
    await run(`edit(() => type('#tile input', 'FRESH')); edit(() => type('#tile textarea', 'test/stale'));
      window.roleTarget = 'elsewhere'; remoteButton('Save model role').click(); until(() => $('#tile [role=alert]'))`);
    assert.match(await run(`$('#tile [role=alert]').textContent`), /Wrong config target/);
    assert.equal(await run(`$('#tile textarea').value`), 'test/stale');
    const beforeRefresh = await run('roleReads');
    await run(`remoteButton('Refresh').click(); settle()`);
    assert.equal(await run(`$('#tile textarea').value`), '');
    await run(`edit(() => type('#tile textarea', 'test/fresh'))`);
    assert.equal(await run('roleReads'), beforeRefresh + 1);
    assert.equal(await run(`remoteButton('Save model role').matches(':disabled,[aria-disabled=true]')`), false);
    await run(`remoteButton('Save model role').click(); until(() => $('#tile select')?.value === 'FRESH')`);
    assert.equal(await run(`$('#tile textarea').value`), 'test/fresh');

    await run(`workflows('first'); until(() => remoteButton('Edit RAW') && agentReads > 0)`);
    const editWithoutCatalog = async text => {
      await run(`until(() => $('#preview input[list]')?.list?.options.length === 2)`);
      assert.deepEqual(await run(`Array.from($('#preview input[list]').list.options, option => option.value)`), ['@default', 'example:model']);
      assert.equal(await run(`window.selectorReads = 0;
        edit(() => type('#preview input[list]', '@default, example:model'));
        edit(() => type('#preview textarea', '${text}')); selectorReads`), 0,
        'draft edits must not revisit unchanged selector rows');
      assert.equal(await run(`$('#preview textarea').value`), text);
      assert.equal(await run(`$('#preview input[list]').value`), '@default, example:model');
    };
    await editWithoutCatalog('workflow notes');
    for (let i = 0; i < 2; i++) {
      await run(`remoteButton('Edit RAW').click(); until(() => $('#preview textarea[rows]'))`);
      await run(`remoteButton('Edit ROUTE').click(); until(() => $('#preview select'))`);
    }
    await run('settle()');
    assert.equal(await run('agentReads'), 1, 'same-session returns cannot overlap a pending listing');
    await run(`firstListing.resolve({agents:[{name:'obsolete', enabled:true}]}); window.firstListing = null; settle()`);
    assert.doesNotMatch(await run(`$('#preview').innerText`), /obsolete/);
    await run('freshListing.promise');
    await run(`until(() => $('#preview').innerText.includes('after-rename'))`);
    for (const name of ['after-rename', 'changed-in-raw']) {
      await run(`remoteButton('Edit RAW').click(); until(() => $('#preview textarea[rows]'))`);
      await run(`window.agentName = '${name}'; remoteButton('Edit ROUTE').click();
        until(() => $('#preview').innerText.includes(agentName))`);
    }
    assert.equal(await run('routingHits'), 1, 'settled unchanged return reuses only validated routing rows');
    assert.doesNotMatch(await run(`$('#preview').innerText`), /after-rename/);
    await run(`remoteButton('Edit RAW').click(); until(() => $('#preview textarea[rows]'))`);
    const external = await run('agentReads');
    await run(`workflows('elsewhere'); window.workflowPoll = Promise.withResolvers(); workflowPoll.promise`);
    await run('settle()');
    assert.equal(await run('agentReads'), external, 'editing external Markdown stops agent listings');
    await run(`remoteButton('Edit ROUTE').click(); until(() => $('#preview select'))`);
    await run(`edit(() => type('#preview textarea', 'keep my draft')); workflows('slow'); workflows('failed');
      until(() => remoteButton('Retry'))`);
    assert.match(await run(`$('#preview [role=alert]').textContent`), /listing unavailable/);
    await run(`workflows('replacement'); until(() => $('#preview').innerText.includes('replacement'))`);
    await run(`window.staleRows = 0;
      slowAgents.resolve({agents:Array.from({length:1000}, (_, i) => ({
        name:'stale-' + i, get enabled() { window.staleRows++; return true; }
      }))});
      window.slowAgents = null; settle()`);
    assert.equal(await run('staleRows'), 0, 'discarded listings must not project agent rows');
    const routing = await run(`$('#preview').innerText`);
    assert.doesNotMatch(routing, /stale|replacement \(disabled/);
    assert.match(routing, /missing \(disabled or unavailable\)/);
    assert.match(routing, /off \(disabled or unavailable\)/);
    await run(`workflows('slow'); until(() => $('#preview').innerText.includes('slow'))`);
    assert.doesNotMatch(await run(`$('#preview').innerText`), /stale|replacement/);
    assert.doesNotMatch(await run(`$('#preview').innerText`), /missing \(disabled or unavailable\)/);
    await run(`window.child = open('about:blank'); child.opener = null; child.document.body.append($('#preview'));
      window.nextListing = Promise.withResolvers(); until(() => !child.document.hidden)`);
    const popup = BrowserWindow.getAllWindows().find(other => other !== window);
    popup.hide();
    await run(`until(() => child.document.hidden)`);
    const hidden = await run('agentReads');
    await run(`workflows('detached'); settle()`);
    assert.equal(await run('agentReads'), hidden, 'a session change cannot start a hidden listing');
    popup.show();
    window.hide();
    await run('nextListing.promise');
    window.show();
    await run(`until(() => child.document.body.innerText.includes('renamed'))`);
    assert.equal(await run(`child.document.querySelector('textarea').value`), 'keep my draft');
    await run(`document.body.append(child.document.querySelector('#preview')); child.close()`);
    assert.match(await run(`$('#preview').innerText`), /missing \(disabled or unavailable\)/);
    assert.equal(await run(`window.noteReads = 0;
      const description = [...document.querySelectorAll('#preview label')].find(label => label.textContent === 'Description');
      edit(() => type(description.control, 'latest description')); noteReads`), 0,
      'description edits must not revisit routing notes');
    await run(`const retire = [...document.querySelectorAll('#preview select')].find(input => input.labels[0].textContent.startsWith('retire'));
      edit(() => { retire.value = 'disallow'; retire.dispatchEvent(new Event('change', {bubbles:true})); });
      remoteButton('Save workflow').click(); until(() => window.pendingSave)`);
    window.hide();
    await run(`pendingSave.resolve({revision:'saved', workflows:[savedWorkflow]})`);
    window.show();
    await run(`until(() => $('#preview').innerText.includes('Workflow saved.'))`);
    assert.equal(await run(`$('#preview textarea').value`), 'keep my draft');
    assert.deepEqual(await run('savedWorkflow.rules.routing'), [{agent:'missing', note:'Keep this note'}]);
    assert.deepEqual(await run('savedWorkflow.rules.allowed'), ['missing']);
    assert.deepEqual(await run('savedWorkflow.rules.disallowed'), ['retire']);
    assert.equal(await run('savedWorkflow.rules.description'), 'latest description');

    await run(`editors(); until(() => remoteButton('Edit scout') && $('#preview input[type=search]'))`);
    await run(`remoteButton('Edit scout').click(); until(() => $('#preview textarea')?.value === 'original')`);
    await editWithoutCatalog('local prompt');
    await run(`window.pendingDefinitions = Promise.withResolvers(); remoteButton('Refresh agent list').click();
      until(() => window.readingDefinitions)`);
    await run(`window.child = open('about:blank'); child.opener = null; child.document.body.append($('#preview'));
      until(() => !child.document.hidden)`);
    const editors = BrowserWindow.getAllWindows().find(other => other !== window);
    editors.hide();
    await run(`until(() => child.document.hidden)`);
    const beforeHide = await run('editorReads');
    await run(`pendingDefinitions.reject(Error('late error')); window.pendingDefinitions = null;
      window.revision = 'external'; new Promise(resolve => setTimeout(resolve, 1650))`);
    assert.deepEqual(await run('editorReads'), beforeHide, 'hidden editors skip listings, catalog and selection');
    assert.doesNotMatch(await run('child.document.body.textContent'), /late error|changed on disk/);
    window.hide();
    editors.show();
    await run(`Promise.all([nextDefinitions.promise, nextCatalog.promise, nextSelection.promise])`);
    window.show();
    await run(`until(() => child.document.body.textContent.includes('changed on disk'))`);
    assert.equal(await run(`child.document.querySelector('textarea').value`), 'local prompt');
    await run(`document.body.append(child.document.querySelector('#preview')); child.close()`);
    await run(`remoteButton('Reload definition').click(); until(() => $('#preview textarea').value === 'external')`);

    await run(`window.child = open('about:blank'); child.opener = null; until(() => !child.document.hidden)`);
    const models = BrowserWindow.getAllWindows().find(other => other !== window && other.isVisible());
    await run(`modelClock(); workflows('fresh'); until(() => remoteButton('Edit RAW'))`);
    await run(`remoteButton('Edit RAW').click(); until(() => $('#preview textarea')?.value === 'Raw')`);
    await run(`edit(() => type('#preview textarea', 'local')); window.heldPoll = Promise.withResolvers();
      window.pendingSave = null; tickModels(); remoteButton('Save workflow').click(); until(() => window.pendingSave)`);
    await run(`window.workflowDisk = {revision:'saved', workflows:[savedWorkflow]};
      pendingSave.resolve(workflowDisk); until(() => $('#preview').innerText.includes('Workflow saved.'))`);
    await run(`heldPoll.resolve({revision:'old', workflows:[]}); window.heldPoll = null; settle()`);
    await run(`tickModels(); settle()`);
    assert.equal(await run('window.knownWorkflow'), 'saved', 'a late poll cannot replace the accepted Save baseline');
    assert.equal(await run(`!!remoteButton('Reload saved workflow')`), false);
    await run(`window.failWorkflow = true; tickModels(); until(() => remoteButton('Retry'))`);
    await run(`window.failWorkflow = false; tickModels(); until(() => !remoteButton('Retry'))`);
    assert.equal(await run('window.knownWorkflow'), null, 'error recovery needs a full reply even at the same revision');
    await run(`edit(() => type('#preview textarea', 'still dirty')); workflows('elsewhere');
      window.workflowDisk = {revision:'sibling', workflows:[savedWorkflow, {role:'NEW', models:[], rules:{kind:'none'}}]};
      tickModels(); until(() => remoteButton('Edit NEW') && remoteButton('Reload saved workflow'))`);
    assert.equal(await run(`$('#preview textarea').value`), 'still dirty');
    assert.equal(await run(`remoteButton('Save workflow').matches(':disabled, [aria-disabled=true]')`), true);
    await run(`window.role = {error:'Invalid retry selector'}`);
    await run(`modelsFor('first'); modelButton('Model settings').click(); until(() => modelInput()?.value === 'A')`);
    await run(`window.roleForm = () => modelButton('Save model role').form;
      until(() => roleForm().textContent.includes('Invalid retry selector'))`);
    await run(`window.role = {candidates:[], fallbacks:['test/a']}; modelButton('Refresh').click();
      until(() => roleForm().querySelectorAll('textarea')[1]?.value === 'test/a')`);
    await run(`edit(() => type(roleForm().querySelector('textarea'), 'test/draft'));
      window.role = {error:'Invalid retry selector'}; window.modelStamp = 'single'; tickModels(); settle()`);
    assert.match(await run('roleForm().textContent'), /Invalid retry selector/);
    assert.ok(await run(`modelButton('Save model role').matches(':disabled,[aria-disabled=true]')`));
    await run(`window.role = {candidates:[], fallbacks:['test/a']}; window.modelStamp = 'valid'; tickModels();
      until(() => !roleForm().querySelector('[role=alert]'))`);
    await run(`window.slowRole = Promise.withResolvers(); modelsFor('first', 'omp', true); until(() => slowRole.started)`);
    const beforeOverlap = await run('roleReads');
    await run(`window.role = {error:'Invalid retry selector'}; window.modelStamp = 'undo'; tickModels(); settle()`);
    await run(`slowRole.resolve(); window.slowRole = null; settle()`);
    assert.equal(await run('roleReads'), beforeOverlap + 1, 'one settings read supersedes the held Configs inventory');
    assert.match(await run(`$('#configs').textContent`), /Invalid retry selector/);
    assert.match(await run('roleForm().textContent'), /Invalid retry selector/, 'undo restores the diagnostic even at the original settings revision');
    assert.ok(await run(`modelButton('Save model role').matches(':disabled,[aria-disabled=true]')`));
    assert.equal(await run(`roleForm().querySelector('textarea').value`), 'test/draft');
    await run(`window.role = {candidates:[], fallbacks:['test/b']}; window.modelStamp = 'corrected'; tickModels();
      until(() => !roleForm().querySelector('[role=alert]'))`);
    await run(`modelButton('Save model role').click(); until(() => roleForm().textContent.includes('Changed on disk'))`);
    assert.deepEqual(await run('role.fallbacks'), ['test/b'], 'correction cannot authorize the earlier draft');
    await run(`modelButton('Refresh').click(); until(() => roleForm().querySelectorAll('textarea')[1]?.value === 'test/b')`);
    await run(`edit(() => type(roleForm().querySelector('textarea'), 'test/dirty'));
      window.roleTarget = 'second'; window.modelStamp = 'switched'; tickModels(); settle()`);
    assert.match(await run('roleForm().textContent'), /location changed/);
    assert.ok(await run(`modelButton('Save model role').matches(':disabled,[aria-disabled=true]')`));
    assert.equal(await run(`roleForm().querySelector('textarea').value`), 'test/dirty');
    await run(`modelButton('Refresh').click(); until(() => !roleForm().querySelector('[role=alert]'))`);
    await run(`modelButton('New role').click(); settle()`);
    await run(`edit(() => type(roleForm().querySelector('input'), 'NEW'));
      window.roleTarget = 'third'; window.modelStamp = 'moved-again'; tickModels(); settle()`);
    await run(`edit(() => type(roleForm().querySelector('textarea'), 'test/new'))`);
    assert.match(await run('roleForm().textContent'), /location changed/);
    assert.ok(await run(`modelButton('Save model role').matches(':disabled,[aria-disabled=true]')`));
    await run(`modelButton('Refresh').click(); settle()`);
    await run(`edit(() => type(roleForm().querySelector('input'), 'RENAMED'));
      window.roleTarget = 'fourth'; window.modelStamp = 'after-refresh'; tickModels(); settle()`);
    await run(`edit(() => type(roleForm().querySelector('textarea'), 'test/renamed'))`);
    assert.match(await run('roleForm().textContent'), /location changed/);
    assert.ok(await run(`modelButton('Save model role').matches(':disabled,[aria-disabled=true]')`));
    await run(`modelButton('Cancel new role').click(); modelsFor('first'); settle()`);
    const hideReload = async () => {
      await run(`window.held = Promise.withResolvers(); modelButton('Reload model settings').click(); until(() => held.started)`);
      models.hide();
      await run(`until(() => child.document.hidden)`);
    };
    await hideReload();
    const reads = await run('modelReads');
    await run(`window.disk = 'B'; held.resolve(); window.held = null; settle()`);
    await run('tickModels(); settle()');
    assert.deepEqual(await run('modelReads'), reads, 'no hidden full reads or stamps');
    assert.equal(await run('modelInput().value'), 'A', 'no hidden publication');
    models.show();
    await run(`until(() => !child.document.hidden)`);
    await run(`tickModels(); until(() => modelInput().value === 'B')`);
    const editModel = model => run(`edit(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value').set.call(modelInput(), '${model}');
      modelInput().dispatchEvent(new Event('input', {bubbles:true}));
    }); until(() => modelButton('Discard changes'))`);
    await editModel('dirty');
    await hideReload();
    await run(`held.reject(Error('hidden rejection')); window.held = null; window.failRead = true; settle()`);
    assert.doesNotMatch(await run('child.document.body.textContent'), /rejection|unavailable/);
    models.show();
    await run(`until(() => !child.document.hidden)`);
    await run(`modelButton('Save Codex defaults').click(); until(() => child.document.body.textContent.includes('Changed on disk'))`);
    await run(`tickModels(); until(() => modelButton('Retry'))`);
    assert.match(await run('child.document.body.textContent'), /settings unavailable/);
    await run(`window.failRead = false; window.disk = 'C'; modelButton('Retry').click(); until(() => !modelButton('Retry'))`);
    assert.equal(await run('modelInput().value'), 'dirty');
    await run(`window.savedModel = null; modelButton('Save Codex defaults').click();
      until(() => window.savedModel && !modelButton('Discard changes').disabled)`);
    assert.deepEqual(await run('[savedModel.beforeModel, savedModel.model]'), ['B', 'dirty']);
    await run(`modelButton('Discard changes').click(); until(() => modelInput().value === 'C')`);

    for (const first of ['Save', 'Retry']) {
      await editModel(first);
      await run(`window.failStamp = true; tickModels(); until(() => modelButton('Retry'))`);
      await run(`window.failStamp = false; window.modelSave = Promise.withResolvers();
        modelButton('Save Codex defaults').click(); until(() => modelSave.started)`);
      await run(`window.held = Promise.withResolvers(); modelButton('Retry').click(); until(() => held.started)`);
      const save = () => run(`modelSave.resolve(); until(() => !modelButton('Discard changes'))`);
      const retry = () => run(`held.resolve(); window.held = null; ${first === 'Retry' ? "until(() => !modelButton('Retry'))" : 'settle()'}`);
      if (first === 'Save') { await save(); await retry(); }
      else { await retry(); await save(); }
      await run(`window.modelReads = {full:0, stamp:0}; window.failRead = true`);
      for (let i = 0; i < 3; i++) await run('tickModels(); settle()');
      assert.deepEqual(await run('modelReads'), {full:0, stamp:3}, first + ' first: saved settings satisfy Retry');
      assert.equal(await run('modelInput().value'), first);
      assert.match(await run('child.document.body.textContent'), /Model settings saved\./);
      assert.equal(await run(`!!modelButton('Retry')`), false);
      await run(`window.failRead = false`);
    }

    await run(`window.pendingSelection = Promise.withResolvers(); modelButton('Catalog').click(); until(() => pendingSelection.started)`);
    models.hide();
    await run(`until(() => child.document.hidden)`);
    const selections = await run('editorReads.selection');
    await run(`modelsFor(null); modelsFor('second'); tickModels(); settle()`);
    assert.equal(await run('editorReads.selection'), selections, 'no selection read in a hidden context');
    models.show();
    await run(`until(() => !child.document.hidden)`);
    await run(`tickModels(); until(() => child.document.body.textContent.includes('Current selection: second'))`);
    await run(`pendingSelection.resolve({model:'obsolete'}); settle()`);
    assert.match(await run('child.document.body.textContent'), /Current selection: second/);
    await run(`modelsFor('other', 'codex'); settle()`);
    assert.doesNotMatch(await run('child.document.body.textContent'), /Current selection:/);

    await run(`agentsFor('A'); until(() => child.document.body.textContent.includes('tool-A'))`);
    models.hide();
    await run(`until(() => child.document.hidden)`);
    const settled = await run('editorReads');
    await run(`agentsFor('B'); settle()`);
    await run(`agentsFor('C'); tickModels(); settle()`);
    assert.deepEqual(await run('editorReads'), settled, 'a hidden session switch does not discover tools or models');
    models.show();
    await run(`until(() => !child.document.hidden)`);
    await run(`tickModels(); until(() => child.document.body.textContent.includes('tool-C') && child.document.querySelector('datalist option'))`);
    await run('tickModels(); settle()');
    assert.equal(await run('editorReads.catalog'), settled.catalog + 1);
    assert.equal(await run('editorReads.choices'), settled.choices + 1, 'discovery is not a recurring poll');

    await run(`window.slowTools = Promise.withResolvers(); agentsFor('B'); until(() => slowTools.started)`);
    await run(`window.failTools = true; agentsFor('C'); until(() => modelButton('Retry'))`);
    assert.match(await run('child.document.body.textContent'), /tools unavailable/);
    assert.equal(await run(`modelButton('Save agent').matches(':disabled, [aria-disabled=true]')`), true);
    await run(`window.failTools = false; modelButton('Retry').click(); until(() => child.document.body.textContent.includes('tool-C'))`);
    await run('slowTools.resolve(); settle()');
    assert.doesNotMatch(await run('child.document.body.textContent'), /tool-B|tools unavailable/);
    assert.match(await run('child.document.body.textContent'), /tool-C/);
    assert.equal(await run(`modelButton('Save agent').matches(':disabled, [aria-disabled=true]')`), false);

    await run(`window.folder = 'first'; modelButton('Choose project folder…').click();
      until(() => child.document.querySelector('input[list]')?.list?.options[0]?.value === '@first')`);
    await run(`window.folder = 'second'; window.failTools = true; modelButton('Change project folder…').click();
      until(() => modelButton('Retry') && child.document.querySelector('input[list]')?.list?.options[0]?.value === '@second')`);
    assert.equal(await run(`modelButton('Save agent').matches(':disabled, [aria-disabled=true]')`), true,
      'new suggestions for the same folder label do not grant Save without current tools');
    app.quit();
  }).catch(error => {
    console.error(error);
    app.exit(1);
  });
} else {
  const {build} = await import('esbuild');
  const {default: electron} = await import('electron');
  const directory = await mkdtemp(join(tmpdir(), 'omgui-render-interactions-'));
  try {
    const workingDir = fileURLToPath(new URL('../', import.meta.url));
    const file = join(directory, 'fixture.html');
    await build({
      absWorkingDir: workingDir, bundle: true, platform: 'browser', target: 'es2022', jsx: 'automatic',
      define: {'process.env.NODE_ENV': '"production"'}, loader: {'.woff2': 'file'}, outfile: join(directory, 'fixture.js'),
      stdin: {resolveDir: workingDir, loader: 'tsx', contents: `
        import '@astryxdesign/core/reset.css';
        import '@astryxdesign/core/astryx.css';
        import '@astryxdesign/theme-neutral/theme.css';
        import {createRoot} from 'react-dom/client';
        import {createPortal, flushSync} from 'react-dom';
        import {Activity} from 'react';
        import {PeersTile} from './renderer/PeersPanel';
        import {RemoteShellPanel} from './renderer/RemoteShellPanel';
        import {ModelRoles} from './renderer/PreferencesPanel';
        import {AgentDefinitionsScreen, ModelsScreen, WorkflowsScreen} from './renderer/DomainScreens';
        import {TileWorkbench} from './renderer/tiling/TileWorkbench';
        import {defaultLayout} from './shared/layout';
        import {JamGraph} from './renderer/JamGraph';
        import {COLUMN_PITCH, ROW_PITCH, layoutJamGraph} from './renderer/jamGraphLayout';
        import {NotesPanel} from './renderer/NotesPanel';
        import {ToolPreview} from './renderer/ToolPreview';
        import {MessageContent} from './renderer/ConversationContent';
        import {isLatestNotice} from './renderer/transcriptModel';
        import {ComposerTextarea} from './renderer/ComposerTextarea';
        import './renderer/workspace.css';

        const $ = window.$ = selector => document.querySelector(selector);
        const edit = window.edit = update => flushSync(update);
        const frame = () => new Promise(resolve => requestAnimationFrame(resolve));
        window.settle = async () => { await frame(); await frame(); await frame(); };
        window.until = async condition => {
          for (let n = 0; n < 45; n++) {
            if (condition()) return;
            await frame();
          }
          throw Error('Condition not reached: ' + condition);
        };
        window.point = selector => {
          const rect = $(selector).getBoundingClientRect();
          return [Math.round(rect.x + rect.width / 2), Math.round(rect.y + rect.height / 2)];
        };
        window.presses = 0;
        window.pointerId = 0;
        addEventListener('pointerdown', event => { window.presses++; window.pointerId = event.pointerId; }, true);
        window.pointer = (type, selector, clientX, clientY) => $(selector).dispatchEvent(new PointerEvent(type, {
          bubbles: true, cancelable: true, pointerId, clientX, clientY, pointerType: 'mouse', isPrimary: true,
        }));
        window.value = selector => $(selector).getAttribute('aria-valuenow');
        window.zoom = () => $('[aria-label="Zoom level"]').textContent;
        window.cameraX = () => new DOMMatrix(getComputedStyle($('.jam-graph-scene')).transform).m41;
        window.wheel = (deltaY, deltaX = 0, ctrlKey = false) => {
          const selector = '.jam-graph-viewport';
          const [clientX, clientY] = point(selector);
          return !$(selector).dispatchEvent(new WheelEvent('wheel', {bubbles: true, cancelable: true, deltaY, deltaX, ctrlKey, clientX, clientY}));
        };
        window.key = (selector, key) => $(selector).dispatchEvent(new KeyboardEvent('keydown', {key, bubbles: true, cancelable: true}));
        window.tab = label => [...document.querySelectorAll('[role=tab]')].find(button => button.textContent.trim() === label);
        window.type = (selector, value) => {
          const input = typeof selector === 'string' ? $(selector) : selector;
          Object.getOwnPropertyDescriptor(Object.getPrototypeOf(input), 'value').set.call(input, value);
          input.dispatchEvent(new Event('input', {bubbles: true}));
        };

        const saved = window.saved = [];
        const actions = window.actions = [];
        window.omgui = {
          async loadLayout() {
            const layout = defaultLayout();
            layout.root.ratio = .68;
            layout.root.first.tabs = ['jam.graph', 'notes'];
            layout.root.first.active = 'jam.graph';
            return layout;
          },
          async saveLayout(layout) { saved.push(layout); },
          async listNoteProjects() { return ['project']; },
          async loadProjectNote() { return {text: 'saved notes', shared: false, revision: '1'}; },
        };
        const definition = {kind: 'agent', prompt: 'Review', agent: null, harness: null, description: null};
        const nodes = ['first', 'second'].map(id => ({id, label: id, state: 'done', definition, runtime: null, detail: ''}));
        nodes.push({...nodes[0], id: 'first@3', label: 'first@3', state: 'running'},
          {...nodes[1], id: 'second@2', label: 'second@2', state: 'failed'},
          {...nodes[0], id: 'first@2', label: 'first@2'},
          {...nodes[1], id: 'retired', label: 'retired', definition: null});
        const graph = {id: 'graph', title: 'Graph', state: 'done', outcome: null, openIncidents: 0, detailed: true,
          nodes, edges: [{from: 'first', to: 'second', label: 'after'}], activity: [], positions: {}, incidents: []};
        const origin = layoutJamGraph(nodes, graph.edges).nodes[0];
        window.expectedPlacement = (dx, dy) => [(origin.x + dx) / COLUMN_PITCH, (origin.y + dy) / ROW_PITCH];
        const workspace = createRoot($('#workbench'));
        edit(() => workspace.render(<TileWorkbench compact={false} definitions={[]} unavailable={[]} initialSessionReady
          workspaceDialogOpen={false} workspacePage={{current: null}} runWorkspaceCommand={command => actions.push(command)}
          author={{status: 'ready', open() {}, retry() {}}} renderUserTile={() => null}
          tiles={new Proxy({'jam.graph': () => <JamGraph run={graph} act={async action => { actions.push(action); }} />,
            notes: () => <NotesPanel project="project" />}, {get: (tiles, tile) => tiles[tile] ?? (() => null)})} />));
        const preview = createRoot($('#preview'));
        window.agentReads = 0;
        window.agentName = 'after-rename';
        window.routingHits = 0;
        window.noteReads = 0;
        window.firstListing = Promise.withResolvers();
        window.freshListing = Promise.withResolvers();
        window.slowAgents = Promise.withResolvers();
        window.selectorReads = 0;
        const catalog = () => ({
          roles:[{role:window.folder ?? 'default', selector:'example:model'}],
          models:[{get selector() { window.selectorReads++; return 'example:model'; }, name:'Example', provider:'example'}],
        });
        window.workflows = session => edit(() => preview.render(<WorkflowsScreen session={session} harness="omp"/>));
        window.editors = () => {
          window.editorReads = {definitions:0, choices:0, catalog:0, selection:0};
          window.nextDefinitions = Promise.withResolvers();
          window.nextCatalog = Promise.withResolvers();
          window.nextSelection = Promise.withResolvers();
          window.revision = 'original';
          window.modelStamp = 'same';
          const settings = model => ({stamp:modelStamp, revision:'file-revision', providers:[], customProviders:[], models:[], overrides:[],
            harnesses:[{harness:'codex', name:'Codex', model, effort:'', efforts:[]}]});
          Object.assign(window.omgui, {
            async preferencesChooseProject() { return {label:'Same folder', token:window.folder}; },
            async agentDefinitions() {
              editorReads.definitions++;
              if (window.pendingDefinitions) {
                window.readingDefinitions = true;
                return pendingDefinitions.promise;
              }
              if (document.hidden) nextDefinitions.resolve();
              return {agents:[{id:'scout', name:'scout', scope:'user', enabled:true, revision}], problems:[]};
            },
            async agentDefinitionChoices({session}) {
              editorReads.choices++;
              if (session === 'B' && window.slowTools) { slowTools.started = true; await slowTools.promise; }
              if (window.failTools) throw Error('tools unavailable');
              return {tools:['tool-' + session], thinking:[]};
            },
            async agentDefinitionDraft(_, ref) {
              return {name:'scout', description:'Search', model:[], thinking:'', tools:[], spawns:[], body:ref.revision};
            },
            async modelsCatalog() {
              editorReads.catalog++;
              if (document.hidden) nextCatalog.resolve();
              return catalog();
            },
            async sessionControls(session) {
              editorReads.selection++;
              if (window.pendingSelection && session === 'first') {
                pendingSelection.started = true;
                return pendingSelection.promise;
              }
              if (document.hidden) nextSelection.resolve();
              return {model:session};
            },
            async modelsSettingsStamp() {
              modelReads.stamp++;
              if (window.failStamp) throw Error('stamp unavailable');
              return modelStamp;
            },
            async modelsSettings() {
              modelReads.full++;
              const snapshot = settings(disk);
              if (window.held) { held.started = true; await held.promise; }
              if (window.failRead) throw Error('settings unavailable');
              return snapshot;
            },
            async modelsEdit(revision, change) {
              if (revision !== 'file-revision') throw Error('Poll stamp used for an edit');
              window.savedModel = change;
              if (!window.modelSave) throw Error('Changed on disk');
              modelSave.started = true;
              await modelSave.promise;
              window.disk = change.model;
              return settings(disk);
            },
          });
          edit(() => preview.render(<><AgentDefinitionsScreen session={null}/><ModelsScreen session="active" harness="omp"/></>));
        };
        window.modelClock = () => {
          const {setInterval, clearInterval} = window;
          const polls = new Map();
          let id = 0;
          window.setInterval = (read, ms, ...args) => {
            if (ms !== 1500) return setInterval(read, ms, ...args);
            polls.set(--id, read);
            return id;
          };
          window.clearInterval = key => polls.delete(key) || clearInterval(key);
          window.tickModels = () => { for (const read of polls.values()) read(); };
        };
        window.modelReads = {full:0, stamp:0};
        window.disk = 'A';
        window.agentsFor = session => edit(() => preview.render(
          createPortal(<AgentDefinitionsScreen session={session}/>, child.document.body)));
        window.modelsFor = (session, harness = 'omp', configs = false) => edit(() => preview.render(<>
          {createPortal(<ModelsScreen session={session} harness={harness} isDetached/>, child.document.body)}
          {configs && <section id="configs"><ModelRoles/></section>}
        </>));
        window.modelButton = label => [...child.document.querySelectorAll('button')].find(button => button.textContent.trim() === label);
        window.modelInput = () => modelButton('Save Codex defaults')?.form.querySelector('input');
        window.roleReads = 0;
        window.role = {candidates:['test/small'], fallbacks:['test/old']};
        window.roles = (...visible) => edit(() => preview.render(['tile', 'dialog'].map(id =>
          <Activity key={id} mode={visible.includes(id) ? 'visible' : 'hidden'}>
            <section id={id}><ModelRoles/></section>
          </Activity>)));
        window.peerReads = 0;
        window.sent = [];
        window.commands = [];
        window.initialPeers = Promise.withResolvers();
        window.peerScreen = {kind:'remote', id:'1', session:'a', title:'Shared', canDrive:true};
        window.peerSnapshot = () => ({node:{running:false}, tailscale:{mode:'off', hostname:'', sshRouting:false},
          peers:[], nearby:[], remoteSessions:[], sharedFolders:[], resources:[], grants:[], screen:window.peerScreen});
        Object.assign(window.omgui, {
          async modelsCatalog() { return catalog(); },
          async workflowEdit(revision, {workflow}) {
            window.savedWorkflow = workflow;
            window.pendingSave = Promise.withResolvers();
            return window.pendingSave.promise;
          },
          async workflowDefinitions(known) {
            window.knownWorkflow = known;
            if (window.heldPoll) return heldPoll.promise;
            if (window.failWorkflow) throw Error('workflow read failed');
            if (window.workflowDisk) return known === workflowDisk.revision ? null : workflowDisk;
            window.workflowPoll?.resolve();
            if (known === 'base') return null;
            return {revision:'base', workflows:[
              {role:'RAW', models:[], rules:{kind:'external', text:'Raw'}},
              {role:'ROUTE', models:[], rules:{kind:'managed', name:'Route', description:'', allowed:['missing','retire'],
                disallowed:[], routing:[{get agent() { window.noteReads++; return 'missing'; }, note:'Keep this note'},
                  {agent:'retire', note:'Drop on disallow'}], notes:'', steps:[], blocks:[]}},
            ]};
          },
          async workflowAgents(session, stamp) {
            window.agentReads++;
            if (session === 'first') {
              if (window.firstListing) return window.firstListing.promise;
              window.freshListing.resolve();
              if (stamp === window.agentName) {
                window.routingHits++;
                return null;
              }
              return {stamp:window.agentName, agents:[{name:window.agentName, enabled:true}]};
            }
            if (session === 'slow' && window.slowAgents) return window.slowAgents.promise;
            if (session === 'slow') return {agents:[{name:'slow', enabled:true}, {name:'missing', enabled:true}]};
            if (session === 'failed') throw Error('listing unavailable');
            if (document.hidden && window.child && !child.closed && !child.document.hidden) {
              window.nextListing.resolve();
              return {agents:[{name:'renamed', enabled:true}]};
            }
            return {agents:[{name:session, enabled:true}, {name:session, enabled:false}, {name:'off', enabled:false}]};
          },
          async preferencesModelRoles() {
            window.roleReads++;
            const result = {target:window.roleTarget ?? 'first', roles:[{role:'default', ...window.role}]};
            if (window.customRole) result.roles.push(window.customRole);
            if (window.slowRole && !slowRole.started) { slowRole.started = true; await slowRole.promise; }
            return result;
          },
          async preferencesEditModelRole({target, role, before, after}) {
            if (target !== (window.roleTarget ?? 'first')) throw Error('Wrong config target');
            const current = role === 'default' ? window.role : {candidates:[], fallbacks:[]};
            if (JSON.stringify(before) !== JSON.stringify(current)) throw Error('Changed on disk');
            if (role === 'default') window.role = after;
            else window.customRole = {role, ...after};
          },
          async peersSnapshot() {
            if (++window.peerReads === 1) return window.initialPeers.promise;
            return window.late?.promise ?? window.peerSnapshot();
          },
          async peersCheckPresence() { return window.peerSnapshot(); },
          async peersRemoteTranscript() { return {messages:[], decisions:[]}; },
          peersSendRemotePrompt(id, text) {
            window.sent.push([id, text]);
            window.send = Promise.withResolvers();
            return window.send.promise;
          },
          async peersFolderFileText(id) { return id === '2' ? 'original' : 'replacement'; },
          async remoteShellState() {
            return {hosts:['alpha', 'beta'], problems:[], hostKeys:[], shells:[
              {id:'1', host:'alpha', state:'running'}, {id:'2', host:'beta', state:'running'}]};
          },
          async remoteShellRead(id, cursor) {
            const output = 'startend'.slice(cursor, cursor ? 8 : 5);
            return {state:'running', cursor:cursor + output.length, output, truncated:false};
          },
          remoteShellSubmit(id, text) {
            window.commands.push([id, text]);
            window.write = Promise.withResolvers();
            return window.write.promise;
          },
        });
        window.remoteViews = (...visible) => edit(() => preview.render(['panel', 'screen', 'shell'].map(id =>
          <Activity key={id} mode={visible.includes(id) ? 'visible' : 'hidden'}>
            <section id={id}>{id === 'shell' ? <RemoteShellPanel/> : <PeersTile screen={id === 'screen'}/>}</section>
          </Activity>)));
        window.remoteButton = label => Array.from(document.querySelectorAll('#preview button'))
          .find(button => button.textContent.trim() === label && button.checkVisibility());
        document.documentElement.dataset.omguiReduceMotion = 'false';
        window.showPreview = output => edit(() => preview.render(<ToolPreview kind="command" input="command" output={output} live animateInitially />));
        window.showFile = (kind, input) => edit(() => preview.render(
          <ToolPreview key={kind} kind={kind} path="result.ts" input={input} output="" live animateInitially />));
        window.showText = output => edit(() => preview.render(
          <ToolPreview kind="text" output={output} live={false} animateInitially={false} />));
        window.call = index => document.querySelectorAll('#preview .transcript-activity-preview')[index];
        window.showMessages = (...roles) => {
          const messages = roles.map((role, index) => ({role, text: 'Message ' + (index + 1)}));
          edit(() => preview.render(messages.map((message, index) =>
            <MessageContent key={message.text} {...message} autoExpandPreview={isLatestNotice(messages, index)} />)));
        };
        window.visibleIrc = () => Array.from(document.querySelectorAll('.transcript-irc [data-transcript-message]'))
          .filter(body => body.checkVisibility()).map(body => body.textContent);
        window.showCalls = (count, status = 'streaming') => {
          const text = Array.from({length: count}, (_, i) => 'line ' + i + '\\n').join('');
          edit(() => preview.render(['search', 'file'].map(kind => <MessageContent key={kind} role="tool"
            text={text} activity={{kind, label: kind, status, durationMs: null}} working={status !== 'done'} autoExpandPreview />)));
        };
        window.atEnd = (el = window.call(0)) => {
          return el.scrollHeight > el.clientHeight && Math.abs(el.scrollTop + el.clientHeight - el.scrollHeight) <= 1;
        };
        const composer = createRoot($('#composer'));
        const ref = {current: null};
        window.showComposer = value => edit(() => composer.render(<ComposerTextarea ref={ref} className="composer-input" value={value} readOnly />));
      `},
    });
    await writeFile(file, `<!doctype html><html lang="en" data-astryx-theme="neutral"><head><meta charset="utf-8">
      <link rel="stylesheet" href="fixture.css"><script defer src="fixture.js"></script></head><body>
      <section id="workbench" style="height: 460px"></section><section id="preview"></section><section id="composer"></section></body></html>`);
    const result = spawnSync(electron, ['--disable-background-networking', fileURLToPath(import.meta.url), file], {stdio: 'inherit', timeout: 15000});
    if (result.error) throw result.error;
    process.exitCode = result.status ?? 1;
  } finally {
    await rm(directory, {recursive: true, force: true});
  }
}
