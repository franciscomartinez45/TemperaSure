const assert = require('node:assert/strict');
const fs = require('node:fs');

const flow = JSON.parse(fs.readFileSync('nodered/flows.json', 'utf8'));
const byName = (name) => flow.find((node) => node.name === name);
const run = (name, msg, envValues = {}) => {
  const node = byName(name);
  const execute = new Function('msg', 'node', 'env', 'context', node.func);
  return execute(msg, { error: (error) => { throw new Error(error); } },
    { get: (key) => envValues[key] },
    { get: () => undefined, set: () => {} });
};

for (const node of flow.filter((item) => item.type === 'function')) {
  new Function('msg', 'node', 'env', 'context', node.func);
}

const reading = {
  device_id: 'ts-01', boot_id: 'AAAABBBBCCCCDDDD', seq: 7,
  ts: '2026-11-19T00:00:00Z', temp_c: 27, status: 'alarm',
  limits_c: [20, 26.6667], buffered: false, sim: false,
  rssi: -55, uptime_s: 300, dropped: 0,
};
const validated = run('Validate telemetry', { payload: reading });
assert.equal(validated.params.$seq, 7);
const newRoute = run('Route new or duplicate reading',
  { ...validated, payload: [{ existing: 0, previous_status: 'ok' }] });
assert.equal(newRoute[0].previousStatus, 'ok');
assert.equal(newRoute[1], null);
assert.equal(run('Route new or duplicate reading',
  { ...validated, payload: [{ existing: 1, previous_status: 'ok' }] })[0], null);

const ack = run('ACK committed reading', newRoute[0]);
assert.deepEqual(JSON.parse(ack.payload), { boot_id: reading.boot_id, seq: 7 });
assert.throws(() => run('Confirm Save reading prepared',
  { ...newRoute[0], payload: new Error('disk full') }), /SQLite did not confirm/);
const widgets = run('split reading', { reading, payload: [] });
assert.equal(widgets[0].payload, 80.6);
assert.equal(widgets[0].ui_update.segments[4].from, 80);
assert.match(widgets[2].payload, /device dropped 0/);

const alarmMail = run('Email on live alarm transition', newRoute[0]);
assert.equal(alarmMail[0].length, 1);
assert.match(alarmMail[0][0].topic, /ALARM/);
assert.equal(run('Email on live alarm transition',
  { ...newRoute[0], reading: { ...reading, buffered: true } }), null);
assert.deepEqual(run('Refresh saved history', { params: { $seq: 7 } }),
  [{ params: {} }, { params: {} }]);
assert.equal(run('Send only if recipient configured', { payload: 'test' }), null);
assert.equal(run('Send only if recipient configured', { payload: 'test' },
  { ALERT_RECIPIENTS: 'caregiver@example.com' }).to, 'caregiver@example.com');

console.log('Flow functions and ACK/alert paths passed');
