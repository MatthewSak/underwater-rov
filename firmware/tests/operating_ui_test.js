'use strict';
// Executes the real operating UI against fake DOM and transport: never hardware.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const source = fs.readFileSync(path.join(__dirname, '../dashboard/operating.js'), 'utf8');
const html = fs.readFileSync(path.join(__dirname, '../dashboard/operating.html'), 'utf8');
const flush = () => new Promise(resolve => setImmediate(resolve));
const plain = x => JSON.parse(JSON.stringify(x));
function target() {
  const events = new Map();
  return {addEventListener(name, fn) { events.set(name, fn); },
    emit(name, props = {}) { return events.get(name)?.({preventDefault() {}, target: {},
      pointerType: 'mouse', pointerId: 1, button: 0, ...props}); }};
}
async function harness(storage = new Map()) {
  let now = 1000;
  const elements = new Map(), posts = [], replies = [], timers = [];
  const document = {...target(), hidden: false, getElementById(id) {
    assert.ok(html.includes('id="' + id + '"'), 'Unknown DOM id ' + id);
    if (!elements.has(id)) elements.set(id, {...target(), disabled: true, value: id === 'throttle' ? '20' : '',
      textContent: '', naturalWidth: 800, options: ['qvga','vga','svga','xga','sxga','uxga'].map(value => ({value})),
      classList: {toggle() {}}, setPointerCapture() {}, setAttribute(k, v) { this[k] = v; }, removeAttribute(k) { delete this[k]; }});
    return elements.get(id);
  }};
  const state = {connected: true, fresh: true, last_sent_seq: 0, controller: {
    boot_id: 42, challenge_id: 7, last_seq: 0, operating_mode: true, control_ready: true, escs_armed: true,
    version: 'AUV-OPERATING-1.8', left_us: 1000, right_us: 1000, pump_on: false, pump_direction: 0,
    leak_protection: {enabled: true, ready: true, latched: false, state: 'dry'},
    configuration: {mpu: true, ads: true, sonar: false, left: true, right: true, pump: true},
    calibration: {depth_provisional: true}, sensors: {ads: {depth: {valid: true, metres: 0.25},
      battery: {valid: true, filtered_volts: 12.5}}, mpu: {ok: true}}}};
  const camera = {camera_ok: true, camera_server_ok: true, camera_initialized: true,
    camera_supported_modes: ['vga','svga'], camera_mode: 'svga', camera_requested_mode: 'svga',
    camera_quality: 20, camera_requested_quality: 20, camera_lamp_on: false};
  const response = (data, status = 200) => ({ok: status < 400, json: async () => data});
  const window = target();
  const context = vm.createContext({document, window, console, performance: {now: () => now},
    localStorage: {getItem:key=>storage.get(key) ?? null, setItem:(key,value)=>storage.set(key,value), removeItem:key=>storage.delete(key)},
    AbortSignal: {timeout: () => ({})}, setInterval(fn, ms) { timers.push({fn, ms}); },
    setTimeout() { return 1; }, clearTimeout() {}, async fetch(url, opts = {}) {
      if (opts.method === 'POST') {
        posts.push({url, body: JSON.parse(opts.body), headers: opts.headers});
        if (replies.length) { const r = replies.shift(); if (r instanceof Error) throw r; return await r; }
        return response({event: 'sent'}, 202);
      }
      if (url === '/api/session') return response({token: 'test-only', stream_url: 'http://invalid.test:81/stream'});
      if (url === '/api/state') return response(plain(state));
      if (url === '/api/camera') return response(plain(camera));
      throw new Error('Forbidden URL ' + url);
    }});
  vm.runInContext(source, context); await flush();
  const h = {state, camera, posts, replies, response, document, window, timers,
    el: id => document.getElementById(id), read: expr => vm.runInContext(expr, context),
    async call(fn) { await vm.runInContext(fn + '()', context); await flush(); },
    async poll() { await h.call('pollState'); }, async tick() { await h.call('commandTick'); },
    async key(key, type = 'keydown', props = {}) { document.emit(type, {key, ...props}); await flush(); },
    async pointer(id, type = 'pointerdown', props = {}) { h.el(id).emit(type, props); await flush(); },
    async click(id) { await h.el(id).onclick(); await flush(); },
    of: url => posts.filter(x => x.url === url), advance(ms) { now += ms; },
    async watchdog() { timers.find(x => x.ms === 50).fn(); await flush(); },
  };
  return h;
}
const tests = [];
const test = (name, fn) => tests.push({name, fn});
test('page load is read-only; no setup, arming, calibration or sonar UI', async () => {
  const h = await harness(); assert.equal(h.posts.length, 0);
  assert.equal(h.el('driveForward').disabled, false);
  assert.doesNotMatch(html, /SR04M|cfgSonar|hardware setup|id="enable"|id="disarm"/i);
  assert.doesNotMatch(source, /post\('\/api\/(configure|calibrate|disarm)'/);
  h.el('camera').onload(); assert.equal(h.el('cameraPlaceholder').hidden, true);
});
test('installed camera view is rotated 180 degrees without changing controls or video bytes', async () => {
  assert.match(html, /#camera\s*\{\s*transform:\s*rotate\(180deg\);\s*transform-origin:\s*center center\s*\}/);
  assert.doesNotMatch(html, /(?:\.camera-stage|main|body)\s*\{[^}]*transform:\s*rotate/);
  const h=await harness();assert.equal(h.posts.length,0);
  assert.match(h.el('camera').src,/^http:\/\/invalid\.test:81\/stream\?t=/);
});
test('STOP without a challenge stays visibly online but cannot move or resume old holds', async () => {
  const h = await harness();
  await h.key('w'); await h.key('w','keyup');
  const sent = h.of('/api/command').length;
  h.state.controller.challenge_id = 0; await h.poll();
  assert.equal(h.el('connection').textContent, 'Controller online');
  assert.equal(h.el('batteryValue').textContent, '12.50 V');
  assert.equal(h.el('driveForward').disabled, true);
  assert.equal(h.el('pumpFill').disabled, true);
  await h.key('w'); await h.pointer('pumpFill'); await h.tick();
  assert.equal(h.of('/api/command').length, sent);
  h.state.controller.challenge_id = 8; await h.poll(); await h.tick();
  assert.equal(h.of('/api/command').length, sent);
  assert.equal(h.el('driveForward').disabled, false);
});
test('W/A/D steering, fresh tokens, safe default and bounds', async () => {
  for (const [key, pair] of [['w',[1160,1160]],['a',[1000,1160]],['d',[1160,1000]]]) {
    const h = await harness(); await h.key(key);
    assert.deepEqual(h.of('/api/command')[0].body, {type: 'command', boot_id: 42, challenge_id: 7,
      seq: 1, left_us: pair[0], right_us: pair[1], pump: 0});
    assert.equal(h.of('/api/command')[0].headers['X-AUV-Token'], 'test-only');
    await h.key(key, 'keyup'); await h.tick(); assert.equal(h.of('/api/command').length, 1);
    assert.equal(h.of('/api/stop').length, 1);
  }
  const h = await harness();
  assert.deepEqual(plain(h.read("mix('forward',100)")), [1800,1800]);
  assert.deepEqual(plain(h.read("mix('forward',0)")), [1000,1000]);
  assert.throws(() => h.read("mix('forward',NaN)"));
  assert.throws(() => h.read("mix('forward',101)"));
});
test('forward plus turn differential; contradictory keys stop', async () => {
  for (const key of ['a','d']) {
    const h = await harness(); await h.key('w'); await h.key(key);
    const cmd = h.of('/api/command').at(-1).body;
    assert.deepEqual([cmd.left_us,cmd.right_us], key === 'a' ? [1080,1160] : [1160,1080]);
  }
  const h = await harness(); await h.key('a'); await h.key('d');
  assert.equal(h.read('held()'), false); assert.equal(h.of('/api/stop').length, 1);
});
test('not ready, old firmware, missing channels, or stale cannot move', async () => {
  for (const patch of [{operating_mode:false},{control_ready:false},{escs_armed:false},
    {configuration:{left:false,right:true,pump:true}},{configuration:null}]) {
    const h = await harness(); Object.assign(h.state.controller, patch); await h.poll();
    await h.key('w'); await h.pointer('driveForward'); assert.equal(h.posts.length,0);
  }
  const h = await harness(); h.advance(351); await h.key('w'); await h.pointer('pumpFill'); assert.equal(h.posts.length,0);
});
test('modifiers, editing, repeat and non-primary pointer do not start', async () => {
  const h = await harness();
  for (const props of [{ctrlKey:true},{metaKey:true},{altKey:true},{repeat:true},
    {target:{isContentEditable:true}},{target:{closest:()=>({})}}]) await h.key('w','keydown',props);
  await h.pointer('driveForward','pointerdown',{button:2}); assert.equal(h.posts.length,0);
});
test('pointer release/cancel/lost capture stop all; Enter is hold-to-run', async () => {
  for (const event of ['pointerup','pointercancel','lostpointercapture']) {
    const h = await harness(); await h.pointer('driveForward'); await h.pointer('driveForward',event);
    await h.tick(); assert.equal(h.of('/api/command').length,1); assert.equal(h.of('/api/stop').length,1);
  }
  const h = await harness(); h.el('pumpFill').emit('keydown',{key:'Enter'}); await flush();
  h.el('pumpFill').emit('keyup',{key:'Enter'}); await flush();
  assert.equal(h.of('/api/command').length,1); assert.equal(h.of('/api/stop').length,1);
});
test('fill and empty signs; releasing either control stops propulsion too', async () => {
  for (const [id,direction] of [['pumpFill',1],['pumpEmpty',-1]]) {
    const h = await harness(); await h.pointer(id, 'pointerdown', {pointerId:2});
    assert.equal(h.of('/api/command')[0].body.pump,direction);
    await h.key('w'); assert.equal(h.of('/api/command').at(-1).body.pump,direction);
    await h.pointer(id,'pointerup',{pointerId:2}); await h.tick(); assert.equal(h.read('held()'),false);
    assert.equal(h.of('/api/stop').length,1);
  }
});
test('Space/Escape/blur/hide/settings/staleness stop and never restore holds', async () => {
  const triggers = [h=>h.key(' '),h=>h.key('Escape'),h=>h.window.emit('blur'),
    h=>{h.document.hidden=true;h.document.emit('visibilitychange');},
    h=>h.document.emit('focusin',{target:{isContentEditable:true}}),
    h=>{h.advance(351);return h.watchdog();},
    h=>{h.state.fresh=false;return h.poll();}];
  for (const trigger of triggers) {
    const h = await harness(); await h.key('w'); await trigger(h); await flush();
    assert.equal(h.read('held()'),false); assert.equal(h.of('/api/stop').length,1);
    h.document.hidden=false; h.state.fresh=true; h.state.controller.boot_id++; await h.poll();
    await h.key('w','keydown',{repeat:true}); await h.tick(); assert.equal(h.of('/api/command').length,1);
  }
});
test('pending run has no queue; STOP bypasses it; late result does not resume', async () => {
  const h = await harness(); let release;
  h.replies.push(new Promise(resolve=>{release=resolve;})); await h.key('w');
  await h.tick(); assert.equal(h.of('/api/command').length,1);
  await h.click('stop'); assert.equal(h.of('/api/stop').length,1);
  release(h.response({event:'sent'},202)); await flush(); await h.tick();
  assert.equal(h.of('/api/command').length,1); assert.equal(h.read('held()'),false);
});
test('failed run stops without retry; changed epoch drops current holds', async () => {
  const h = await harness(); h.replies.push(new Error('simulated failure')); await h.key('w');
  await h.tick(); assert.equal(h.of('/api/command').length,1); assert.equal(h.of('/api/stop').length,1);
  const other = await harness(); await other.key('w'); other.state.controller.boot_id++; await other.poll(); await other.tick();
  assert.equal(other.of('/api/command').length,1); assert.equal(other.read('held()'),false);
});
test('stale metrics clear and provisional calibration remains labeled', async () => {
  const h = await harness(); assert.equal(h.el('depthValue').textContent,'0.25 m');
  assert.match(h.el('depthNote').textContent,/Provisional/); assert.equal(h.el('batteryValue').textContent,'12.50 V');
  h.state.fresh=false; await h.poll();
  for (const id of ['depthValue','batteryValue','imuValue']) assert.equal(h.el(id).textContent,'—');
});
test('camera changes need explicit action and are blocked while running', async () => {
  const h = await harness(); await h.click('cameraLamp'); assert.equal(h.of('/api/camera').length,1);
  assert.deepEqual(h.of('/api/camera')[0].body,{lamp:1});
  await h.key('w'); await h.click('cameraLamp'); assert.equal(h.of('/api/camera').length,1);
  assert.equal(h.of('/api/configure').length,0); assert.equal(h.of('/api/calibrate').length,0);
});
test('leak blocks every hold and displays alarm; recovery never replays a hold', async () => {
  for (const state of ['wet','leak_latched','unavailable','checking_dry','indeterminate']) {
    const h = await harness(); await h.key('w');
    Object.assign(h.state.controller.leak_protection, {ready:false, latched:state==='leak_latched', state});
    await h.poll(); assert.equal(h.read('held()'),false); assert.equal(h.of('/api/stop').length,1);
    await h.pointer('pumpFill'); await h.pointer('pumpEmpty'); await h.key('a');
    assert.equal(h.of('/api/command').length,1);
    assert.match(h.el('leakState').textContent, /blocked/);
    Object.assign(h.state.controller.leak_protection, {ready:true,latched:false,state:'dry'});
    await h.poll(); await h.tick(); assert.equal(h.of('/api/command').length,1);
  }
});
test('missing/disabled leak protection or contradictory latch fails closed', async () => {
  for (const value of [undefined,{enabled:false,ready:true,latched:false},{enabled:true,ready:true,latched:true}]) {
    const h = await harness(); h.state.controller.leak_protection=value; await h.poll();
    await h.pointer('pumpFill'); await h.pointer('pumpEmpty'); await h.key('w');
    assert.equal(h.posts.length,0);
  }
});
test('prominent water alarm survives lost telemetry, refresh and reboot; dismissal is display-only', async () => {
  const storage = new Map(), h = await harness(storage);
  assert.equal(h.el('leakAlert').hidden,true);
  Object.assign(h.state.controller.leak_protection,{ready:false,latched:true,state:'leak_latched'});
  h.state.controller.control_ready=false; await h.poll();
  assert.equal(h.el('leakAlert').hidden,false);
  assert.match(h.el('leakAlertTitle').textContent,/WATER DETECTED/);
  assert.match(h.el('leakAlertDetail').textContent,/latched/);
  assert.equal(h.el('dismissLeakAlert').hidden,true);
  await h.click('dismissLeakAlert'); assert.ok(h.read('lastLeakAlert'));
  h.state.fresh=false; await h.poll();
  assert.equal(h.el('leakAlert').hidden,false);
  assert.match(h.el('leakAlertDetail').textContent,/status is unknown/);
  const reloaded=await harness(storage);
  assert.match(reloaded.el('leakAlertTitle').textContent,/PREVIOUS ALERT/);
  assert.equal(reloaded.el('dismissLeakAlert').disabled,false);
  await reloaded.click('dismissLeakAlert');
  assert.equal(reloaded.el('leakAlert').hidden,true);assert.equal(storage.size,0);
  assert.equal(reloaded.posts.length,0);
});
test('wet indication is recorded even with challenge zero or hidden tab, and promotes to latched', async () => {
  const h=await harness();h.document.hidden=true;h.state.controller.challenge_id=0;
  Object.assign(h.state.controller.leak_protection,{ready:false,latched:false,state:'wet'});
  await h.poll();assert.match(h.el('leakAlertTitle').textContent,/WATER DETECTED/);
  assert.equal(h.read('lastLeakAlert.latched'),false);
  h.state.controller.leak_protection.latched=true;h.state.controller.leak_protection.state='leak_latched';
  await h.poll();assert.equal(h.read('lastLeakAlert.latched'),true);
  h.advance(351);await h.watchdog();assert.match(h.el('leakAlertDetail').textContent,/status is unknown/);
});
test('sensor faults and stale wet snapshots never manufacture water incidents', async () => {
  for(const state of ['unavailable','indeterminate','checking_dry']) {
    const h=await harness();Object.assign(h.state.controller.leak_protection,{ready:false,latched:false,state});await h.poll();
    assert.equal(h.el('leakAlert').hidden,false);assert.doesNotMatch(h.el('leakAlertTitle').textContent,/WATER DETECTED/);
    assert.equal(h.read('lastLeakAlert'),null);assert.equal(h.el('pumpFill').disabled,true);
  }
  const h=await harness();h.state.fresh=false;
  Object.assign(h.state.controller.leak_protection,{ready:false,latched:true,state:'leak_latched'});await h.poll();
  assert.equal(h.read('lastLeakAlert'),null);assert.equal(h.el('leakAlert').hidden,true);
});
test('malformed or unavailable alarm storage does not break the controls or live warning', async () => {
  for(const value of ['broken','null','{}','{"bootId":1,"at":"bad","latched":true}']) {
    const h=await harness(new Map([['auv.last-water-alert.v1',value]]));
    assert.equal(h.read('lastLeakAlert'),null);assert.equal(h.el('driveForward').disabled,false);
  }
  const storage={get(){throw Error('blocked');},set(){throw Error('full');},delete(){throw Error('blocked');}};
  const h=await harness(storage);Object.assign(h.state.controller.leak_protection,{ready:false,latched:true,state:'leak_latched'});
  await h.poll();assert.match(h.el('leakAlertTitle').textContent,/WATER DETECTED/);
});
(async()=>{for(const {name,fn} of tests){await fn();console.log('ok - '+name);}console.log(tests.length+' operating UI regressions passed');})()
  .catch(e=>{console.error(e);process.exitCode=1;});
