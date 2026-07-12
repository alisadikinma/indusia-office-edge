import * as net from 'net';
import * as mqtt from 'mqtt';
import { toGatePayload, type ParsedRead } from './parse-frame.js';

// ── config from env ──
const READER_HOST = process.env.READER_HOST ?? '192.168.1.50';
const READER_PORT = parseInt(process.env.READER_PORT ?? '6000', 10);
const GATE_ID = process.env.GATE_ID ?? 'gate-P';
const BROKER_HOST = process.env.BROKER_HOST ?? 'mosquitto';
const BROKER_PORT = parseInt(process.env.BROKER_PORT ?? '1883', 10);
const BROKER_USER = process.env.BROKER_USER ?? 'gate';
const BROKER_PASS = process.env.BROKER_PASS ?? '';

// ponytail: fixed 2s reconnect interval; upgrade to exponential backoff if the reader flaps.
const RECONNECT_INTERVAL_MS = 2000;

const mqttClient = mqtt.connect(`mqtt://${BROKER_HOST}:${BROKER_PORT}`, {
  username: BROKER_USER,
  password: BROKER_PASS,
  reconnectPeriod: 2000,
});

function connectReader(): void {
  const socket = new net.Socket();
  socket.connect(READER_PORT, READER_HOST, () => {
    console.log(`[reader-adapter] connected to ${READER_HOST}:${READER_PORT}`);
  });

  socket.on('data', (data: Buffer) => {
    // ⛔ BLOCKED — Phase C2: parseFrame() not implemented yet (no protocol doc).
    // When parseFrame exists, each frame in `data` → toGatePayload → publish.
    // Until then, log raw data length so the technician can capture a sample frame.
    console.log(`[reader-adapter] received ${data.length} bytes from reader (parser pending Phase C2)`);
  });

  socket.on('error', (err: Error) => {
    console.error(`[reader-adapter] socket error: ${err.message}`);
  });

  socket.on('close', () => {
    console.log(`[reader-adapter] socket closed, reconnecting in ${RECONNECT_INTERVAL_MS}ms`);
    // ponytail: fixed-interval reconnect; exponential backoff if reader flaps.
    setTimeout(connectReader, RECONNECT_INTERVAL_MS);
  });
}

// Exported for testing — publish a parsed read to the local broker.
export function publishRead(read: ParsedRead): void {
  const payload = toGatePayload(read, GATE_ID);
  const topic = `irn/gate/${GATE_ID}`;
  mqttClient.publish(topic, JSON.stringify(payload), { qos: 1 });
  console.log(`[reader-adapter] published to ${topic}: epc=${read.epc}`);
}

mqttClient.on('connect', () => {
  console.log(`[reader-adapter] connected to local broker ${BROKER_HOST}:${BROKER_PORT}`);
});

mqttClient.on('error', (err: Error) => {
  console.error(`[reader-adapter] broker error: ${err.message}`);
});

connectReader();
