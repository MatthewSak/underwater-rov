'use strict';
// Run the real browser script with a fake DOM and deterministic timers/fetch.
// This file never creates a socket, contacts hardware, or loads browser assets.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '../dashboard/app.js'), 'utf8');
const flush = () => new Promise(resolve => setImmediate(resolve));

function deferred() {
  let resolve, reject;
  const promise = new Promise((yes, no) => { resolve = yes; reject = no; });
  return {promise, resolve, reject};
}

function response(data = {event: 'sent'}, ok = true) {
  return {ok, json: async () => data};
}

function eventTarget() {
  const listeners = new Map();
  return {
    addEventListener(name, callback) {
      if (!listeners.has(name)) listeners.set(name, []);
      listeners.get(name).push(callback);
    },
    emit(name, extras = {}) {
      const event = {preventDefault() {}, pointerId: 1, pointerType: 'mouse', button: 0, ...extras};
      for (const callback of listeners.get(name) || []) callback(event);
    },
  };
}

function element(id) {
  const classes = new Set();
  return {
    ...eventTarget(), id, checked: false, disabled: true, textContent: '',
    value: id === 'left' ? '1360' : id === 'right' ? '1470' : 'qvga',
    options: ['qvga', 'vga', 'svga', 'xga', 'sxga', 'uxga'].map(value => ({value, disabled: false})),
    classList: {
      toggle(name, enabled) { if (enabled) classes.add(name); else classes.delete(name); },
      remove(name) { classes.delete(name); },
      contains(name) { return classes.has(name); },
    },
    setPointerCapture() {},
    setAttribute(name, value) { this[name] = value; },
    removeAttribute(name) { delete this[name]; },
  };
}

async function harness() {
  const elements = new Map();
  const document = {
    ...eventTarget(), hidden: false,
    getElementById(id) {
      if (!elements.has(id)) elements.set(id, element(id));
      return elements.get(id);
    },
  };
  const window = eventTarget();
  let now = 1000;
  let nextTimer = 0;
  const intervals = [], timeouts = new Map(), calls = [], commandResponses = [], cameraResponses = [];
  const settings = {
    snapshot: {
      connected: true, fresh: true, last_sent_seq: 90, error: '',
      controller: {type: 'state', boot_id: 42, challenge_id: 77, last_seq: 80,
        wiring_confirmed: true, actuators_enabled: true, escs_armed: true,
        left_us: 1000, right_us: 1000, pump_on: false},
    },
    stateFailure: null,
    camera: {camera_ok: false, camera_server_ok: false},
    cameraFailure: null,
  };
  const context = vm.createContext({
    document, window, console,
    performance: {now: () => now},
    AbortSignal: {timeout: timeout => ({timeout})},
    setInterval(callback, milliseconds) { intervals.push({callback, milliseconds}); return ++nextTimer; },
    setTimeout(callback, milliseconds) { const id = ++nextTimer; timeouts.set(id, {callback, milliseconds}); return id; },
    clearTimeout(id) { timeouts.delete(id); },
    async fetch(url, options = {}) {
      const method = options.method || 'GET';
      calls.push({url, method, options, body: options.body ? JSON.parse(options.body) : null});
      if (method === 'GET' && url === '/api/session')
        return response({token: 'mock-session-token', stream_url: 'http://mock.invalid/stream'});
      if (method === 'GET' && url === '/api/state') {
        if (settings.stateFailure) throw settings.stateFailure;
        return response(JSON.parse(JSON.stringify(settings.snapshot)));
      }
      if (method === 'GET' && url === '/api/camera') {
        if (settings.cameraFailure) throw settings.cameraFailure;
        return response(JSON.parse(JSON.stringify(settings.camera)));
      }
      if (method === 'POST' && url === '/api/camera')
        return cameraResponses.length ? cameraResponses.shift() : response();
      if (method === 'POST' && url === '/api/command')
        return commandResponses.length ? commandResponses.shift() : response();
      if (method === 'POST' && url === '/api/stop') return response();
      throw new Error(`Unexpected mock fetch: ${method} ${url}`);
    },
  });
  vm.runInContext(source, context, {filename: 'app.js', timeout: 1000});
  await flush();
  const h = {
    settings, document, window, intervals, commandResponses, cameraResponses,
    element: id => document.getElementById(id),
    read: expression => vm.runInContext(expression, context, {timeout: 1000}),
    call: name => vm.runInContext(`${name}()`, context, {timeout: 1000}),
    commands: () => calls.filter(call => call.url === '/api/command'),
    stops: () => calls.filter(call => call.url === '/api/stop'),
    cameraPosts: () => calls.filter(call => call.url === '/api/camera' && call.method === 'POST'),
    advance(milliseconds) { now += milliseconds; },
    async poll() { await h.call('pollState'); await flush(); },
    async cameraPoll() { await h.call('pollCamera'); await flush(); },
    async tick() { await h.call('commandTick'); await flush(); },
    enable() { h.element('enable').checked = true; h.element('enable').onchange(); },
    press(id = 'thrusters', extras = {}) { h.element(id).emit('pointerdown', extras); },
    release(id = 'thrusters', name = 'pointerup') { h.element(id).emit(name); },
  };
  return h;
}

const tests = [];
const test = (name, callback) => tests.push({name, callback});

test('hardware flags and explicit enable gate every pointer command', async () => {
  const h = await harness();
  assert.equal(h.element('enable').checked, false);
  assert.equal(h.element('thrusters').disabled, true);
  h.press();
  assert.equal(h.commands().length, 0);
  for (const flag of ['wiring_confirmed', 'actuators_enabled', 'escs_armed']) {
    h.settings.snapshot.controller[flag] = false;
    await h.poll();
    h.enable();
    assert.equal(h.element('enable').checked, false, flag);
    assert.equal(h.element('thrusters').disabled, true, flag);
    assert.equal(h.element('pumpFill').disabled, true, flag);
    assert.equal(h.element('pumpEmpty').disabled, true, flag);
    h.press();
    assert.equal(h.commands().length, 0, flag);
    h.settings.snapshot.controller[flag] = true;
  }
  await h.poll();
  h.enable();
  assert.equal(h.element('thrusters').disabled, false);
  h.press('thrusters', {button: 2});
  assert.equal(h.commands().length, 0, 'secondary mouse button must not activate outputs');
});

test('command echoes exact controller boot/token and advances observed sequence', async () => {
  const h = await harness();
  h.enable();
  h.press();
  await flush();
  assert.equal(h.commands().length, 1);
  assert.deepEqual(h.commands()[0].body, {
    type: 'command', boot_id: 42, challenge_id: 77, seq: 91,
    left_us: 1360, right_us: 1470, pump: 0,
  });
  assert.equal(h.commands()[0].options.headers['X-AUV-Token'], 'mock-session-token');
  assert.equal(h.commands()[0].options.signal.timeout, 700);
});

test('ballast buttons send opposite signed directions', async () => {
  const fill = await harness(); fill.enable(); fill.press('pumpFill'); await flush();
  assert.equal(fill.commands()[0].body.pump, 1);
  assert.equal(fill.read('holdingPumpDirection'), 1);
  const empty = await harness(); empty.enable(); empty.press('pumpEmpty'); await flush();
  assert.equal(empty.commands()[0].body.pump, -1);
  assert.equal(empty.read('holdingPumpDirection'), -1);
});

test('pending command suppresses overlapping requests and creates no queue', async () => {
  const h = await harness();
  const pending = deferred();
  h.commandResponses.push(pending.promise);
  h.enable();
  h.press();
  for (let i = 0; i < 10; ++i) await h.tick();
  h.settings.snapshot.controller.challenge_id = 78;
  await h.poll();
  await h.tick();
  assert.equal(h.commands().length, 1);
  assert.equal(h.commands()[0].body.challenge_id, 77);
  pending.resolve(response());
  await flush();
  assert.equal(h.commands().length, 1, 'completion must not drain a backlog');
  await h.tick();
  assert.equal(h.commands().length, 2);
  assert.equal(h.commands()[1].body.challenge_id, 78);
  assert.equal(h.commands()[1].body.seq, 92);
});

test('pointer release/cancel/capture loss stop pending commands and cannot restart holds', async () => {
  for (const event of ['pointerup', 'pointercancel', 'lostpointercapture']) {
    const h = await harness();
    const pending = deferred();
    h.commandResponses.push(pending.promise);
    h.enable();
    h.press();
    h.press('pumpFill', {pointerId: 2, pointerType: 'touch'});
    h.release('thrusters', event);
    assert.equal(h.read('holdingThrusters'), false, event);
    assert.equal(h.read('holdingPumpDirection'), 0, event);
    assert.equal(h.stops().length, 1, 'stop must bypass a pending command');
    assert.deepEqual(h.stops()[0].body, {});
    pending.resolve(response());
    await flush();
    await h.poll();
    await h.tick();
    assert.equal(h.commands().length, 1, event);
    assert.equal(h.element('thrusters').classList.contains('held'), false);
    assert.equal(h.element('pumpFill').classList.contains('held'), false);
    assert.equal(h.element('pumpEmpty').classList.contains('held'), false);
  }
});

test('blur, pagehide, hidden tab, and STOP clear holds and require re-enabling', async () => {
  for (const cause of ['blur', 'pagehide', 'visibilitychange', 'stop']) {
    const h = await harness();
    h.enable();
    h.press('pumpEmpty');
    await flush();
    if (cause === 'visibilitychange') {
      h.document.hidden = true;
      h.document.emit(cause);
    } else if (cause === 'stop') h.element('stop').onclick();
    else h.window.emit(cause);
    assert.equal(h.read('holdingPumpDirection'), 0, cause);
    assert.equal(h.element('enable').checked, false, cause);
    assert.equal(h.stops().length, 1, cause);
    h.document.hidden = false;
    await h.poll();
    await h.tick();
    assert.equal(h.commands().length, 1, cause);
    assert.equal(h.element('pumpFill').disabled, true, cause);
    assert.equal(h.element('pumpEmpty').disabled, true, cause);
  }
});

test('telemetry disconnect or fetch failure clears holds without reconnect restart', async () => {
  for (const failure of ['stale', 'disconnected', 'fetch']) {
    const h = await harness();
    h.enable();
    h.press();
    await flush();
    if (failure === 'fetch') h.settings.stateFailure = new Error('fake connection lost');
    else {
      h.settings.snapshot.fresh = false;
      if (failure === 'disconnected') h.settings.snapshot.controller = null;
    }
    await h.poll();
    assert.equal(h.read('holdingThrusters'), false, failure);
    assert.equal(h.element('enable').checked, false, failure);
    assert.equal(h.stops().length, 1, failure);
    h.settings.stateFailure = null;
    h.settings.snapshot = {
      connected: true, fresh: true, last_sent_seq: 0,
      controller: {boot_id: 42, challenge_id: 88, last_seq: 0,
        wiring_confirmed: true, actuators_enabled: true, escs_armed: true},
    };
    await h.poll();
    await h.tick();
    assert.equal(h.commands().length, 1, failure);
    assert.equal(h.element('thrusters').disabled, true, failure);
  }
});

test('controller reboot clears holds and requires new user intent', async () => {
  const h = await harness();
  h.enable();
  h.press();
  await flush();
  h.settings.snapshot.controller.boot_id = 43;
  h.settings.snapshot.controller.challenge_id = 1;
  h.settings.snapshot.controller.last_seq = 0;
  h.settings.snapshot.last_sent_seq = 0;
  await h.poll();
  assert.equal(h.element('enable').checked, false);
  assert.equal(h.read('holdingThrusters'), false);
  assert.equal(h.stops().length, 1);
  await h.tick();
  assert.equal(h.commands().length, 1);
});

test('stale local snapshot watchdog stops outputs before another command', async () => {
  const h = await harness();
  h.enable();
  h.press();
  await flush();
  h.advance(350);
  const watchdog = h.intervals.find(timer => timer.milliseconds === 50);
  assert.ok(watchdog);
  watchdog.callback();
  assert.equal(h.read('holdingThrusters'), false);
  assert.equal(h.element('enable').checked, false);
  assert.equal(h.stops().length, 1);
  await h.tick();
  assert.equal(h.commands().length, 1);
});

test('HTTP rejection or transport failure fails stopped and never retries a command', async () => {
  for (const failure of ['http', 'network']) {
    const h = await harness();
    const pending = deferred();
    h.commandResponses.push(pending.promise);
    h.enable();
    h.press();
    if (failure === 'http') pending.resolve(response({error: 'mock controller rejected request'}, false));
    else pending.reject(new Error('mock command transport failed'));
    await flush();
    assert.equal(h.read('holdingThrusters'), false, failure);
    assert.equal(h.element('enable').checked, false, failure);
    assert.equal(h.read('commandInFlight'), false, failure);
    assert.equal(h.stops().length, 1, failure);
    assert.match(h.element('message').textContent, /mock/);
    await h.poll();
    await h.tick();
    assert.equal(h.commands().length, 1, failure);
  }
});

async function cameraOnline(h, changes = {}) {
  h.settings.camera = {
    camera_ok: true, camera_server_ok: true, camera_psram: true,
    camera_mode: 'vga', camera_requested_mode: 'vga',
    camera_quality: 12, camera_requested_quality: 12,
    camera_supported_modes: ['qvga', 'vga', 'svga', 'xga'],
    camera_lamp_on: false, camera_fps: 8.5, camera_frames: 51,
    camera_requested_revision: 2, camera_processed_revision: 2, camera_applied_revision: 2,
    camera_configuration_failed: false, camera_configuration_valid: true,
    camera_transitioning: false, ...changes,
  };
  await h.cameraPoll();
}

test('camera settings work with missing controller and never turn lamp on at startup', async () => {
  const h = await harness();
  h.settings.snapshot = {connected: true, fresh: false, controller: null, error: 'Waiting'};
  await h.poll();
  await cameraOnline(h);
  assert.equal(h.element('cameraMode').disabled, false);
  assert.equal(h.element('cameraQuality').disabled, false);
  assert.equal(h.element('cameraLamp').disabled, false);
  assert.equal(h.element('cameraLamp')['aria-pressed'], 'false');
  assert.match(h.element('cameraLampState').textContent, /OFF.*confirmed/);
  assert.equal(h.cameraPosts().length, 0);
  assert.match(h.element('cameraState').textContent, /8.5 fps/);
  assert.match(h.element('cameraState').textContent, /JPEG 12/);
  assert.equal(h.element('cameraMode').options.find(option => option.value === 'xga').disabled, false);
  assert.equal(h.element('cameraMode').options.find(option => option.value === 'uxga').disabled, true);
  h.element('cameraMode').value = 'xga';
  await h.element('cameraMode').onchange(); await flush();
  assert.deepEqual(h.cameraPosts()[0].body, {mode: 'xga'});
  h.element('cameraQuality').value = '10';
  h.element('cameraQuality').oninput();
  await h.element('cameraQuality').onchange(); await flush();
  assert.deepEqual(h.cameraPosts()[1].body, {quality: 10});
  assert.equal(h.commands().length, 0);
});

test('lamp click waits for status acknowledgement and reconnect never restores ON', async () => {
  const h = await harness();
  await cameraOnline(h);
  const pending = deferred();
  h.cameraResponses.push(pending.promise);
  const click = h.element('cameraLamp').onclick();
  await flush();
  assert.deepEqual(h.cameraPosts()[0].body, {lamp: 1});
  assert.equal(h.element('cameraLamp')['aria-pressed'], 'false');
  assert.match(h.element('cameraLampState').textContent, /OFF.*change pending/);
  pending.resolve(response());
  await click; await flush();
  assert.equal(h.element('cameraLamp')['aria-pressed'], 'false', 'HTTP acceptance is not lamp confirmation');
  h.settings.camera.camera_lamp_on = true;
  await h.cameraPoll();
  assert.equal(h.element('cameraLamp')['aria-pressed'], 'true');
  assert.match(h.element('cameraLampState').textContent, /ON.*confirmed/);
  h.settings.cameraFailure = new Error('mock camera disconnected');
  await h.cameraPoll();
  for (const id of ['cameraMode', 'cameraQuality', 'cameraToggle', 'cameraLamp'])
    assert.equal(h.element(id).disabled, true, id);
  assert.match(h.element('cameraLampState').textContent, /last confirmed; unavailable/);
  h.settings.cameraFailure = null;
  h.settings.camera.camera_lamp_on = false; // Device rebooted with safe lamp default.
  await h.cameraPoll();
  assert.equal(h.element('cameraLamp')['aria-pressed'], 'false');
  assert.equal(h.cameraPosts().length, 1, 'polling/reconnect must never emit ON or restore a preference');
});

test('known active outputs lock image changes but not explicit light OFF', async () => {
  const h = await harness();
  await cameraOnline(h, {camera_lamp_on: true});
  h.settings.snapshot.controller.left_us = 1400;
  await h.poll();
  assert.equal(h.element('cameraMode').disabled, true);
  assert.equal(h.element('cameraQuality').disabled, true);
  assert.equal(h.element('cameraLamp').disabled, false);
  h.element('cameraMode').value = 'xga';
  await h.element('cameraMode').onchange();
  assert.equal(h.cameraPosts().length, 0);
  await h.element('cameraLamp').onclick(); await flush();
  assert.deepEqual(h.cameraPosts()[0].body, {lamp: 0});
  h.settings.snapshot.fresh = false;
  await h.poll();
  assert.equal(h.element('cameraMode').disabled, false, 'stale controller must not lock independent camera settings');
});

test('processed failed configuration is not shown as permanently pending', async () => {
  const h = await harness();
  await cameraOnline(h, {camera_requested_revision: 3, camera_processed_revision: 2,
    camera_applied_revision: 2});
  assert.match(h.element('cameraState').textContent, /settings pending/);
  h.settings.camera.camera_processed_revision = 3;
  h.settings.camera.camera_configuration_failed = true;
  await h.cameraPoll();
  assert.match(h.element('cameraState').textContent, /FAILED/);
  assert.doesNotMatch(h.element('cameraState').textContent, /settings pending/);
  assert.match(h.element('cameraState').textContent, /requested 3 \/ processed 3 \/ applied 2/);
});

test('camera freshness expiry disables controls without controller dependency', async () => {
  const h = await harness();
  await cameraOnline(h);
  h.advance(2500);
  h.call('updateCameraControls');
  assert.equal(h.element('cameraMode').disabled, true);
  assert.equal(h.element('cameraLamp').disabled, true);
  await h.element('cameraLamp').onclick();
  assert.equal(h.cameraPosts().length, 0);
});

test('failed runtime camera configuration still permits a supported recovery request', async () => {
  const h = await harness();
  h.settings.snapshot = {fresh: false, controller: null};
  await h.poll();
  await cameraOnline(h, {camera_ok: false, camera_initialized: true,
    camera_configuration_failed: true, camera_configuration_valid: false});
  assert.equal(h.element('cameraMode').disabled, false);
  assert.equal(h.element('cameraQuality').disabled, false);
  assert.equal(h.element('cameraToggle').disabled, true);
  assert.match(h.element('cameraState').textContent, /retry a supported mode/);
  assert.match(h.element('cameraState').textContent, /FAILED/);
  h.element('cameraMode').value = 'qvga';
  await h.element('cameraMode').onchange(); await flush();
  assert.deepEqual(h.cameraPosts()[0].body, {mode: 'qvga'});
});

test('reachable lamp remains controllable even when camera sensor initialization failed', async () => {
  const h = await harness();
  await cameraOnline(h, {camera_ok: false, camera_server_ok: false, camera_initialized: false,
    camera_supported_modes: [], camera_lamp_on: false});
  assert.equal(h.element('cameraMode').disabled, true);
  assert.equal(h.element('cameraQuality').disabled, true);
  assert.equal(h.element('cameraLamp').disabled, false);
  assert.equal(h.cameraPosts().length, 0);
  await h.element('cameraLamp').onclick(); await flush();
  assert.deepEqual(h.cameraPosts()[0].body, {lamp: 1});
});

(async () => {
  let failures = 0;
  for (const {name, callback} of tests) {
    try { await callback(); console.log(`ok - ${name}`); }
    catch (error) { failures++; console.error(`FAIL - ${name}\n${error.stack}`); }
  }
  if (failures) process.exitCode = 1;
  else console.log(`${tests.length} browser safety regressions passed`);
})();
