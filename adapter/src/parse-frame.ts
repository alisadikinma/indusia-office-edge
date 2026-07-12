/**
 * Reader-adapter frame utilities (IND-44 edge buffering).
 * toGatePayload builds the MQTT envelope matching the gate contract:
 * irn/gate/<gate_id> {gate_id, epc, epc_hex, rssi?, read_at} — see
 * apps/api/src/gate/gate-mqtt.service.ts.
 *
 * The reader emits the tag id as HEX, but master-data (vehicle_rfid_tag /
 * rfid_tag_map `rfid_tag`) registers tags in DECIMAL. So the published `epc`
 * is the decimal value (what the backend matches on); `epc_hex` keeps the raw
 * hex for traceability/debugging.
 *
 * parseLine decodes one line of the UHF reader's plain-text TCP output into
 * {epc, rssi} where epc is the raw hex.
 */

export interface ParsedRead {
  epc: string; // raw hex from the reader
  rssi?: number;
}

export interface GatePayload {
  gate_id: string;
  epc: string; // DECIMAL — matches master-data rfid_tag
  epc_hex: string; // raw hex from the reader (traceability)
  rssi?: number;
  read_at: string;
}

// Whole-value hex → decimal. BigInt handles a full 96-bit UHF EPC (24 hex
// chars) without precision loss.
// ponytail: assumes the master-data decimal = the WHOLE tag hex value. If the
// registry uses a segment (e.g. last 4 bytes) or byte-reversed order, adjust
// here — verifiable against one real tag + its printed decimal.
export function hexToDecimal(hex: string): string {
  return BigInt('0x' + hex).toString();
}

export function toGatePayload(read: ParsedRead, gateId: string): GatePayload {
  return {
    gate_id: gateId,
    epc: hexToDecimal(read.epc),
    epc_hex: read.epc,
    rssi: read.rssi,
    read_at: new Date().toISOString(),
  };
}

const EPC_RE = /^[0-9A-Fa-f]{16,}$/;

// ponytail: format assumed = 1-EPC-per-line, optionally `EPC,RSSI` or `EPC RSSI`
// (comma or whitespace separated). Tune against a real reader capture — index.ts
// logs raw bytes from the socket for that.
export function parseLine(line: string): ParsedRead | null {
  const tokens = line.trim().split(/[,\s]+/).filter(Boolean);

  const epc = tokens.find((tok) => EPC_RE.test(tok));
  if (!epc) return null;

  const read: ParsedRead = { epc };
  const rssiTok = tokens.find((tok) => tok !== epc && Number.isFinite(Number(tok)) && tok !== '');
  if (rssiTok !== undefined) {
    read.rssi = Number(rssiTok);
  }
  return read;
}
