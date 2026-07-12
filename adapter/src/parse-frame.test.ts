import { test, describe } from 'node:test';
import assert from 'node:assert/strict';
import { toGatePayload } from './parse-frame.js';

describe('toGatePayload', () => {
  test('produces correct gate MQTT envelope', () => {
    const result = toGatePayload({ epc: 'E2801105200065A1B2C3D4E5', rssi: -52 }, 'gate-P');
    assert.equal(result.gate_id, 'gate-P');
    assert.equal(result.epc, 'E2801105200065A1B2C3D4E5');
    assert.equal(result.rssi, -52);
    assert.ok(result.read_at, 'read_at must be present');
    // read_at must be a valid ISO 8601 string
    assert.equal(typeof result.read_at, 'string');
    assert.ok(!isNaN(Date.parse(result.read_at)), 'read_at must be valid ISO date');
  });

  test('handles missing rssi (optional field)', () => {
    const result = toGatePayload({ epc: 'E2801105200065A1B2C3D4E5' }, 'gate-Q');
    assert.equal(result.gate_id, 'gate-Q');
    assert.equal(result.epc, 'E2801105200065A1B2C3D4E5');
    assert.equal(result.rssi, undefined);
    assert.ok(result.read_at);
  });
});
