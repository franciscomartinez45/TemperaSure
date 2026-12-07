const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const fs = require('node:fs');

const flow = JSON.parse(fs.readFileSync('nodered/flows.json', 'utf8'));
const byName = (name) => flow.find((node) => node.name === name);
const warnings = [];
// Node-RED's global context: secure-settings.js puts Node's crypto module there.
const globalContext = { get: (key) => ({ crypto })[key] };
const run = (name, msg, envValues = {}, flowValues = {}, contextValues = {}) => {
  const node = byName(name);
  const execute = new Function('msg', 'node', 'env', 'context', 'flow', 'global', node.func);
  return execute(msg, {
    error: (error) => { throw new Error(error); },
    warn: (text) => { warnings.push(text); },
  },
    { get: (key) => envValues[key] },
    {
      get: (key) => contextValues[key],
      set: (key, value) => { contextValues[key] = value; },
    },
    { get: (key) => flowValues[key], set: (key, value) => { flowValues[key] = value; } },
    globalContext);
};

for (const node of flow.filter((item) => item.type === 'function')) {
  new Function('msg', 'node', 'env', 'context', 'flow', 'global', node.func);
}

process.env.NODE_RED_ADMIN_HASH = `$2b$05$${'x'.repeat(53)}`;
const settings = require('../nodered/secure-settings.js');
assert.equal(settings.functionGlobalContext.crypto.verify, crypto.verify);

const reading = {
  device_id: 'ts-01', boot_id: 'AAAABBBBCCCCDDDD', seq: 7,
  ts: '2026-11-19T00:00:00Z', temp_c: 27, status: 'alarm',
  limits_c: [20, 26.6667], buffered: false, sim: false,
  rssi: -55, uptime_s: 300, dropped: 0,
};
// The MQTT node passes the exact bytes the device sent (the signature covers them).
assert.equal(byName('reading').datatype, 'utf8');
const raw = JSON.stringify(reading);
const validated = run('Validate telemetry', { payload: raw });
assert.equal(validated.params.$seq, 7);
assert.equal(validated.signatureChecked, false);
assert.match(warnings.pop(), /TS_DEVICE_PUBKEY is not set/);
assert.equal(run('Validate telemetry', { payload: reading }), null);   // not the raw bytes
assert.equal(run('Validate telemetry', { payload: '{not json' }), null);

// Signed the way the firmware does it: SHA-256 of the JSON, ECDSA P-256 (the ATECC608A),
// r||s as 128 hex, appended as the last field. The public key is X||Y as 128 hex.
const deviceKey = crypto.generateKeyPairSync('ec', { namedCurve: 'P-256' });
const rawHex = (key) => {
  const jwk = key.publicKey.export({ format: 'jwk' });
  return Buffer.from(jwk.x, 'base64url').toString('hex') + Buffer.from(jwk.y, 'base64url').toString('hex');
};
const signWith = (key, body) => `${body.slice(0, -1)},"sig":"${crypto.sign('sha256', Buffer.from(body),
  { key: key.privateKey, dsaEncoding: 'ieee-p1363' }).toString('hex')}"}`;
const keyEnv = { TS_DEVICE_PUBKEY: rawHex(deviceKey) };
const signed = signWith(deviceKey, raw);
const verified = run('Validate telemetry', { payload: signed }, keyEnv);
assert.equal(verified.signatureChecked, true);
assert.equal(verified.reading.sig, undefined);
assert.equal(verified.params.$seq, 7);
assert.equal(run('Validate telemetry', { payload: signed }, { TS_DEVICE_PUBKEY: rawHex(deviceKey).toUpperCase() }).params.$seq, 7);
assert.equal(run('Validate telemetry', { payload: signed.replace('"temp_c":27', '"temp_c":22') }, keyEnv), null);
assert.match(warnings.pop(), /signature does not match/);
assert.equal(run('Validate telemetry', { payload: raw }, keyEnv), null);
assert.match(warnings.pop(), /no signature/);
const otherKey = crypto.generateKeyPairSync('ec', { namedCurve: 'P-256' });
assert.equal(run('Validate telemetry', { payload: signWith(otherKey, raw) }, keyEnv), null);
assert.equal(run('Validate telemetry', { payload: signed }, { TS_DEVICE_PUBKEY: '00'.repeat(64) }), null);
assert.throws(() => run('Validate telemetry', { payload: signed }, { TS_DEVICE_PUBKEY: 'abc' }), /128 hex/);
assert.equal(run('Validate telemetry', { payload: signWith(deviceKey, JSON.stringify({ ...reading, device_id: 'x' })) }, keyEnv), null);

assert.match(byName('Check reading already saved').sql, /MAX\(seq\).*AS max_seq/);
const newRoute = run('Route new or duplicate reading',
  { ...validated, payload: [{ existing: 0, previous_status: 'ok' }] });
assert.equal(newRoute[0].previousStatus, 'ok');
assert.equal(newRoute[1], null);
assert.equal(run('Route new or duplicate reading',
  { ...validated, payload: [{ existing: 1, previous_status: 'ok' }] })[0], null);
// Within a boot the queue sends in order: an unsaved reading older than the newest saved one is a replay.
assert.equal(run('Route new or duplicate reading',
  { ...validated, payload: [{ existing: 0, previous_status: 'ok', max_seq: 9 }] }), null);
assert.match(warnings.pop(), /seq did not increase/);
assert.equal(run('Route new or duplicate reading',
  { ...validated, payload: [{ existing: 0, previous_status: 'ok', max_seq: 6 }] })[1], null);
assert.equal(run('Route new or duplicate reading',
  { ...validated, payload: [{ existing: 1, previous_status: 'ok', max_seq: 9 }] })[0], null);

const ack = run('ACK committed reading', newRoute[0]);
assert.deepEqual(JSON.parse(ack.payload), { boot_id: reading.boot_id, seq: 7 });
assert.throws(() => run('Confirm Save reading prepared',
  { ...newRoute[0], payload: new Error('disk full') }), /SQLite did not confirm/);
const widgets = run('split reading', { reading, payload: [] });
assert.equal(widgets[0].payload, 80.6);
assert.equal(widgets[0].topic, 'Temperature (°F)');
assert.equal(widgets[0].ui_update.units, '°F');
assert.equal(widgets[0].ui_update.segments[4].from, 80);
assert.match(widgets[2].payload, /device dropped 0/);

const celsiusWidgets = run('split reading', { reading, payload: [] },
  {}, { temperatureUnit: 'C' });
assert.equal(celsiusWidgets[0].payload, 27);
assert.equal(celsiusWidgets[0].topic, 'Temperature (°C)');
assert.equal(celsiusWidgets[0].ui_update.units, '°C');
assert.equal(celsiusWidgets[0].ui_update.min, 15.6);
assert.equal(celsiusWidgets[0].ui_update.max, 32.2);
assert.match(celsiusWidgets[1].payload, /limits 20.0-26.7 °C/);

const storedReading = run('Format latest reading for display', {
  payload: [{
    device_id: 'ts-01', seq: 10, ts: reading.ts, temp_c: 22.4, status: 'ok',
    low_c: 20, high_c: 26.6667, buffered: 0, sim: 0, rssi: -50,
    uptime_s: 500, dropped: 0,
  }],
});
assert.equal(storedReading.fromStored, true);
const storedContext = { lastSeq: 11, lost: 4 };
run('split reading', storedReading, {}, { temperatureUnit: 'C' }, storedContext);
assert.deepEqual(storedContext, { lastSeq: 11, lost: 4 });

const unitState = {};
const unitOutputs = run('Apply temperature unit', { payload: 'C' }, {}, unitState);
assert.equal(unitState.temperatureUnit, 'C');
assert.deepEqual(unitOutputs.slice(0, 3).map((msg) => msg.payload), ['C', 'C', 'C']);
assert.equal(unitOutputs[3].payload, null);
assert.equal(unitOutputs[3].ui_update.units, '°C');
assert.equal(unitOutputs[3].ui_update.min, 15.6);
assert.equal(unitOutputs[3].ui_update.max, 32.2);
const cachedUnitState = { lastKnownTempC: 27, latestLimitsC: [20, 26.6667] };
const cachedUnitOutputs = run('Apply temperature unit', { payload: 'C' }, {}, cachedUnitState);
assert.equal(cachedUnitOutputs[3].payload, 27);
assert.equal(cachedUnitOutputs[3].ui_update.segments[4].from, 26.7);
assert.throws(() => run('Apply temperature unit', { payload: 'K' }), /Unsupported temperature unit/);

const chartRows = [{ ts_ms: 1000, temp_c: 0 }, { ts_ms: 2000, temp_c: 22.4 }];
const chartF = run('Format saved chart', { payload: chartRows });
assert.equal(chartF.topic, 'Temperature (°F)');
assert.deepEqual(chartF.payload, [{ ts_ms: 1000, value: 32 }, { ts_ms: 2000, value: 72.3 }]);
const chartC = run('Format saved chart', { payload: chartRows }, {}, { temperatureUnit: 'C' });
assert.equal(chartC.topic, 'Temperature (°C)');
assert.deepEqual(chartC.payload, [{ ts_ms: 1000, value: 0 }, { ts_ms: 2000, value: 22.4 }]);

const event = {
  kind: 'alarm', start_ts: '2026-11-19T00:00:00Z', end_ts: null,
  peak_temp_c: 27, duration_s: 60,
};
assert.equal(
  run('Format event history', { payload: [event] }).payload[0].peak,
  '80.6 °F',
);
assert.equal(
  run('Format event history', { payload: [event] }, {}, { temperatureUnit: 'C' }).payload[0].peak,
  '27.0 °C',
);

const now = Date.now();
const banner = (mqttState, sampleAgeMs, buffered = 0) => run(
  'Format dashboard connection status',
  {
    now,
    payload: [{
      mqtt_state: mqttState,
      last_connected_ts: new Date(now - 60000).toISOString(),
      sample_ts: Number.isFinite(sampleAgeMs)
        ? new Date(now - sampleAgeMs).toISOString() : null,
      received_ts: new Date(now).toISOString(),
      buffered,
    }],
  },
).payload;
assert.equal(banner('online', 30000).level, 'green');
assert.equal(banner('online', 6 * 60000).level, 'yellow');
assert.equal(banner('offline', 6 * 60000).level, 'red');
assert.equal(banner('offline', 30000).level, 'yellow');
assert.equal(banner('online', 6 * 60000, 1).level, 'yellow');
assert.equal(banner('online', NaN).level, 'green');
assert.equal(banner('online', NaN, 1).level, 'yellow');
assert.equal(banner(null, NaN).level, 'yellow');
assert.equal(run('Format dashboard connection status', { now, payload: [] }).payload.level, 'unknown');

const alarmMail = run('Email on live alarm transition', newRoute[0]);
assert.equal(alarmMail[0].length, 1);
assert.match(alarmMail[0][0].topic, /ALARM/);
assert.equal(run('Email on live alarm transition',
  { ...newRoute[0], reading: { ...reading, buffered: true } }), null);
const rangeState = {};
const selected72 = run('Refresh saved history',
  { topic: 'history-range', payload: '72h' }, {}, rangeState);
assert.equal(rangeState.historyRange, '72h');
assert.equal(selected72[0].historyRange, '72h');
assert.ok(Math.abs(Date.parse(selected72[0].params.$since) - (Date.now() - 72 * 3600000)) < 1000);
assert.equal(run('Refresh saved history', { payload: [] }, {}, rangeState)[0].historyRange, '72h');
assert.equal(run('Refresh saved history',
  { topic: 'history-range', payload: 'all' }, {}, rangeState)[0].params.$since, null);
assert.equal(run('Refresh saved history',
  { topic: 'history-range', payload: 'invalid' }, {}, rangeState), null);
const historyQuery = byName('Read selected temperature history').sql;
assert.match(historyQuery, /\$since IS NULL/);
assert.match(historyQuery, /temp_c/);
assert.doesNotMatch(historyQuery, /temp_f/);
assert.equal(byName('Temperature chart').removeOlder, 0);
assert.equal(run('Send only if recipient configured', { payload: 'test' }), null);
assert.equal(run('Send only if recipient configured', { payload: 'test' },
  { ALERT_RECIPIENTS: 'caregiver@example.com' }).to, 'caregiver@example.com');

console.log('Flow functions, unit conversions, banner states, ACK and alert paths passed');

const dashboardSettings = {temperatureUnit: 'C', historyRange: '72h'};
const init = run('Route dashboard v2 requests', {topic: 'dashboard-init'}, {}, dashboardSettings);
assert.equal(init[4].payload, 'C');
assert.equal(init[5].payload, '72h');
assert.equal(run('Route dashboard v2 requests', {topic: 'history-range', payload: '7d'})[0].payload, '7d');
assert.equal(run('Route dashboard v2 requests', {topic: 'temperature-unit', payload: 'F'})[3].payload, 'F');
assert.equal(run('Dashboard v2 live reading', {reading}).payload.low_c, 20);
assert.equal(run('Dashboard v2 chart points', {payload: [{ts_ms: 1, temp_c: 20}]}).payload[0].temp_c, 20);
assert.ok(byName('TemperaSure dashboard v2').format.includes("temperasure-language"));
assert.equal(run('Dashboard v2 stored reading', {payload: [{status: 'fault', temp_c: 22}]}).payload.temp_c, null);

const script = fs.readFileSync('nodered/dashboard/temperasure.html', 'utf8')
  .match(/<script>([\s\S]*?)<\/script>/)[1].replace('export default', 'module.exports =');
const componentModule = {exports: {}};
new Function('module', script)(componentModule);
const component = componentModule.exports;
const view = {...component.data(), ...component.methods, now: Date.parse('2026-11-29T12:00:00Z')};
assert.equal(component.computed.connectionLevel.call(view), 'pending');
view.connection = {mqtt_state: 'offline'};
assert.equal(component.computed.connectionLevel.call(view), 'disconnected');
view.connection = {mqtt_state: 'online', sample_ts: '2026-11-29T11:50:00Z'};
assert.equal(component.computed.connectionLevel.call(view), 'stale');
view.connection.sample_ts = '2026-11-29T11:59:00Z';
assert.equal(component.computed.connectionLevel.call(view), 'fresh');
assert.equal(component.computed.within.call(view), '—');
view.stats = {samples: 4, within_count: 3};
assert.equal(component.computed.within.call(view), '75%');
view.range = '24h';
view.baseDomain = component.computed.baseDomain.call(view);
view.zoomScale = 1;
assert.equal(component.computed.chartDomain.call(view)[0], view.now - 86400000);
view.history = [{ts_ms: view.now - 3060000}, {ts_ms: view.now}];
view.baseDomain = component.computed.baseDomain.call(view);
const zoomed = component.computed.chartDomain.call(view);
assert.ok(zoomed[1] - zoomed[0] < 3600000);
assert.ok(zoomed[0] < view.history[0].ts_ms && zoomed[1] > view.now);
view.chartDomain = zoomed;
view.zoom(1);
assert.equal(view.zoomLevel, 1);
assert.equal(view.pan, 0.5);
view.zoomScale = 2;
assert.equal(component.computed.chartDomain.call(view)[1] - component.computed.chartDomain.call(view)[0],
  (zoomed[1] - zoomed[0]) / 2);
view.baseDomain = [0, 100];
view.chartDomain = [0, 100];
view.zoomLevel = 0;
view.zoomScale = 1;
const clickAtQuarter = {button: 0, clientX: 286.5,
  currentTarget: {getBoundingClientRect: () => ({left: 0, width: 1000})}};
view.zoomAtPointer(1, clickAtQuarter);
assert.equal(view.zoomLevel, 1);
assert.ok(Math.abs(view.pan - 0.25) < 1e-10);
view.zoomScale = 2;
view.chartDomain = component.computed.chartDomain.call(view);
assert.ok(Math.abs(view.chartDomain[0] - 12.5) < 1e-10);
assert.ok(Math.abs(view.chartDomain[1] - 62.5) < 1e-10);
view.zoomAtPointer(-1, clickAtQuarter);
assert.equal(view.zoomLevel, 0);
assert.equal(view.pan, 0.5);
component.watch.msg.handler.call(view, {topic: 'history-range', payload: '7d'});
assert.equal(view.zoomLevel, 0);
assert.equal(view.pan, 0.5);
assert.equal(view.range, '7d');
view.history = [{ts_ms: 1, temp_c: 20, segment: 0}, {ts_ms: 2, temp_c: 21, segment: 0},
  {ts_ms: 60003, temp_c: 22, segment: 1}];
view.chartDomain = [1, 60003];
view.y = (v) => v;
assert.equal(component.computed.paths.call(view).length, 2);
assert.equal(component.computed.isolatedPoints.call(view).length, 1);
view.chartDomain = [1, 2];
assert.equal(component.computed.paths.call(view).length, 1);
assert.equal(view.duration({duration_s: 21}), '21 s');
assert.equal(view.duration({duration_s: 8863 * 60}), '6 d 3 h');
