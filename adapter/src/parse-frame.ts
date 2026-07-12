/**
 * Reader-adapter frame utilities (IND-44 edge buffering).
 * toGatePayload builds the MQTT envelope matching the gate contract:
 * irn/gate/<gate_id> {gate_id, epc, rssi?, read_at} — see apps/api/src/gate/gate-mqtt.service.ts.
 *
 * parseLine decodes one line of the UHF reader's plain-text TCP output into
 * {epc, rssi}.
 */

export interface ParsedRead {
  epc: string;
  rssi?: number;
}

export interface GatePayload {
  gate_id: string;
  epc: string;
  rssi?: number;
  read_at: string;
}

export function toGatePayload(read: ParsedRead, gateId: string): GatePayload {
  return {
    gate_id: gateId,
    epc: read.epc,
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
