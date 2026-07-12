/**
 * Reader-adapter frame utilities (IND-44 edge buffering).
 * toGatePayload builds the MQTT envelope matching the gate contract:
 * irn/gate/<gate_id> {gate_id, epc, rssi?, read_at} — see apps/api/src/gate/gate-mqtt.service.ts.
 *
 * parseFrame (Phase C2 — ⛔ BLOCKED on reader protocol doc) will decode the
 * UHF reader's raw TCP frame into {epc, rssi}. Until the seller provides the
 * protocol spec, parseFrame is NOT implemented — do NOT invent the frame format.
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

// ⛔ BLOCKED — Phase C2: implement parseFrame once the reader protocol doc is obtained.
// Do NOT invent the frame format. The UHF reader uses a vendor-specific binary
// protocol over TCP (commonly 0xA0-framed). See plan §"Reader protocol/SDK doc".
// export function parseFrame(buf: Buffer): ParsedRead | null { ... }
