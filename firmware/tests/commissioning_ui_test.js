'use strict';
// Actual dashboard JS, fake DOM/transport only. No browser/network/hardware.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const source = fs.readFileSync(path.join(__dirname, '../dashboard/app.js'), 'utf8');
const flush = () => new Promise(resolve => setImmediate(resolve));
const plain = value => JSON.parse(JSON.stringify(value));
const allOff = () => ({mpu: false, sonar: false, ads: false, left: false, right: false, pump: false});
const calibration = () => ({battery_verified: false, battery_ratio: 5, battery_gain: 1,
  depth_verified: false, depth_provisional: false, depth_v4: 0, depth_v20: 1, depth_range_m: 5});
function target() {
  const events = new Map();
  return {addEventListener(name, fn) { events.set(name, fn); },
    emit(name) { events.get(name)?.({preventDefault() {}, pointerType: 'mouse', button: 0, pointerId: 1}); }};
}
async function harness() {
  let now = 1000;
  const elements = new Map(), posts = [], replies = [], intervals = [];
  const document = {...target(), hidden: false, getElementById(id) {
    if (!elements.has(id)) elements.set(id, {...target(), checked: false, disabled: true,
      value: id === 'left' ? '1250' : id === 'right' ? '1350' : '', textContent: '',
      options: ['qvga','vga','svga','xga','sxga','uxga'].map(value => ({value})),
      classList: {toggle() {}, remove() {}}, setPointerCapture() {},
      setAttribute(k, v) { this[k] = v; }, removeAttribute(k) { delete this[k]; }});
    return elements.get(id);
  }};
  const state = {connected: true, fresh: true, last_sent_seq: 8,
    controller: {type: 'state', boot_id: 42, challenge_id: 77, last_seq: 7,
      control_ready: false, escs_armed: false, configuration: allOff(), calibration: calibration(),
      left_us: 1000, right_us: 1000, pump_on: false, configuration_revision: 0}};
  const response = (data, status = 200) => ({ok: status < 400, status, json: async () => data});
  const context = vm.createContext({document, window: target(), console,
    performance: {now: () => now}, AbortSignal: {timeout: ms => ({ms})},
    setInterval(fn, ms) { intervals.push({fn, ms}); return intervals.length; },
    setTimeout() { return 1; }, clearTimeout() {},
    async fetch(url, options = {}) {
      if (options.method === 'POST') {
        posts.push({url, body: JSON.parse(options.body), headers: options.headers});
        if (replies.length) { const next = replies.shift(); if (next instanceof Error) throw next; return await next; }
        return response({event: 'sent'}, 202);
      }
      if (url === '/api/session') return response({token: 'local-token', stream_url: 'http://invalid.test:81/stream'});
      if (url === '/api/state') return response(plain(state));
      if (url === '/api/camera') return response({camera_ok: true, camera_server_ok: true,
        camera_supported_modes: ['vga', 'svga'], camera_mode: 'svga', camera_requested_mode: 'svga',
        camera_quality: 20, camera_requested_quality: 20, camera_lamp_on: false});
      throw new Error('Unexpected fake URL ' + url);
    }});
  vm.runInContext(source, context, {timeout: 1000}); await flush();
  const h = {state, posts, replies, response, document, context,
    el: id => document.getElementById(id),
    read: expression => vm.runInContext(expression, context, {timeout: 1000}),
    async call(name) { await vm.runInContext(name + '()', context, {timeout: 1000}); await flush(); },
    async click(id) { await h.el(id).onclick(); await flush(); },
    async poll() { await h.call('pollState'); },
    async tick() { await h.call('commandTick'); },
    async check(id, checked = true) { h.el(id).checked = checked; h.el(id).onchange?.(); await flush(); },
    async enable() { await h.check('enable'); },
    async press(id) { h.el(id).emit('pointerdown'); await flush(); },
    of: url => posts.filter(post => post.url === url),
    advance(ms) { now += ms; },
    epoch(configuration) { state.controller.boot_id++; state.controller.challenge_id++;
      state.controller.last_seq = 0; state.last_sent_seq = 0;
      if (configuration) state.controller.configuration = configuration; },
  };
  return h;
}
const tests = [];
const test = (name, fn) => tests.push({name, fn});
test('boot is read-only and no setup flag or lamp is restored', async () => {
  const h = await harness();
  assert.equal(h.posts.length, 0);
  for (const id of ['cfgMpu','cfgSonar','cfgAds','cfgLeft','cfgRight','cfgPump','wiringAck','actuatorAck','batteryVerified','depthVerified','calibrationAck','enable'])
    assert.equal(h.el(id).checked, false, id);
  assert.equal(h.el('applyConfiguration').disabled, true);
  assert.equal(h.el('thrusters').disabled, true);
  assert.equal(h.el('pumpFill').disabled, true); assert.equal(h.el('pumpEmpty').disabled, true);
  assert.match(h.el('camera').src, /^http:\/\/invalid\.test:81\/stream/);
});
test('sensor setup requires explicit wiring acknowledgement and exact token fields', async () => {
  const h = await harness();
  await h.check('cfgMpu'); await h.click('applyConfiguration');
  assert.equal(h.posts.length, 0);
  await h.check('wiringAck'); await h.click('applyConfiguration');
  assert.equal(h.of('/api/configure').length, 1);
  assert.deepEqual(h.of('/api/configure')[0].body, {type: 'configure', boot_id: 42, challenge_id: 77, seq: 9,
    ...allOff(), mpu: true});
  assert.equal(h.of('/api/configure')[0].headers['X-AUV-Token'], 'local-token');
  assert.equal(h.el('cfgMpu').checked, false); assert.equal(h.el('wiringAck').checked, false);
  for (let i = 0; i < 8; ++i) { await h.poll(); await h.click('applyConfiguration'); }
  assert.equal(h.of('/api/configure').length, 1);
  h.epoch({...allOff(), mpu: true}); await h.poll();
  assert.equal(h.of('/api/stop').length, 0, 'epoch acknowledgement must not create a STOP/epoch loop');
  assert.equal(h.read('commissioningPending'), null);
  assert.match(h.el('hardwareState').textContent, /MPU: enabled/);
  assert.equal(h.el('enable').checked, false);
});
test('each selected actuator requires separate idle and wiring confirmation', async () => {
  for (const id of ['cfgLeft', 'cfgRight', 'cfgPump']) {
    const h = await harness();
    await h.check(id); await h.check('wiringAck'); await h.click('applyConfiguration');
    assert.equal(h.posts.length, 0, id);
    await h.check('actuatorAck'); await h.click('applyConfiguration');
    assert.equal(h.of('/api/configure').length, 1, id);
    assert.equal(h.of('/api/command').length, 0, 'configuring must not actuate');
  }
});
test('pump-only setup needs control_ready but not an ESC startup gate', async () => {
  const h = await harness();
  h.state.controller.configuration.pump = true;
  h.state.controller.control_ready = true; h.state.controller.escs_armed = false;
  await h.poll(); await h.enable();
  assert.equal(h.el('pumpFill').disabled, false); assert.equal(h.el('pumpEmpty').disabled, false);
  assert.equal(h.el('thrusters').disabled, true);
  await h.press('thrusters'); assert.equal(h.of('/api/command').length, 0);
  await h.press('pumpFill');
  assert.deepEqual(h.of('/api/command')[0].body, {type: 'command', boot_id: 42, challenge_id: 77, seq: 9,
    left_us: 1000, right_us: 1000, pump: 1});
});
test('malformed runtime configuration never falls back to legacy global enables', async () => {
  const h = await harness();
  Object.assign(h.state.controller, {configuration: null, wiring_confirmed: true,
    actuators_enabled: true, escs_armed: true, control_ready: true});
  await h.poll(); await h.enable(); await h.press('pumpFill'); await h.press('thrusters');
  assert.equal(h.el('enable').checked, false); assert.equal(h.posts.length, 0);
});
test('one ESC is independent and a disabled channel always sends idle', async () => {
  const h = await harness();
  h.state.controller.configuration.left = true; h.state.controller.control_ready = true;
  await h.poll(); await h.enable(); assert.equal(h.el('thrusters').disabled, true);
  h.state.controller.escs_armed = true; await h.poll(); await h.enable(); await h.press('thrusters');
  assert.equal(h.of('/api/command')[0].body.left_us, 1250);
  assert.equal(h.of('/api/command')[0].body.right_us, 1000);
  assert.equal(h.el('right').disabled, true);
  assert.equal(h.el('pumpFill').disabled, true); assert.equal(h.el('pumpEmpty').disabled, true);
});
test('calibration has finite bounds, a real depth span and explicit confirmation', async () => {
  const h = await harness();
  await h.click('applyCalibration'); assert.equal(h.posts.length, 0);
  await h.check('calibrationAck'); h.el('batteryRatio').value = 'Infinity';
  await h.click('applyCalibration'); assert.equal(h.posts.length, 0);
  h.el('batteryRatio').value = ''; await h.click('applyCalibration'); assert.equal(h.posts.length, 0);
  h.el('batteryRatio').value = '5'; await h.check('depthVerified');
  h.el('depthV4').value = '0.2'; h.el('depthV20').value = '0.299';
  await h.click('applyCalibration'); assert.equal(h.posts.length, 0);
  h.el('depthV20').value = '0.3'; await h.check('batteryVerified');
  await h.click('applyCalibration');
  const body = h.of('/api/calibrate')[0].body;
  assert.deepEqual(body, {type: 'calibrate', boot_id: 42, challenge_id: 77, seq: 9,
    ...calibration(), battery_verified: true, depth_verified: true, depth_v4: 0.2, depth_v20: 0.3});
  h.epoch(); h.state.controller.calibration = {...calibration(), battery_verified: true, depth_verified: true, depth_v4: 0.2, depth_v20: 0.3};
  await h.poll(); assert.equal(h.read('commissioningPending'), null);
  assert.equal(h.el('batteryVerified').checked, false); assert.equal(h.el('depthVerified').checked, false);
});
test('uncertain configuration never retries and backend timeout clears draft with error', async () => {
  const h = await harness(); await h.check('cfgAds'); await h.check('wiringAck');
  h.replies.push(new Error('Simulated uncertain HTTP write'));
  await h.click('applyConfiguration');
  for (let i = 0; i < 5; ++i) await h.poll();
  assert.equal(h.of('/api/configure').length, 1); assert.notEqual(h.read('commissioningPending'), null);
  h.state.commissioning_error = 'Setup confirmation expired'; h.state.awaiting_boot_change = false;
  await h.poll(); assert.equal(h.read('commissioningPending'), null);
  assert.match(h.el('message').textContent, /No request was replayed/);
  assert.equal(h.el('cfgAds').checked, false); assert.equal(h.el('wiringAck').checked, false);
  assert.equal(h.of('/api/configure').length, 1);
});
test('a definite HTTP rejection does not leave a local configuration lockout', async () => {
  const h = await harness(); await h.check('cfgMpu'); await h.check('wiringAck');
  h.replies.push(h.response({error: 'Stale control epoch'}, 400));
  await h.click('applyConfiguration'); assert.equal(h.read('commissioningPending'), null);
  assert.equal(h.of('/api/configure').length, 1); assert.equal(h.el('wiringAck').checked, false);
});
test('changed epoch with mismatched values is not falsely called accepted', async () => {
  const h = await harness(); await h.check('cfgMpu'); await h.check('wiringAck'); await h.click('applyConfiguration');
  h.epoch(allOff()); await h.poll();
  assert.match(h.el('commissionState').textContent, /not confirmed/);
  assert.equal(h.of('/api/configure').length, 1); assert.equal(h.of('/api/stop').length, 0);
});
test('DISARM works with stale state, sends no challenge and never enables outputs', async () => {
  const h = await harness(); h.state.fresh = false; await h.poll();
  await h.click('disarm');
  assert.deepEqual(h.of('/api/disarm')[0].body, {});
  assert.equal(h.el('enable').checked, false); assert.equal(h.of('/api/command').length, 0);
  h.state.fresh = true; h.epoch(allOff()); await h.poll();
  assert.equal(h.read('commissioningPending'), null); assert.equal(h.of('/api/stop').length, 0);
});
test('disconnect clears draft acknowledgements and reconnect never restores hold', async () => {
  const h = await harness(); h.state.controller.configuration.pump = true; h.state.controller.control_ready = true;
  await h.poll(); await h.check('cfgLeft'); await h.check('wiringAck'); await h.enable(); await h.press('pumpFill');
  h.state.connected = false; h.state.fresh = false; await h.poll();
  assert.equal(h.el('cfgLeft').checked, false); assert.equal(h.el('wiringAck').checked, false);
  h.state.connected = true; h.state.fresh = true; h.epoch(allOff()); await h.poll(); await h.tick();
  assert.equal(h.of('/api/command').length, 1); assert.equal(h.el('enable').checked, false);
});
test('nested raw sensors remain visible without verified derived depth/battery', async () => {
  const h = await harness();
  h.state.controller.sensors = {task_ready: true, config_pending: false, requested_revision: 3, applied_revision: 3,
    mpu: {ok: true, accel_g: [0, 0, 1], gyro_dps: [0, 0, 0]}, sonar: {ok: true, mm: 123},
    ads: {online: true, battery: {valid: false, volts: null, filtered_volts: null, adc_volts: 2.45, fault: 'unverified'},
      depth: {valid: false, metres: null, adc_volts: 0.45, fault: 'unverified'}}};
  await h.poll();
  assert.match(h.el('telemetry').textContent, /A0: 2\.4500 V/);
  assert.match(h.el('telemetry').textContent, /A1: 0\.4500 V/);
  assert.match(h.el('telemetry').textContent, /Depth: NOT CALIBRATED/);
  assert.match(h.el('telemetry').textContent, /SR04M: 123 mm \(air\)/);
});
(async () => {
  for (const {name, fn} of tests) { await fn(); console.log('ok - ' + name); }
  console.log(tests.length + ' commissioning UI regressions passed');
})().catch(error => { console.error(error); process.exitCode = 1; });
