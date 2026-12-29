'use strict';
const $ = id => document.getElementById(id);
let token = '', streamUrl = '', snapshot = null, snapshotAt = 0, bootId = null;
let sequence = 0, holdingThrusters = false, holdingPumpDirection = 0, commandInFlight = false;
let cameraWanted = true, cameraAttached = false, cameraAvailable = false, cameraRetry = null;
let cameraSettingsBusy = false, cameraLampBusy = false, cameraQualityEditing = false;
let cameraStatus = null, cameraStatusAt = 0, cameraLampAcknowledged = null, cameraLampPending = null;
let pollingState = false, pollingCamera = false;
let commissioningBusy = false, commissioningPending = null, previousControllerFresh = false, disarmInFlight = false;
const cameraModes = ['qvga', 'vga', 'svga', 'xga', 'sxga', 'uxga'];
const configurationInputs = {mpu: 'cfgMpu', sonar: 'cfgSonar', ads: 'cfgAds', left: 'cfgLeft', right: 'cfgRight', pump: 'cfgPump'};
const calibrationInputs = {battery_ratio: 'batteryRatio', battery_gain: 'batteryGain', depth_v4: 'depthV4', depth_v20: 'depthV20', depth_range_m: 'depthRange'};
const calibrationDefaults = {battery_ratio: 5, battery_gain: 1, depth_v4: 0, depth_v20: 1, depth_range_m: 5};

function uint32(value) { return Number.isInteger(value) && value > 0 && value <= 0xffffffff; }
function controllerFresh() {
  const state = snapshot?.controller;
  return Boolean(token && snapshot?.fresh && performance.now() - snapshotAt < 350 &&
    state && uint32(state.boot_id) && uint32(state.challenge_id) && !document.hidden);
}
function integratedController() {
  const configuration = snapshot?.controller?.configuration;
  return Boolean(configuration && Object.keys(configurationInputs).every(key => typeof configuration[key] === 'boolean'));
}
function configured(key) {
  if (integratedController()) return snapshot.controller.configuration[key] === true;
  if (snapshot?.controller && 'configuration' in snapshot.controller) return false;
  return Boolean(snapshot?.controller?.actuators_enabled); // Older controller UI remains usable.
}
function nextToken() {
  if (!controllerFresh()) throw new Error('Fresh controller telemetry is required.');
  const state = snapshot.controller;
  sequence = Math.max(sequence, state.last_seq || 0, snapshot.last_sent_seq || 0) + 1;
  if (!uint32(sequence)) throw new Error('Sequence exhausted; reconnect before continuing.');
  return {boot_id: state.boot_id, challenge_id: state.challenge_id, seq: sequence};
}
function clearLocalControls() {
  holdingThrusters = false; holdingPumpDirection = 0;
  $('enable').checked = false;
}
function resetCommissionDraft(resetNumbers = false) {
  for (const id of Object.values(configurationInputs)) $(id).checked = false;
  for (const id of ['wiringAck', 'actuatorAck', 'batteryVerified', 'depthVerified', 'calibrationAck']) $(id).checked = false;
  if (resetNumbers) for (const [key, id] of Object.entries(calibrationInputs)) $(id).value = String(calibrationDefaults[key]);
}
function commissioningAvailable() {
  return Boolean(controllerFresh() && integratedController() && !commissioningBusy && !commissioningPending &&
    !commandInFlight && !holdingThrusters && holdingPumpDirection === 0 && !freshOutputsActive());
}
function calibrationDraft() {
  const depthVerified = $('depthVerified').checked;
  const result = {battery_verified: $('batteryVerified').checked, depth_verified: depthVerified,
    depth_provisional: !depthVerified && snapshot?.controller?.calibration?.depth_provisional === true};
  const bounds = {battery_ratio: [1, 20], battery_gain: [0.5, 2], depth_v4: [0, 3.3], depth_v20: [0, 3.3], depth_range_m: [0.1, 100]};
  for (const [key, id] of Object.entries(calibrationInputs)) {
    const raw = $(id).value, value = Number(raw);
    if (typeof raw !== 'string' || raw.trim() === '' || !Number.isFinite(value) || value < bounds[key][0] || value > bounds[key][1])
      throw new Error('Enter a finite calibration value within each displayed range.');
    result[key] = value;
  }
  if ((result.depth_verified || result.depth_provisional) && result.depth_v20 - result.depth_v4 < 0.1 - 1e-12)
    throw new Error('Configured depth calibration needs at least 0.1 V between 4 mA and 20 mA.');
  return result;
}
function updateCommissionControls() {
  const available = commissioningAvailable();
  for (const id of [...Object.values(configurationInputs), ...Object.values(calibrationInputs),
    'wiringAck', 'actuatorAck', 'batteryVerified', 'depthVerified', 'calibrationAck', 'loadConfiguration', 'loadCalibration']) $(id).disabled = !available;
  const selectsActuator = ['left', 'right', 'pump'].some(key => $(configurationInputs[key]).checked);
  $('applyConfiguration').disabled = !available || !$('wiringAck').checked || (selectsActuator && !$('actuatorAck').checked);
  let calibrationValid = true;
  try { calibrationDraft(); } catch (_) { calibrationValid = false; }
  $('applyCalibration').disabled = !available || !$('calibrationAck').checked || !calibrationValid;
  $('disarm').disabled = !token;
}
function commissionMatches(attempt, state) {
  if (attempt.kind === 'disarm') return state.configuration && ['left', 'right', 'pump'].every(key => state.configuration[key] === false);
  const reported = attempt.kind === 'configure' ? state.configuration : state.calibration;
  if (!reported || typeof reported !== 'object') return false;
  return Object.entries(attempt.values).every(([key, value]) => typeof value === 'boolean' ? reported[key] === value :
    typeof reported[key] === 'number' && Number.isFinite(reported[key]) && Math.abs(reported[key] - value) <= 1e-5);
}
async function applyCommission(kind, values) {
  if (!commissioningAvailable()) return;
  let credentials;
  try { credentials = nextToken(); } catch (error) { message(error.message, true); return; }
  clearLocalControls();
  const attempt = {kind, values, bootId: credentials.boot_id};
  commissioningPending = attempt; commissioningBusy = true;
  resetCommissionDraft(); updateButtons();
  $('commissionState').textContent = 'Request sent once; waiting for a new controller epoch and matching reported values.';
  try {
    await post(kind === 'configure' ? '/api/configure' : '/api/calibrate', {type: kind, ...credentials, ...values});
    if (commissioningPending === attempt) message('Request sent. Outputs stay stopped; reported setup confirms the result.');
  } catch (error) {
    // An uncertain write is not permission to resend with a fresher nonce.
    // Keep the local barrier until a changed epoch is observed or explicit
    // DISARM resets it. Neither timer nor reconnect replays this request.
    if (commissioningPending === attempt) {
      if (error.status >= 400 && error.status < 500) commissioningPending = null;
      $('commissionState').textContent = 'Outcome unconfirmed. Use Disable actuator channels to reset the session before deliberately retrying.';
      message(error.message + ' No automatic retry.', true);
    }
  } finally { commissioningBusy = false; updateButtons(); pollState(); }
}
async function disableActuators() {
  if (!token || disarmInFlight) return;
  clearLocalControls(); resetCommissionDraft();
  commissioningPending = {kind: 'disarm', values: {}, bootId: snapshot?.controller?.boot_id ?? bootId};
  disarmInFlight = true;
  updateButtons();
  try {
    await post('/api/disarm', {});
    message('Disable request sent; controller telemetry must confirm actuator channels are disabled.');
  } catch (error) { message(error.message + ' Physical power isolation is still required when working on wiring.', true); }
  finally { disarmInFlight = false; updateButtons(); pollState(); }
}

function message(text, error = false) {
  $('message').textContent = text;
  $('message').classList.toggle('error', error);
}
async function post(path, value) {
  const response = await fetch(path, {method: 'POST', cache: 'no-store',
    headers: {'Content-Type': 'application/json', 'X-AUV-Token': token},
    body: JSON.stringify(value), signal: AbortSignal.timeout(700)});
  const data = await response.json();
  if (!response.ok) {
    const error = new Error(data.error || data.event || 'Request rejected');
    error.status = response.status;
    throw error;
  }
  return data;
}
function ready(kind = null) {
  const state = snapshot?.controller;
  if (!controllerFresh() || commissioningBusy || commissioningPending) return false;
  if (!integratedController()) return !('configuration' in state) && Boolean(state.wiring_confirmed && state.actuators_enabled && state.escs_armed);
  if (!state.control_ready) return false;
  const thrusters = Boolean((configured('left') || configured('right')) && state.escs_armed);
  const pump = configured('pump');
  return kind === 'thrusters' ? thrusters : kind === 'pump' ? pump : thrusters || pump;
}
function updateButtons() {
  const enabled = $('enable').checked;
  $('thrusters').disabled = !(enabled && ready('thrusters'));
  $('pumpFill').disabled = !(enabled && ready('pump')) || holdingPumpDirection < 0;
  $('pumpEmpty').disabled = !(enabled && ready('pump')) || holdingPumpDirection > 0;
  $('left').disabled = !ready('thrusters') || !configured('left');
  $('right').disabled = !ready('thrusters') || !configured('right');
  $('thrusters').classList.toggle('held', holdingThrusters);
  $('pumpFill').classList.toggle('held', holdingPumpDirection > 0);
  $('pumpEmpty').classList.toggle('held', holdingPumpDirection < 0);
  updateCommissionControls();
  updateCameraControls();
}
function clearHolds() {
  holdingThrusters = false; holdingPumpDirection = 0;
  updateButtons();
}
function stopAll(reason = 'Stopped', disarm = true) {
  clearHolds();
  if (disarm) $('enable').checked = false;
  updateButtons();
  message(reason);
  // A STOP bypasses a pending run HTTP request. Controller STOP invalidates all
  // outstanding challenge tokens, preventing a delayed old run from restarting.
  if (token) post('/api/stop', {}).catch(() => message('Stop transport unavailable; controller command expiry remains active.', true));
}
async function commandTick() {
  if (!holdingThrusters && holdingPumpDirection === 0) return;
  if ((holdingThrusters && !ready('thrusters')) || (holdingPumpDirection !== 0 && !ready('pump')) || !$('enable').checked) {
    stopAll('Controls disabled: fresh controller telemetry required.', true);
    return;
  }
  if (commandInFlight) return; // Never build a queue of held commands.
  let credentials;
  try { credentials = nextToken(); } catch (error) { stopAll(error.message); return; }
  const command = {type: 'command', ...credentials,
    left_us: holdingThrusters && configured('left') ? Number($('left').value) : 1000,
    right_us: holdingThrusters && configured('right') ? Number($('right').value) : 1000,
    pump: holdingPumpDirection};
  commandInFlight = true;
  try {
    await post('/api/command', command);
    message('Command sent; actual output state is shown below.');
  } catch (error) {
    stopAll(error.message, true);
  } finally { commandInFlight = false; }
}
function hold(button, kind, direction = 0) {
  button.addEventListener('pointerdown', event => {
    event.preventDefault();
    if (!ready(kind) || !$('enable').checked || (event.pointerType === 'mouse' && event.button !== 0)) return;
    button.setPointerCapture?.(event.pointerId);
    if (kind === 'thrusters') holdingThrusters = true;
    else if (holdingPumpDirection === 0) holdingPumpDirection = direction;
    updateButtons();
    commandTick();
  });
  const release = event => {
    event.preventDefault();
    const wasHeld = kind === 'thrusters' ? holdingThrusters : holdingPumpDirection === direction;
    if (wasHeld) stopAll('Released: all outputs stopped.', false);
  };
  button.addEventListener('pointerup', release);
  button.addEventListener('pointercancel', release);
  button.addEventListener('lostpointercapture', release);
}
hold($('thrusters'), 'thrusters');
hold($('pumpFill'), 'pump', 1);
hold($('pumpEmpty'), 'pump', -1);
$('stop').onclick = () => stopAll('STOP requested');
$('disarm').onclick = disableActuators;
$('loadConfiguration').onclick = () => {
  if (!commissioningAvailable()) return;
  resetCommissionDraft();
  for (const [key, id] of Object.entries(configurationInputs)) $(id).checked = snapshot.controller.configuration[key];
  $('commissionState').textContent = 'Reported setup copied into draft. Review wiring confirmations before applying; no command was sent.';
  updateButtons();
};
$('loadCalibration').onclick = () => {
  if (!commissioningAvailable()) return;
  const calibration = snapshot.controller.calibration;
  if (!calibration) return;
  for (const [key, id] of Object.entries(calibrationInputs)) if (Number.isFinite(calibration[key])) $(id).value = String(calibration[key]);
  $('batteryVerified').checked = calibration.battery_verified === true;
  $('depthVerified').checked = calibration.depth_verified === true;
  $('calibrationAck').checked = false;
  updateButtons();
};
$('applyConfiguration').onclick = () => {
  if (!commissioningAvailable() || !$('wiringAck').checked) return;
  const values = Object.fromEntries(Object.entries(configurationInputs).map(([key, id]) => [key, $(id).checked]));
  if ((values.left || values.right || values.pump) && !$('actuatorAck').checked) {
    message('Confirm the selected actuator wiring and idle checks before enabling those channels.', true); return;
  }
  return applyCommission('configure', values);
};
$('applyCalibration').onclick = () => {
  if (!commissioningAvailable() || !$('calibrationAck').checked) return;
  try { return applyCommission('calibrate', calibrationDraft()); }
  catch (error) { message(error.message, true); }
};
for (const id of [...Object.values(configurationInputs), ...Object.values(calibrationInputs),
  'wiringAck', 'actuatorAck', 'batteryVerified', 'depthVerified', 'calibrationAck']) {
  $(id).onchange = updateButtons;
}
$('enable').onchange = () => {
  if (!$('enable').checked) stopAll('Controls disabled');
  else if (!ready()) { $('enable').checked = false; message('Wait for a ready controller with outputs enabled.', true); }
  updateButtons();
};
for (const name of ['left', 'right']) {
  $(name).oninput = () => { $(name + 'Value').textContent = $(name).value + ' µs'; };
}
document.addEventListener('contextmenu', event => { if (event.target.closest('button')) event.preventDefault(); });
window.addEventListener('blur', () => { if ($('enable').checked || holdingThrusters || holdingPumpDirection !== 0) stopAll('Window lost focus'); });
window.addEventListener('pagehide', () => stopAll('Page closed'));
document.addEventListener('visibilitychange', () => {
  if (document.hidden) { stopAll('Tab hidden'); stopCamera(); }
  else startCamera();
});

function voltage(value, decimals = 3) { return Number.isFinite(value) ? value.toFixed(decimals) + ' V' : 'unavailable'; }
async function pollState() {
  if (pollingState) return;
  pollingState = true;
  try {
    const response = await fetch('/api/state', {cache: 'no-store', signal: AbortSignal.timeout(600)});
    if (!response.ok) throw new Error('Status unavailable');
    const next = await response.json();
    const nextBoot = next.controller?.boot_id ?? null;
    const controlsWereActive = $('enable').checked || holdingThrusters || holdingPumpDirection !== 0;
    if (bootId !== nextBoot) {
      // boot_id is a CONTROL EPOCH, also changed by configure/calibrate/disarm.
      // The controller has already stopped outputs. Sending another STOP here
      // could rotate it again forever; clear local state without any POST.
      if (bootId !== null && nextBoot !== null && !next.controller?.configuration)
        stopAll('Legacy controller restarted: controls disabled');
      clearLocalControls(); resetCommissionDraft();
      if (next.fresh && commissioningPending && nextBoot !== commissioningPending.bootId) {
        const attempt = commissioningPending;
        commissioningPending = null;
        const matches = commissionMatches(attempt, next.controller);
        $('commissionState').textContent = matches ?
          'Controller reports the requested values. Outputs are stopped; review readiness before using controls.' :
          'Controller epoch changed, but the requested values are not confirmed. Review the reported setup before retrying.';
        message(matches ? 'Reported setup updated; session controls remain disabled.' : 'Setup outcome not confirmed.', !matches);
      } else if (bootId !== null && nextBoot !== null) message('Controller epoch changed: session controls disabled.');
      bootId = nextBoot;
      sequence = next.controller?.last_seq || 0;
    }
    snapshot = next; snapshotAt = performance.now();
    if (commissioningPending && next.commissioning_error && !next.awaiting_boot_change) {
      commissioningPending = null; clearLocalControls(); resetCommissionDraft();
      $('commissionState').textContent = 'Setup outcome unconfirmed. Review the reported values and fresh telemetry before making another explicit request.';
      message(next.commissioning_error + ' No request was replayed.', true);
    }
    if (!next.fresh) {
      if (previousControllerFresh) resetCommissionDraft();
      clearLocalControls();
      if (controlsWereActive && !commissioningPending && !next.awaiting_boot_change) stopAll('Controller telemetry lost');
    }
    previousControllerFresh = next.fresh === true;
    $('connection').textContent = next.fresh ? 'Controller online' : next.awaiting_boot_change ? 'Awaiting new control epoch' : next.connected ? 'Waiting for controller' : 'Disconnected';
    $('connection').classList.toggle('ok', next.fresh);
    const s = next.controller;
    if (!s) {
      $('outputs').textContent = next.error || 'Waiting for controller';
      $('telemetry').textContent = 'No fresh controller telemetry';
      $('hardwareState').textContent = 'No current reported setup. Draft selections never enable hardware by themselves.';
      $('calibrationState').textContent = 'No current reported calibration';
      return;
    }
    const configuration = s.configuration || {};
    $('hardwareState').textContent = integratedController() ?
      `Reported software enables · revision ${s.configuration_revision ?? 'unknown'}\n` +
      Object.keys(configurationInputs).map(key => `${key.toUpperCase()}: ${configuration[key] ? 'enabled' : 'disabled'}`).join('\n') +
      (next.fresh ? '' : '\nSTALE — not current confirmation') : 'Legacy controller: runtime setup is unavailable in this firmware.';
    const calibration = s.calibration || {};
    const depthCalibrationState = calibration.depth_verified ? 'verified' :
      calibration.depth_provisional ? 'PROVISIONAL — extrapolated from a shallow reference' : 'not configured';
    $('calibrationState').textContent = `Calibration storage: ${calibration.persistent ? 'persistent' : 'volatile/unavailable'}\nReported battery conversion: ${calibration.battery_verified ? 'verified' : 'not verified'}\nDivider: ${Number.isFinite(calibration.battery_ratio) ? calibration.battery_ratio : '—'} · gain: ${Number.isFinite(calibration.battery_gain) ? calibration.battery_gain : '—'}\nReported depth conversion: ${depthCalibrationState}\n4 mA: ${voltage(calibration.depth_v4)} · estimated 20 mA: ${voltage(calibration.depth_v20)}\nRange: ${Number.isFinite(calibration.depth_range_m) ? calibration.depth_range_m + ' m' : '—'}${next.fresh ? '' : '\nSTALE — not current confirmation'}`;
    const pumpState = s.pump_direction === 1 ? 'FILLING' : s.pump_direction === -1 ? 'EMPTYING' : s.pump_on ? 'ON (legacy direction unknown)' : 'OFF';
    $('outputs').textContent = `${s.version || 'Controller'}\nControl epoch: ${s.boot_id}\nControl startup gate: ${s.control_ready ?? s.escs_armed ? 'ready' : 'not ready'}\nSelected ESC PWM gate: ${s.escs_armed ? 'ready (not physical arming proof)' : 'not ready'}\nLeft: ${s.left_us} µs · right: ${s.right_us} µs\nBallast pump: ${pumpState}\nAccepted sequence: ${s.last_seq}\nCommand-expiry stops: ${s.command_timeouts ?? 0}\n${s.event || ''}${next.fresh ? '' : '\nSTALE — these are not live output readings'}`;
    const sensors = s.sensors || {}, a = sensors.ads || s.analog || {}, b = a.battery || {}, d = a.depth || {};
    const mpu = sensors.mpu || {ok: s.mpu_ok, accel_g: s.accel_g, gyro_dps: s.gyro_dps};
    const sonar = sensors.sonar || {ok: s.sonar_ok, mm: s.sonar_mm};
    const vector = values => Array.isArray(values) && values.length === 3 && values.every(Number.isFinite) ? values.join(' / ') : '—';
    const depthConfigured = calibration.depth_verified || calibration.depth_provisional || d.configured;
    $('telemetry').textContent = `Sensor setup: ${sensors.config_pending ? 'pending' : sensors.task_ready === false ? 'task unavailable' : 'reported'} · requested ${sensors.requested_revision ?? '—'} / applied ${sensors.applied_revision ?? '—'}\nMPU6050: ${mpu.ok ? 'valid raw sample' : 'unavailable'}\nAcceleration: ${mpu.ok ? vector(mpu.accel_g) + ' g' : '—'}\nRotation: ${mpu.ok ? vector(mpu.gyro_dps) + ' °/s' : '—'}\nSR04M: ${sonar.ok && Number.isFinite(sonar.mm) ? sonar.mm + ' mm (air)' : 'no valid reading'}\n\nADS1115: ${a.online ? 'online' : 'offline'}\nBattery: ${b.valid ? voltage(b.filtered_volts) : 'unavailable'}\nBattery raw: ${b.valid ? voltage(b.volts) : 'unavailable'}\nA0: ${voltage(b.adc_volts, 4)} · ${b.fault || 'not ready'}\n\nDepth: ${d.valid && Number.isFinite(d.metres) ? d.metres.toFixed(3) + ' m' : depthConfigured ? 'invalid' : 'NOT CALIBRATED'}\nA1: ${voltage(d.adc_volts, 4)} · ${d.fault || 'not configured'}${next.fresh ? '' : '\n\nSTALE — do not use these readings'}`;
  } catch (_) {
    snapshot = null;
    if ($('enable').checked || holdingThrusters || holdingPumpDirection !== 0) stopAll('Dashboard connection lost');
    clearLocalControls(); resetCommissionDraft(); previousControllerFresh = false;
    $('connection').textContent = 'Disconnected'; $('connection').classList.remove('ok');
    $('outputs').textContent = 'No fresh controller state. Local controls are disabled.';
    $('telemetry').textContent = 'No fresh telemetry — previous readings cleared.';
    $('hardwareState').textContent = 'No current reported setup';
    $('calibrationState').textContent = 'No current reported calibration';
  } finally { pollingState = false; updateButtons(); }
}

function stopCamera() {
  cameraAttached = false;
  clearTimeout(cameraRetry); cameraRetry = null;
  $('camera').removeAttribute('src');
}
function startCamera() {
  if (!cameraWanted || !cameraAvailable || cameraAttached || document.hidden || !streamUrl) return;
  cameraAttached = true;
  $('camera').src = streamUrl + '?t=' + Date.now();
}
$('camera').onerror = () => {
  cameraAttached = false;
  if (cameraWanted && !document.hidden && !cameraRetry) cameraRetry = setTimeout(() => { cameraRetry = null; startCamera(); }, 1500);
};
$('cameraToggle').onclick = () => {
  cameraWanted = !cameraWanted;
  $('cameraToggle').textContent = cameraWanted ? 'Pause video' : 'Resume video';
  if (cameraWanted) startCamera(); else stopCamera();
};
function freshOutputsActive() {
  const s = snapshot?.controller;
  return Boolean(s && snapshot.fresh && performance.now() - snapshotAt < 350 &&
    (s.pump_on || s.left_us !== 1000 || s.right_us !== 1000));
}
function cameraReady() {
  // The GPIO lamp is independent of sensor initialization and video streaming.
  return Boolean(token && cameraStatus && performance.now() - cameraStatusAt < 2500);
}
function supportedCameraModes() {
  return Array.isArray(cameraStatus?.camera_supported_modes) ?
    cameraStatus.camera_supported_modes.filter(mode => cameraModes.includes(mode)) :
    cameraStatus?.camera_server_ok ? ['qvga'] : [];
}
function cameraImageReady() {
  // A failed runtime configuration must not disable the controls needed to
  // recover it. Only initialized sensor capabilities / worker availability
  // matter here, not the current camera_ok (valid-stream) flag.
  return Boolean(cameraReady() && cameraStatus.camera_server_ok &&
    cameraStatus.camera_initialized !== false && supportedCameraModes().length);
}
function updateCameraControls() {
  const available = cameraReady();
  const imageLocked = !cameraImageReady() || cameraSettingsBusy || freshOutputsActive() || holdingThrusters || holdingPumpDirection !== 0;
  $('cameraMode').disabled = $('cameraQuality').disabled = imageLocked;
  $('cameraToggle').disabled = !available || !cameraAvailable;
  $('cameraLamp').disabled = !available || cameraLampBusy || cameraLampAcknowledged === null;
  // Only camera status, never an optimistic click or a saved preference, changes
  // the indicated light state. Poll/reconnect paths contain no lamp POST.
  $('cameraLamp').setAttribute('aria-pressed', cameraLampAcknowledged === true ? 'true' : 'false');
  $('cameraLamp').textContent = cameraLampAcknowledged === true ? 'Turn light OFF' : 'Turn light ON';
  $('cameraLampState').textContent = cameraLampAcknowledged === null ? 'Light: awaiting confirmation (default OFF)' :
    `Light: ${cameraLampAcknowledged ? 'ON' : 'OFF'}${!available ? ' (last confirmed; unavailable)' : cameraLampPending !== null ? ' (last confirmed; change pending)' : ' (confirmed)'}`;
}
async function changeCameraImage(values) {
  if (!cameraImageReady() || cameraSettingsBusy) return;
  if (freshOutputsActive() || holdingThrusters || holdingPumpDirection !== 0) {
    message('Stop active outputs before changing camera resolution or JPEG quality.', true);
    return;
  }
  cameraSettingsBusy = true;
  updateCameraControls();
  try {
    await post('/api/camera', values);
    message('Camera settings requested; camera status confirms application.');
  } catch (error) { message(error.message, true); }
  finally { cameraSettingsBusy = false; cameraQualityEditing = false; updateCameraControls(); pollCamera(); }
}
$('cameraMode').onchange = () => changeCameraImage({mode: $('cameraMode').value});
$('cameraQuality').oninput = () => {
  cameraQualityEditing = true;
  $('cameraQualityValue').textContent = $('cameraQuality').value;
};
$('cameraQuality').onchange = () => {
  cameraQualityEditing = false;
  return changeCameraImage({quality: Number($('cameraQuality').value)});
};
$('cameraQuality').onblur = () => { cameraQualityEditing = false; };
$('cameraLamp').onclick = async () => {
  if (!cameraReady() || cameraLampBusy || cameraLampAcknowledged === null) return;
  const wanted = cameraLampAcknowledged ? 0 : 1;
  cameraLampBusy = true;
  cameraLampPending = Boolean(wanted);
  updateCameraControls();
  try {
    await post('/api/camera', {lamp: wanted});
    message('Light change requested; waiting for camera confirmation.');
  } catch (error) {
    // A timed-out HTTP response does not prove the device ignored the request.
    cameraLampAcknowledged = null;
    cameraLampPending = null;
    message(error.message, true);
  } finally { cameraLampBusy = false; updateCameraControls(); pollCamera(); }
};
function applyCameraStatus(s) {
  cameraStatus = s;
  cameraStatusAt = performance.now();
  cameraAvailable = Boolean(s.camera_ok && s.camera_server_ok);
  if (typeof s.camera_lamp_on === 'boolean') {
    cameraLampAcknowledged = s.camera_lamp_on;
    if (cameraLampPending === cameraLampAcknowledged) cameraLampPending = null;
  } else cameraLampAcknowledged = null;
  const supported = supportedCameraModes();
  for (const option of $('cameraMode').options) option.disabled = !supported.includes(option.value);
  if (!cameraSettingsBusy && supported.includes(s.camera_requested_mode || s.camera_mode))
    $('cameraMode').value = s.camera_requested_mode || s.camera_mode;
  const requestedQuality = s.camera_requested_quality;
  if (!cameraSettingsBusy && !cameraQualityEditing && Number.isInteger(requestedQuality) && requestedQuality >= 10 && requestedQuality <= 30) {
    $('cameraQuality').value = String(requestedQuality);
    $('cameraQualityValue').textContent = String(requestedQuality);
  }
  const quality = Number.isInteger(s.camera_quality) ? s.camera_quality : 'unconfirmed';
  const requested = s.camera_requested_revision, processed = s.camera_processed_revision, applied = s.camera_applied_revision;
  const revisionsKnown = [requested, processed, applied].every(Number.isInteger);
  const failed = Boolean(s.camera_configuration_failed || s.camera_mode_failed);
  const pending = Boolean(s.camera_transitioning || (revisionsKnown && requested !== processed));
  // Processed != applied means failure, not an endlessly pending request.
  const configuration = s.camera_scheduling_failed ? ' · settings scheduling FAILED — retry request' :
    pending ? ' · settings pending' : failed ? ' · settings change FAILED' :
    s.camera_configuration_valid === false ? ' · camera configuration invalid' : '';
  const revisionText = revisionsKnown ? ` · config requested ${requested} / processed ${processed} / applied ${applied}` : '';
  const streamState = cameraAvailable ? `${Number(s.camera_fps || 0).toFixed(1)} fps sent · ${s.camera_frames || 0} frames` :
    cameraImageReady() ? 'No valid stream — retry a supported mode/quality to recover' : 'Camera sensor/video server not ready; light is independent';
  $('cameraState').textContent = `${s.camera_mode?.toUpperCase() || 'Unknown mode'} · JPEG ${quality} · ${streamState}${configuration}${revisionText}\nSupported: ${supported.map(mode => mode.toUpperCase()).join(', ') || 'none reported'}`;
  updateCameraControls();
  if (cameraAvailable) startCamera(); else stopCamera();
}
async function pollCamera() {
  if (pollingCamera) return;
  pollingCamera = true;
  try {
    const response = await fetch('/api/camera', {cache: 'no-store', signal: AbortSignal.timeout(900)});
    if (!response.ok) throw new Error('Camera unavailable');
    applyCameraStatus(await response.json());
  } catch (_) {
    cameraAvailable = false;
    cameraStatus = null;
    cameraLampPending = null; // No pending ON preference survives a lost connection.
    $('cameraState').textContent = 'Camera status unavailable';
    stopCamera();
  } finally { pollingCamera = false; updateCameraControls(); }
}
async function begin() {
  try {
    resetCommissionDraft(true);
    const response = await fetch('/api/session', {cache: 'no-store'});
    const session = await response.json();
    token = session.token; streamUrl = session.stream_url;
    pollState(); pollCamera();
    setInterval(pollState, 100);
    setInterval(pollCamera, 1000);
    setInterval(commandTick, 200);
    setInterval(() => { if ((holdingThrusters || holdingPumpDirection !== 0) && !ready()) stopAll('Controller telemetry expired'); }, 50);
  } catch (_) { message('Could not start local dashboard. Refresh this page.', true); }
}
begin();
