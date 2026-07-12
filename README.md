# Office-Edge MQTT Stack — Technician Runbook

Store-and-forward MQTT edge for yard telemetry (RFID gate + GLTV7B fuel). Devices
publish to the **office PC** local broker over LAN; the broker disk-queues and
bridges to the VPS over TLS 8883. When the site internet drops, readings buffer on
disk and drain **in order** when the link returns — no data lost.

![Topologi data — RFID & fuel, store-and-forward](docs/topology.png)

> Indusia IoT edge stack. Deployed per-site (first deployment: IRN Cargo, Batam).
> The backend that consumes this telemetry lives in the `indusia-ai-logistics` repo.

**Proven end-to-end (2026-07-12):** both paths carry across the internet to the live VPS —
- RFID gate: reader → adapter → office broker → **TLS 8883 bridge** → VPS → `GateEvent`
- GLTV7B fuel: ESP32 → office broker → **same bridge** → VPS → `FuelReading`

---

## 0. Data contract (fixed — do not change)

| Source | Topic | Payload | Notes |
|---|---|---|---|
| RFID gate | `irn/gate/<gate_id>` | `{gate_id, epc, epc_hex, rssi?, read_at}` | **`epc` is DECIMAL** (see §5) |
| Fuel (ESP32) | `irn/fuel/<sensor_id>` | fuel reading JSON | ESP32 publishes directly |
| Bridge | `irn/# out 1` | — | forwards everything under `irn/#` to VPS, QoS1 |

Backend consumer (`indusia-ai-logistics`): `apps/api/src/gate/gate-mqtt.service.ts`
subscribes `irn/gate/+`, `irn/fuel/+`. It matches `epc` against the master-data
`rfid_tag` column — which is **decimal**, hence the reader's hex is converted (§5).

---

## 1. Get these from the VPS/backend admin BEFORE you start

1. **`ca.crt`** — the VPS broker's CA certificate (pins the TLS bridge). Copy it into `certs/ca.crt`.
2. **`bridge-office` password** — the MQTT user the office bridge logs in with.
3. **VPS host** — `api-irn.indusia.ai` (the bridge connects to `api-irn.indusia.ai:8883`).

> These already exist on the VPS: TLS 8883 listener, `bridge-office` user, and the
> server cert (SAN = `api-irn.indusia.ai` + the VPS IP). You only need the three
> items above.

## Prerequisites on the office PC

- Always-on PC, **static LAN IP** (e.g. `192.168.1.10`), Docker + Docker Compose.
- The RFID reader set to **plain-text output over its TCP socket** (§5).
- ESP32 fuel station flashed to point at this PC's LAN IP (see the firmware repo).

---

## 2. Install (one-time)

### 2.1 Clone

```bash
git clone https://github.com/alisadikinma/indusia-office-edge.git
cd indusia-office-edge
```

### 2.2 Create the local broker passwd (device users)

```bash
cd mosquitto
# gate — used by the reader-adapter:
docker run --rm -v "$(pwd)":/mosquitto/config eclipse-mosquitto:2 \
  mosquitto_passwd -c -b /mosquitto/config/passwd gate '<gate-password>'
# station — used by the ESP32 fuel stations:
docker run --rm -v "$(pwd)":/mosquitto/config eclipse-mosquitto:2 \
  mosquitto_passwd -b /mosquitto/config/passwd station '<station-password>'
cd ..
```

The two users are scoped by `mosquitto/acl`: `gate` may write only `irn/gate/#`,
`station` only `irn/fuel/#` + `irn/station/#`.

### 2.3 Install the VPS CA cert

```bash
# paste/copy the ca.crt you got from the admin:
cp /path/to/ca.crt certs/ca.crt
```

### 2.4 ⚠️ Fix config-file ownership — REQUIRED (mosquitto 2.1+)

**mosquitto 2.1 refuses to start if its config files are world-readable or not owned
by the `mosquitto` user (uid 1883).** The tell-tale failure is a crash loop with
`Error: Unable to open acl_file`. Fix it up-front:

```bash
sudo chown 1883:1883 mosquitto/passwd mosquitto/acl mosquitto/mosquitto.conf \
                     certs/ca.crt certs/server.crt certs/server.key 2>/dev/null
sudo chmod 0600 mosquitto/passwd mosquitto/acl
sudo chmod 0644 mosquitto/mosquitto.conf certs/ca.crt 2>/dev/null
# (certs/server.* only exist on the VPS side; ignore if absent here.)
```

### 2.5 Point the bridge at the VPS

Edit `mosquitto/mosquitto.conf` — replace the two placeholders:

```bash
sed -i 's/<VPS_HOST>/api-irn.indusia.ai/g' mosquitto/mosquitto.conf
sed -i 's|<BRIDGE_PASSWORD>|<the-bridge-office-password>|g' mosquitto/mosquitto.conf
```

### 2.6 Fill `.env` (reader-adapter settings)

```bash
cp .env.example .env
# READER_HOST=<reader static LAN IP, e.g. 192.168.1.50>
# READER_PORT=<reader TCP port, e.g. 6000>
# GATE_ID=gate-P
# BROKER_USER=gate
# BROKER_PASS=<gate-password from 2.2>
```

### 2.7 Start

```bash
docker compose up -d
docker compose ps        # mosquitto + reader-adapter both Up
```

---

## 3. Verify the bridge (proven procedure)

**TLS reachability + cert (from the office PC):**

```bash
echo | openssl s_client -connect api-irn.indusia.ai:8883 \
  -servername api-irn.indusia.ai -CAfile certs/ca.crt 2>/dev/null \
  | grep -E "subject=|Verify return code"
# Expect: subject=CN=api-irn.indusia.ai   and   Verify return code: 0 (ok)
```

**Bridge up + data flowing (ask the VPS admin to run, or on the VPS):**

```bash
# On the VPS — subscribe on the internal broker:
mosquitto_sub -h mosquitto -p 1883 -u api -P <api-pass> -t 'irn/#' -v
# A tag read at the yard should appear within ~1s, e.g.:
# irn/gate/gate-P {"gate_id":"gate-P","epc":"70098...","epc_hex":"E2801105...","rssi":-54,"read_at":"..."}
```

**Outage / store-and-forward drill:** block the office→VPS link (firewall 8883 out or
pull WAN), publish a few reads, confirm they queue on disk, restore the link, and
confirm all drain **in order** on the VPS.

---

## 4. RFID reader (text-mode) + hex→decimal

The reader outputs each tag read as a **plain-text line over its TCP socket** (one read
per line; EPC as hex, optionally `EPC,RSSI` or `EPC RSSI`). The adapter connects to
`READER_HOST:READER_PORT`, parses each line, and publishes to `irn/gate/<GATE_ID>`.

**Hex → decimal:** the reader emits the tag id in **hex**, but master-data registers
tags in **decimal** (`rfid_tag`). So the adapter publishes:
- `epc` = the **decimal** value of the hex (BigInt, no precision loss on 96-bit EPCs) — this is what the backend matches on;
- `epc_hex` = the raw hex, for traceability.

> **Tune point (`adapter/src/parse-frame.ts` → `hexToDecimal`):** the default converts
> the **whole** hex value. If your master-data decimal is a **segment** (e.g. last 4
> bytes) or **byte-reversed**, adjust that one function and its test against a real tag
> (compare the reader's hex with the decimal number printed on the physical tag).

If reads don't appear, check `docker compose logs reader-adapter` — raw lines arriving
but nothing published means the line format ≠ `parseLine`'s assumption; tune it + its
test.

## ESP32 fuel station

Flash with `MQTT_HOST` = this PC's LAN IP, `MQTT_USER`/`MQTT_PASSWORD_F` = the `station`
user. It reads the GLTV7B over BLE and publishes `irn/fuel/<sensor_id>` — carried to the
VPS by the same bridge. See `infra/firmware/ble-station/` in the `indusia-ai-logistics` repo.

---

## 5. Monitoring

Bridge state → `$SYS/broker/connection/irn-vps/state` (`1` up / `0` buffering):

```bash
docker compose exec mosquitto mosquitto_sub -t '$SYS/broker/connection/irn-vps/state' -C 1
```

If the bridge stays down, the disk queue grows (up to `max_queued_messages 100000`).
Watch disk space on the office PC.

---

## 6. Troubleshooting (real failure modes)

| Symptom (log) | Cause | Fix |
|---|---|---|
| `Error: Unable to open acl_file` — mosquitto crash-loops | config files world-readable / not owned by uid 1883 (mosquitto 2.1+) | §2.4 chown 1883 + chmod 0600 |
| `Error creating bridge: Name does not resolve` | `<VPS_HOST>` placeholder not filled | §2.5 sed the real host |
| `Client ... disconnected: not authorised` | wrong `BROKER_USER`/`BROKER_PASS`, or user not in passwd | check `.env` vs `mosquitto/passwd` |
| Bridge won't connect / TLS error | wrong/old `ca.crt`, or host ≠ cert SAN, or firewall 8883 | verify with the `openssl s_client` in §3 |
| Reader-adapter: raw bytes but nothing published | line format ≠ `parseLine` | tune `adapter/src/parse-frame.ts` + test |
| Bridge down but reads not lost | expected — buffering | drains in order on reconnect |

---

## Architecture reference (in `indusia-ai-logistics`)

- VPS TLS setup: `infra/mosquitto/README-tls.md`
- Firmware: `infra/firmware/ble-station/README.md`
- Gate contract + matching: `apps/api/src/gate/gate.service.ts`, `gate-mqtt.service.ts`
- Design + plan: `docs/plans/2026-07-12-office-edge-mqtt-repo-extraction.md`
