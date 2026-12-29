'use strict';
// Fixed-hardware manual console. Never configures hardware, changes calibration,
// arms on page load, restores held commands, or commands autonomously.
const $ = id => document.getElementById(id);
let token = '', streamUrl = '', snapshot = null, snapshotAt = 0, epoch = null, sequence = 0;
let statePolling = false, commandPending = false, stopPending = false;
let drive = '', pump = 0, driveOwner = null, pumpOwner = null;
const keys = new Set();
let camera = null, cameraAt = 0, cameraPolling = false, cameraBusy = false;
let videoWanted = true, videoAttached = false, videoRetry = 0;
const modes = ['qvga', 'vga', 'svga', 'xga', 'sxga', 'uxga'];
const driveButtons = {left: 'driveLeft', forward: 'driveForward', right: 'driveRight'};
const uint = v => Number.isInteger(v) && v > 0 && v <= 0xffffffff;
const held = () => Boolean(drive || pump);
const leakAlertKey = 'auv.last-water-alert.v1';
function readLeakAlert() {
  try {
    const a = JSON.parse(localStorage.getItem(leakAlertKey));
    if (a && uint(a.bootId) && Number.isFinite(a.at) && a.at > 0 && a.at <= Date.now() + 60000 && typeof a.latched === 'boolean') return a;
  } catch (_) {} // Storage unavailable: in-memory alarm still works.
  return null;
}
let lastLeakAlert = readLeakAlert();
function telemetryFresh() {
  return Boolean(snapshot?.fresh && snapshot?.controller && performance.now() - snapshotAt < 350);
}
function waterDetected(s) {
  const p = s?.leak_protection;
  return p?.enabled === true && (p.latched === true || p.state === 'leak_latched' || p.state === 'wet');
}
function observeLeak(next) {
  const s = next?.controller;
  // Only fresh controller reports create an incident; faults are not water.
  if (!next?.fresh || !waterDetected(s) || !uint(s.boot_id)) return;
  const latched = s.leak_protection.latched === true || s.leak_protection.state === 'leak_latched';
  if (lastLeakAlert?.bootId === s.boot_id && (!latched || lastLeakAlert.latched)) return;
  lastLeakAlert = {bootId:s.boot_id, at:lastLeakAlert?.bootId === s.boot_id ? lastLeakAlert.at : Date.now(), latched};
  try { localStorage.setItem(leakAlertKey, JSON.stringify(lastLeakAlert)); } catch (_) {}
}
function fresh() {
  const s = snapshot?.controller;
  return Boolean(token && snapshot?.fresh && performance.now() - snapshotAt < 350 &&
    s && uint(s.boot_id) && uint(s.challenge_id) && !document.hidden);
}
function ready(kind) {
  const s = snapshot?.controller;
  if (!fresh() || s.operating_mode !== true || !s.control_ready || stopPending || cameraBusy) return false;
  if (s.leak_protection?.enabled !== true || s.leak_protection?.ready !== true || s.leak_protection?.latched !== false) return false;
  return kind === 'pump' ? s.configuration?.pump === true :
    s.configuration?.left === true && s.configuration?.right === true && s.escs_armed === true;
}
function notice(text, error = false) { $('message').textContent = text; $('message').classList.toggle('error', error); }
function clearHolds() { drive = ''; pump = 0; driveOwner = pumpOwner = null; keys.clear(); }
async function post(path, body) {
  const response = await fetch(path, {method: 'POST', cache: 'no-store',
    headers: {'Content-Type': 'application/json', 'X-AUV-Token': token},
    body: JSON.stringify(body), signal: AbortSignal.timeout(700)});
  const result = await response.json();
  if (!response.ok) throw new Error(result.error || 'Request rejected');
  return result;
}
function stopAll(reason = 'Stop requested') {
  clearHolds(); notice(reason); render();
  // Bypass a pending run. Controller STOP invalidates its old challenge tokens.
  if (!token || stopPending) return;
  stopPending = true; render();
  post('/api/stop', {}).catch(() => notice('Stop not confirmed: link unavailable. Controller command expiry remains active.', true))
    .finally(() => { stopPending = false; render(); });
}
function mix(direction, percent) {
  if (!Number.isFinite(percent) || percent < 0 || percent > 100) throw new Error('Invalid throttle');
  const full = 1000 + Math.round(percent * 8), half = 1000 + Math.round(percent * 4);
  if (direction === 'forward') return [full, full];
  if (direction === 'left') return [1000, full];
  if (direction === 'right') return [full, 1000];
  if (direction === 'forward-left') return [half, full];
  if (direction === 'forward-right') return [full, half];
  return [1000, 1000];
}
async function commandTick() {
  if (!held()) return;
  if ((drive && !ready('drive')) || (pump && !ready('pump'))) { stopAll('Link/startup not ready. Release and press again.'); return; }
  if (commandPending) return; // No command queue or automatic retries.
  const s = snapshot.controller;
  sequence = Math.max(sequence, s.last_seq || 0, snapshot.last_sent_seq || 0) + 1;
  if (!uint(sequence)) { stopAll('Command sequence exhausted'); return; }
  let pair;
  try { pair = mix(drive, Number($('throttle').value)); }
  catch (e) { stopAll(e.message); return; }
  commandPending = true;
  const sentEpoch = s.boot_id;
  try {
    await post('/api/command', {type: 'command', boot_id: sentEpoch, challenge_id: s.challenge_id,
      seq: sequence, left_us: pair[0], right_us: pair[1], pump});
  } catch (e) {
    // A late response cannot recreate a hold, even across a new connection.
    stopAll(e.message);
  } finally { commandPending = false; }
}
function press(action, owner) {
  const ballast = action === 'fill' || action === 'empty';
  if (!ready(ballast ? 'pump' : 'drive')) return;
  if (ballast) {
    if (pumpOwner !== null) return;
    pumpOwner = owner; pump = action === 'fill' ? 1 : -1;
  } else {
    if (driveOwner !== null || keys.size) return;
    driveOwner = owner; drive = action;
  }
  notice('Control held. Release to stop.'); render(); commandTick();
}
function bindHold(id, action) {
  const button = $(id);
  button.addEventListener('pointerdown', e => {
    e.preventDefault();
    if (e.pointerType === 'mouse' && e.button !== 0) return;
    press(action, e.pointerId);
    if (driveOwner === e.pointerId || pumpOwner === e.pointerId) button.setPointerCapture?.(e.pointerId);
  });
  for (const name of ['pointerup', 'pointercancel', 'lostpointercapture']) button.addEventListener(name, e => {
    e.preventDefault();
    if (driveOwner === e.pointerId || pumpOwner === e.pointerId) stopAll('Released: outputs stopped.');
  });
  button.addEventListener('keydown', e => {
    if (e.key === 'Enter' && !e.repeat) { e.preventDefault(); press(action, 'enter:' + id); }
  });
  button.addEventListener('keyup', e => {
    if (e.key === 'Enter' && (driveOwner === 'enter:' + id || pumpOwner === 'enter:' + id)) {
      e.preventDefault(); stopAll('Released: outputs stopped.');
    }
  });
}
for (const [action, id] of Object.entries(driveButtons)) bindHold(id, action);
bindHold('pumpFill', 'fill'); bindHold('pumpEmpty', 'empty');
function editing(target) { return Boolean(target?.isContentEditable || target?.closest?.('input,select,textarea,[contenteditable="true"],summary')); }
document.addEventListener('keydown', e => {
  const key = (e.key || '').toLowerCase();
  if (key === 'escape' || (key === ' ' && !editing(e.target))) { e.preventDefault(); stopAll('Keyboard STOP'); return; }
  if (!['w','a','d'].includes(key)) return;
  if (editing(e.target) || e.ctrlKey || e.metaKey || e.altKey || e.repeat) return;
  e.preventDefault();
  if (!ready('drive') || driveOwner !== null) return;
  keys.add(key);
  if (keys.has('a') && keys.has('d')) { stopAll('Opposing steering keys: stopped.'); return; }
  drive = keys.has('w') ? keys.has('a') ? 'forward-left' : keys.has('d') ? 'forward-right' : 'forward' : keys.has('a') ? 'left' : 'right';
  notice('Keyboard control held. Release any driving key to stop.'); render(); commandTick();
});
document.addEventListener('keyup', e => {
  if (keys.has((e.key || '').toLowerCase())) { e.preventDefault(); stopAll('Key released: outputs stopped.'); }
});
document.addEventListener('focusin', e => { if (held() && editing(e.target)) stopAll('Settings focused: stopped.'); });
document.addEventListener('contextmenu', e => { if (e.target.closest?.('button')) e.preventDefault(); });
window.addEventListener('blur', () => { if (held()) stopAll('Window lost focus'); });
window.addEventListener('pagehide', () => { stopAll('Page closed'); detachVideo(); });
document.addEventListener('visibilitychange', () => {
  if (document.hidden) { stopAll('Tab hidden'); detachVideo(); } else attachVideo();
});
$('stop').onclick = () => stopAll();
$('throttle').oninput = () => {
  $('throttleValue').textContent = $('throttle').value + '%';
  if (held()) stopAll('Throttle changed: release and press again.');
};
function metric(id, text) { $(id).textContent = text; }
function textIfChanged(id, value) { if ($(id).textContent !== value) metric(id, value); }
function canDismissLeakAlert() {
  const p = snapshot?.controller?.leak_protection;
  return Boolean(telemetryFresh() && p?.enabled === true && p.ready === true && p.latched === false && p.state === 'dry');
}
function renderLeakAlert() {
  const s = telemetryFresh() ? snapshot.controller : null, p = s?.leak_protection;
  const wet = waterDetected(s), fault = p?.enabled === true && p.ready !== true;
  $('leakAlert').hidden = !wet && !lastLeakAlert && !fault;
  $('leakAlert').classList.toggle('caution', !wet && !lastLeakAlert);
  let title = '', detail = '';
  if (wet) {
    title = 'WATER DETECTED — CONTROLS STOPPED';
    detail = p.latched || p.state === 'leak_latched'
      ? 'Leak stop is latched. Disconnect actuator power, inspect and dry the hull/probe, then restart the controller. Battery power is NOT disconnected.'
      : 'The leak probe is reporting wet. Motor and pump commands are blocked. Inspect the hull/probe; battery power is NOT disconnected.';
  } else if (lastLeakAlert) {
    title = 'WATER WAS DETECTED — PREVIOUS ALERT';
    const when = new Date(lastLeakAlert.at).toLocaleString();
    detail = 'Detected ' + when + '. ' + (!s ? 'Connection lost or telemetry stale: current water status is unknown. ' :
      canDismissLeakAlert() ? 'The probe now reports dry; check the hull before continuing. ' : 'The leak input is not yet confirmed dry. ');
    detail += 'This alert stays visible until dismissed; dismissing never resets the controller or enables controls.';
  } else if (fault) {
    title = p.state === 'checking_dry' ? 'CHECKING LEAK PROBE — CONTROLS BLOCKED' : 'LEAK SENSOR FAULT — CONTROLS BLOCKED';
    detail = p.state === 'checking_dry' ? 'Waiting for a stable dry reading. This is not a water-detection alarm.' :
      'No reliable dry reading. Check A2, the 100 kΩ pull-up, ground and ADC connection. Water has not been confirmed.';
  }
  // Avoid re-announcing an unchanged alarm on every 50 ms UI refresh.
  textIfChanged('leakAlertTitle', title); textIfChanged('leakAlertDetail', detail);
  const dismissible = Boolean(lastLeakAlert && !wet && canDismissLeakAlert());
  $('dismissLeakAlert').hidden = !dismissible; $('dismissLeakAlert').disabled = !dismissible;
}
$('dismissLeakAlert').onclick = () => {
  if (!canDismissLeakAlert()) return;
  lastLeakAlert = null;
  try { localStorage.removeItem(leakAlertKey); } catch (_) {}
  render(); // Display only: never sends STOP/reset/arming/movement commands.
};
function leakStatus(s) {
  const p = s?.leak_protection;
  if (!s) return 'Leak detector: no fresh telemetry';
  if (p?.enabled !== true) return 'Leak protection firmware required';
  if (p.latched) return 'LEAK LATCHED — motors and pump blocked';
  if (p.ready && p.state === 'dry') return 'Probe reports dry';
  if (p.state === 'checking_dry') return 'Checking dry probe — controls blocked';
  if (p.state === 'wet') return 'Water detected — controls blocked';
  return 'Leak input unavailable / uncertain — controls blocked';
}
function render() {
  renderLeakAlert();
  // A STOP temporarily clears the command token. Telemetry remains live while
  // all buttons still require a fresh, positive challenge via ready().
  const live = telemetryFresh(), s = live ? snapshot.controller : null;
  $('connection').textContent = live ? 'Controller online' : 'Controller offline / stale';
  $('connection').classList.toggle('ok', live);
  let reason = !live ? 'No fresh control link' : !s.operating_mode ? 'Operating firmware required' :
    s.leak_protection?.ready !== true || s.leak_protection?.latched !== false ? leakStatus(s) :
    !s.control_ready ? 'Automatic startup idle · please wait' : !uint(s.challenge_id) ? 'Stopped · waiting for fresh control token' : !ready('drive') ? 'Propulsion unavailable' : 'Hold W / A / D or a button to move';
  if (stopPending) reason = 'Stopping… release all controls';
  $('pilotState').textContent = reason; $('pilotState').classList.toggle('warn', !ready('drive'));
  for (const [action, id] of Object.entries(driveButtons)) {
    $(id).disabled = !ready('drive');
    $(id).classList.toggle('held', drive === action || drive.includes('-' + action) || (action === 'forward' && drive.startsWith('forward')));
  }
  $('pumpFill').disabled = !ready('pump') || pump < 0;
  $('pumpEmpty').disabled = !ready('pump') || pump > 0;
  $('pumpFill').classList.toggle('held', pump > 0); $('pumpEmpty').classList.toggle('held', pump < 0);
  const a = s?.sensors?.ads, d = a?.depth, b = a?.battery, m = s?.sensors?.mpu;
  metric('leakState', leakStatus(s));
  $('leakState').classList.toggle('warn', s?.leak_protection?.ready !== true);
  $('leakState').classList.toggle('danger', waterDetected(s));
  metric('leakNote', (Number.isFinite(a?.leak?.adc_volts) ? 'A2: ' + a.leak.adc_volts.toFixed(3) + ' V. ' : '') +
    (s?.leak_protection?.latched ? 'Inspect and dry the hull/probe, then restart the controller. ' : '') +
    'Software stop only; battery stays powered. An unplugged probe can look dry. Wet-test before launch.');
  metric('depthValue', d?.valid && Number.isFinite(d.metres) ? d.metres.toFixed(2) + ' m' : '—');
  metric('depthNote', !live ? 'No fresh telemetry' : d?.valid ? s.calibration?.depth_provisional ? 'Provisional · below calibrated surface' : 'Below calibrated surface' : 'Sensor unavailable · ' + (d?.fault || 'no sample'));
  metric('batteryValue', b?.valid && Number.isFinite(b.filtered_volts) ? b.filtered_volts.toFixed(2) + ' V' : '—');
  metric('batteryNote', !live ? 'No fresh telemetry' : b?.valid ? 'Measured pack voltage · not state of charge' : 'Sensor unavailable · ' + (b?.fault || 'no sample'));
  metric('imuValue', m?.ok ? 'Online' : '—'); metric('imuNote', m?.ok ? 'Raw motion available · no attitude hold' : !live ? 'No fresh telemetry' : 'No valid MPU6050 sample');
  metric('leftOutput', 'L ' + (s ? s.left_us + ' µs' : '—'));
  metric('rightOutput', 'R ' + (s ? s.right_us + ' µs' : '—'));
  metric('ballastState', !s ? 'Unknown' : s.pump_direction === 1 ? 'Filling' : s.pump_direction === -1 ? 'Emptying' : 'Stopped');
  metric('firmware', s?.version || 'No fresh firmware status');
  const diag = s ? {firmware: s.version, operating_mode: s.operating_mode, uptime_ms: s.uptime_ms,
    hardware_boot_id: s.hardware_boot_id, reset_reason: s.reset_reason, network_recovery: s.network_recovery,
    watchdog_ok: s.watchdog_ok, control_errors: s.control_errors, event: s.event,
    adc: a ? {online: a.online, address: a.address, address_selected: a.address_selected,
      address_scan_mask: a.address_scan_mask, address_scans: a.address_scans, fault: a.fault} : null,
    battery: b, depth: d, leak: a?.leak, leak_protection: s.leak_protection, mpu: m, saved_calibration: s.calibration} : {status: 'No fresh telemetry', detail: snapshot?.error || 'Connection unavailable'};
  metric('diagnostics', JSON.stringify(diag, null, 2));
}
async function pollState() {
  if (statePolling) return; statePolling = true;
  try {
    const response = await fetch('/api/state', {cache: 'no-store', signal: AbortSignal.timeout(600)});
    if (!response.ok) throw new Error('State unavailable');
    const next = await response.json(), nextEpoch = next.controller?.boot_id ?? null;
    if (epoch !== nextEpoch) { clearHolds(); epoch = nextEpoch; sequence = next.controller?.last_seq || 0; notice('Connection/startup changed: outputs stay idle until a new press.'); }
    snapshot = next; snapshotAt = performance.now();
    observeLeak(next);
    if (held() && (!ready('drive') || !ready('pump'))) stopAll('Control interlock: release all controls.');
    if (!next.fresh && held()) stopAll('Controller telemetry lost');
    if (!next.fresh) clearHolds();
  } catch (_) { const active = held(); snapshot = null; if (active) stopAll('Dashboard link lost'); clearHolds(); }
  finally { statePolling = false; render(); }
}
function cameraFresh() { return Boolean(camera && performance.now() - cameraAt < 2500); }
function detachVideo() { videoAttached = false; clearTimeout(videoRetry); videoRetry = 0; $('camera').removeAttribute('src'); $('cameraPlaceholder').hidden = false; }
function attachVideo() {
  if (!streamUrl || videoAttached || !videoWanted || document.hidden || !cameraFresh() || !camera.camera_ok) return;
  videoAttached = true; $('camera').src = streamUrl + '?t=' + Date.now();
}
$('camera').onerror = () => {
  videoAttached = false; $('cameraPlaceholder').hidden = false;
  metric('cameraTitle', 'Video not received'); metric('cameraHint', 'Only one viewer is supported. Close other live-video tabs; this page will retry.');
  if (!videoRetry && videoWanted && !document.hidden) videoRetry = setTimeout(() => { videoRetry = 0; attachVideo(); }, 1500);
};
$('camera').onload = () => { if (videoAttached && videoWanted) $('cameraPlaceholder').hidden = $('camera').naturalWidth > 0; };
$('cameraToggle').onclick = () => { videoWanted = !videoWanted; if (videoWanted) attachVideo(); else detachVideo(); renderCamera(); };
function outputsActive() { const s = snapshot?.controller; return held() || Boolean(fresh() && s && (s.pump_on || s.left_us !== 1000 || s.right_us !== 1000)); }
function renderCamera() {
  const c = cameraFresh() ? camera : null, ok = Boolean(c?.camera_ok && c?.camera_server_ok);
  $('cameraBadge').textContent = ok ? videoWanted ? 'Camera online' : 'Video paused' : 'Camera offline';
  $('cameraBadge').classList.toggle('ok', ok);
  metric('videoValue', ok ? Number(c.camera_fps || 0).toFixed(1) + ' fps' : '—');
  metric('videoNote', ok ? (c.camera_mode || '').toUpperCase() + ' · controller-sent frame rate' : 'No valid camera link');
  metric('cameraState', ok ? (c.camera_mode || '').toUpperCase() + ' · JPEG ' + c.camera_quality + ' · one viewer' : 'Camera is not answering the controller');
  if (!ok || !videoWanted) {
    $('cameraPlaceholder').hidden = false;
    metric('cameraTitle', !videoWanted ? 'Video paused' : 'Camera unavailable');
    metric('cameraHint', !videoWanted ? 'Resume video to reconnect the stream.' : 'Check the camera power and internal link. A working controller link does not prove the camera is powered.');
  } else if (videoAttached && $('camera').naturalWidth > 0) $('cameraPlaceholder').hidden = true;
  $('cameraToggle').textContent = videoWanted ? 'Pause video' : 'Resume video'; $('cameraToggle').disabled = !ok;
  const locked = !c?.camera_initialized || cameraBusy || outputsActive();
  $('cameraMode').disabled = $('cameraQuality').disabled = locked;
  for (const option of $('cameraMode').options) option.disabled = !c?.camera_supported_modes?.includes(option.value);
  if (!cameraBusy && c) {
    if (modes.includes(c.camera_requested_mode)) $('cameraMode').value = c.camera_requested_mode;
    if (document.activeElement !== $('cameraQuality') && Number.isInteger(c.camera_requested_quality)) {
      $('cameraQuality').value = String(c.camera_requested_quality); $('cameraQualityValue').textContent = String(c.camera_requested_quality);
    }
  }
  $('cameraLamp').disabled = !c || cameraBusy || outputsActive() || typeof c.camera_lamp_on !== 'boolean';
  $('cameraLamp').textContent = !c ? 'Light unavailable' : c.camera_lamp_on ? 'Turn light OFF' : 'Turn light ON';
  $('cameraLamp').setAttribute('aria-pressed', c?.camera_lamp_on === true ? 'true' : 'false');
  metric('lampState', c ? c.camera_lamp_on ? 'Confirmed ON' : 'Confirmed OFF' : 'Status unknown');
}
async function cameraChange(value) {
  if (!cameraFresh() || cameraBusy || outputsActive()) return;
  cameraBusy = true; render(); renderCamera();
  try { await post('/api/camera', value); notice('Camera setting sent; waiting for reported confirmation.'); }
  catch (e) { notice(e.message, true); }
  finally { cameraBusy = false; pollCamera(); render(); }
}
$('cameraMode').onchange = () => cameraChange({mode: $('cameraMode').value});
$('cameraQuality').oninput = () => { $('cameraQualityValue').textContent = $('cameraQuality').value; };
$('cameraQuality').onchange = () => cameraChange({quality: Number($('cameraQuality').value)});
$('cameraLamp').onclick = () => { if (cameraFresh() && typeof camera.camera_lamp_on === 'boolean') cameraChange({lamp: camera.camera_lamp_on ? 0 : 1}); };
async function pollCamera() {
  if (cameraPolling) return; cameraPolling = true;
  try {
    const response = await fetch('/api/camera', {cache: 'no-store', signal: AbortSignal.timeout(900)});
    if (!response.ok) throw new Error('Camera unavailable');
    camera = await response.json(); cameraAt = performance.now();
    if (camera.camera_ok && camera.camera_server_ok) attachVideo(); else detachVideo();
  } catch (_) { camera = null; detachVideo(); }
  finally { cameraPolling = false; renderCamera(); }
}
async function begin() {
  render(); renderCamera();
  try {
    const response = await fetch('/api/session', {cache: 'no-store'});
    if (!response.ok) throw new Error('Session unavailable');
    const session = await response.json(); token = session.token; streamUrl = session.stream_url;
    pollState(); pollCamera();
    setInterval(pollState, 100); setInterval(pollCamera, 1000); setInterval(commandTick, 200);
    setInterval(() => { if (held() && ((drive && !ready('drive')) || (pump && !ready('pump')))) stopAll('Telemetry expired: stopped.'); render(); renderCamera(); }, 50);
  } catch (_) { notice('Dashboard unavailable. Refresh to reconnect; no controls are running.', true); }
}
begin();
