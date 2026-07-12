import { test, describe } from 'node:test';
import assert from 'node:assert/strict';
import { toGatePayload, parseLine, hexToDecimal } from './parse-frame.js';

describe('hexToDecimal', () => {
  test('converts short hex', () => {
    assert.equal(hexToDecimal('FF'), '255');
    assert.equal(hexToDecimal('10'), '16');
  });
  test('converts a full 96-bit EPC without precision loss', () => {
    assert.equal(
      hexToDecimal('E2801105200065A1B2C3D4E5'),
      BigInt('0xE2801105200065A1B2C3D4E5').toString(),
    );
  });
});

describe('toGatePayload', () => {
  test('publishes epc as DECIMAL + keeps raw hex in epc_hex', () => {
    const result = toGatePayload({ epc: 'E2801105200065A1B2C3D4E5', rssi: -52 }, 'gate-P');
    assert.equal(result.gate_id, 'gate-P');
    assert.equal(result.epc, BigInt('0xE2801105200065A1B2C3D4E5').toString());
    assert.match(result.epc, /^\d+$/); // decimal only
    assert.equal(result.epc_hex, 'E2801105200065A1B2C3D4E5');
    assert.equal(result.rssi, -52);
    assert.ok(result.read_at, 'read_at must be present');
    assert.equal(typeof result.read_at, 'string');
    assert.ok(!isNaN(Date.parse(result.read_at)), 'read_at must be valid ISO date');
  });

  test('handles missing rssi (optional field)', () => {
    const result = toGatePayload({ epc: 'E2801105200065A1B2C3D4E5' }, 'gate-Q');
    assert.equal(result.gate_id, 'gate-Q');
    assert.equal(result.epc, BigInt('0xE2801105200065A1B2C3D4E5').toString());
    assert.equal(result.epc_hex, 'E2801105200065A1B2C3D4E5');
    assert.equal(result.rssi, undefined);
    assert.ok(result.read_at);
  });
});

describe('parseLine', () => {
  test('parses a bare EPC line', () => {
    const result = parseLine('E2801105200065A1B2C3D4E5');
    assert.deepEqual(result, { epc: 'E2801105200065A1B2C3D4E5' });
  });

  test('parses EPC,RSSI (comma-separated)', () => {
    const result = parseLine('E2801105200065A1B2C3D4E5,-52');
    assert.deepEqual(result, { epc: 'E2801105200065A1B2C3D4E5', rssi: -52 });
  });

  test('parses EPC RSSI (whitespace-separated)', () => {
    const result = parseLine('E2801105200065A1B2C3D4E5 -52');
    assert.deepEqual(result, { epc: 'E2801105200065A1B2C3D4E5', rssi: -52 });
  });

  test('returns null for a line with no EPC-shaped token', () => {
    assert.equal(parseLine('GPIO status ok'), null);
  });

  test('returns null for an empty line', () => {
    assert.equal(parseLine(''), null);
  });
});
