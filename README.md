# Office-Edge MQTT Stack — Technician Runbook

Store-and-forward MQTT bridge for yard telemetry (RFID gate reads + ESP32 fuel
station). Devices publish to the **office PC** local broker over LAN; the broker
disk-queues and bridges to the VPS over TLS 8883. When the site internet link
drops, readings buffer on disk and drain in order when the link returns.

> Indusia IoT edge stack. Deployed per-site (first deployment: IRN Cargo, Batam).
> The backend that consumes this telemetry lives in the `indusia-ai-logistics`
> repo — cross-repo references below point there.

```
Yard gate (POS Satpam): RFID reader + ESP32 fuel station
        │  locoM2 airMAX PtP (dedicated LAN-side link)
        ▼
Office PC (this stack): mosquitto + reader-adapter
        │  internet (site link, flaky) ← the weak link
        ▼
VPS: mosquitto 8883 TLS → NestJS backend → Postgres
```

## Data contract (fixed — do not change topic/payload)

- **RFID gate:** reader emits plain-text lines over TCP → `reader-adapter` parses →
  publishes `irn/gate/<gate_id>` QoS1, payload `{gate_id, epc, rssi?, read_at}`.
- **Fuel:** ESP32 station publishes `irn/fuel/<sensor_id>` directly (no adapter).
- **Bridge:** `topic irn/# out 1` — everything under `irn/#` forwards to the VPS.
- Backend consumer: `apps/api/src/gate/gate-mqtt.service.ts` (in `indusia-ai-logistics`)
  subscribes `irn/gate/+`, `irn/fuel/+` → writes `GateEvent` / `FuelReading`.

## Prerequisites (confirm before starting)

1. **Office PC** — always-on, static LAN IP (e.g. `192.168.1.10`), Docker +
   Docker Compose installed.
2. **VPS bridge endpoint** — TLS 8883 listener + `bridge-office` user already set
   up on the VPS mosquitto. See `infra/mosquitto/README-tls.md` (in the
   `indusia-ai-logistics` repo) for cert generation + user creation.
3. **Office IP is static?** — confirm with ISP. If dynamic, drop the VPS firewall
   allowlist on 8883 (rely on TLS + strong password) or use a WireGuard tunnel.
   Deploy-time decision.
4. **RFID reader in text mode** — set the UHF reader to emit tag reads as **plain
   text over its TCP socket** (one read per line; EPC hex, optionally `EPC,RSSI`).
   The adapter parses text lines; if your reader's line format differs, confirm it
   against `docker compose logs reader-adapter` and tune `adapter/src/parse-frame.ts`
   `parseLine()` + its test.

## Provisioning (one-time setup)

### 1. Clone the repo on the office PC

```bash
git clone https://github.com/alisadikinma/indusia-office-edge.git
cd indusia-office-edge
```

> After provisioning, the repo can be deleted — the Docker containers persist
> with `restart: unless-stopped`. No dev tooling or git is needed at runtime.

### 2. Generate the office-local mosquitto passwd

Create a passwd file with users for the devices that publish to the office broker:

```bash
cd mosquitto

# Create the file with the first user (gate — for the reader-adapter):
docker run --rm -v "$(pwd)":/mosquitto/config eclipse-mosquitto:2 \
  mosquitto_passwd -c -b /mosquitto/config/passwd gate <gate-password>

# Add the station user (for ESP32 fuel stations):
docker run --rm -v "$(pwd)":/mosquitto/config eclipse-mosquitto:2 \
  mosquitto_passwd -b /mosquitto/config/passwd station <station-password>

cd ..
```

The two users are already scoped by `mosquitto/acl`: `gate` may write only
`irn/gate/#`, `station` only `irn/fuel/#` + `irn/station/#`.

### 3. Copy the VPS CA cert

The bridge needs the VPS CA certificate to verify the TLS connection. Copy it
from the VPS (where it was generated per `infra/mosquitto/README-tls.md` in the
`indusia-ai-logistics` repo):

```bash
scp <vps-user>@<vps-host>:/path/to/infra/mosquitto/certs/ca.crt certs/ca.crt
chmod 644 certs/ca.crt
```

### 4. Fill in the bridge config

Edit `mosquitto/mosquitto.conf` — replace the two placeholder values:

```bash
sed -i 's/<VPS_HOST>/api-irn.indusia.ai/g' mosquitto/mosquitto.conf
sed -i 's/<BRIDGE_PASSWORD>/the-real-bridge-password/g' mosquitto/mosquitto.conf
```

The bridge password is the one set for the `bridge-office` user on the VPS.

### 5. Fill in .env

```bash
cp .env.example .env
# Edit .env:
#   VPS_HOST=api-irn.indusia.ai
#   BRIDGE_PASSWORD=the-real-bridge-password
#   READER_HOST=<reader static LAN IP, e.g. 192.168.1.50>
#   READER_PORT=<reader TCP port, e.g. 6000>
#   GATE_ID=gate-P
#   BROKER_USER=gate
#   BROKER_PASS=<gate-password from step 2>
```

### 6. Start the stack

```bash
docker compose up -d
docker compose ps
# Expected: mosquitto (running), reader-adapter (running)
```

Check the bridge is connected to the VPS:

```bash
docker compose logs mosquitto | grep "bridge"
# Expected: "Connection irn-vps" state UP
```

### 7. Test tag → VPS (online)

```bash
# On the office PC — publish to the local broker:
mosquitto_pub -h localhost -p 1883 -u gate -P <gate-password> \
  -t irn/gate/test -m '{"gate_id":"test","epc":"E280TEST","read_at":"2026-07-11T08:00:00Z"}'

# On the VPS — subscribe and verify it arrives:
mosquitto_sub -h localhost -p 1883 -u api -P devpass_api -t irn/gate/+
# Expected: the test message appears within ~1s
```

### 8. Outage test — store-and-forward

```bash
# Block the office→VPS connection (simulate internet drop):
#   Option A: iptables/ufw rule to block 8883 outbound
#   Option B: pull the WAN cable physically

# Publish 5 messages to the local broker:
for i in 1 2 3 4 5; do
  mosquitto_pub -h localhost -p 1883 -u gate -P <gate-password> \
    -t irn/gate/test -m "{\"gate_id\":\"test\",\"epc\":\"E280TEST$i\",\"read_at\":\"2026-07-11T08:0${i}:00Z\"}"
done

# Verify the bridge is down (buffering):
docker compose exec mosquitto mosquitto_sub -t '$SYS/broker/connection/irn-vps/state' -C 1
# Expected: 0 (bridge down)

# Restore the connection (remove firewall rule / reconnect cable).
# Wait ~5s, then verify on the VPS that all 5 messages drained in order:
mosquitto_sub -h localhost -p 1883 -u api -P devpass_api -t irn/gate/+ -C 5
# Expected: E280TEST1, E280TEST2, ..., E280TEST5 in order

# Buffer survives a broker restart (messages persisted to disk):
docker compose restart mosquitto
```

### 9. Set reader + ESP32

- **UHF RFID reader**: static LAN IP (e.g. `192.168.1.50`) + TCP port (commonly
  `6000` or `100`) → `.env` `READER_HOST`/`READER_PORT`. Set the reader to **text
  output** mode. Connects to the office PC over the locoM2 L2 bridge (same subnet).

- **ESP32 fuel station**: flash with `MQTT_HOST` = office PC LAN IP (`192.168.1.10`)
  + `MQTT_USER`/`MQTT_PASSWORD_F` = `station` user. See
  `infra/firmware/ble-station/README.md` (in `indusia-ai-logistics`). Reflash is
  hardware-gated.

### 10. Cleanup

After verifying the test tag reaches the VPS, the repo can be removed from the
office PC — the Docker containers keep running:

```bash
cd ..
rm -rf indusia-office-edge
# Containers persist via restart: unless-stopped and survive reboots.
```

> To manage the containers later, keep a copy of `docker-compose.yml` +
> `mosquitto/` + `certs/` somewhere, or just re-clone.

## Monitoring

The bridge publishes its state to `$SYS/broker/connection/irn-vps/state`:
`1` = connected to VPS, `0` = down (buffering).

```bash
docker compose exec mosquitto mosquitto_sub -t '$SYS/broker/connection/irn-vps/state' -C 1
```

If the bridge is down for an extended period, the disk queue grows (up to
`max_queued_messages 100000`). Monitor disk space on the office PC.

> Future: surface "bridge down / buffer growing" as an alert via the backend's
> station-mati alert plumbing (not built yet).

## Troubleshooting

| Symptom | Check |
|---|---|
| Bridge not connecting | `docker compose logs mosquitto` — TLS errors, wrong password, wrong VPS host |
| Messages not reaching VPS | Bridge state (`$SYS`), VPS firewall (8883 open to office IP?), VPS mosquitto logs |
| Reader-adapter not publishing | Reader powered + in **text** mode? `READER_HOST`/`PORT` correct? `docker compose logs reader-adapter` — raw lines arriving but nothing published ⇒ line format ≠ `parseLine()` assumption; tune `adapter/src/parse-frame.ts` + test |
| Buffer not draining after reconnect | `cleansession false` in conf? `max_queued_messages` not exceeded? Disk space? |
| ESP32 not reaching office broker | `MQTT_HOST` = office LAN IP? `MQTT_USER`/`PASSWORD` = station creds? Office broker `1883` reachable from LAN? |

## Architecture reference

References below live in the `indusia-ai-logistics` repo:
- VPS TLS setup: `infra/mosquitto/README-tls.md`
- Firmware config: `infra/firmware/ble-station/README.md`
- Gate MQTT contract: `apps/api/src/gate/gate-mqtt.service.ts`
- Hardware checklist: `docs/plans/ind44-hardware-checklist.md`
- Design + plan: `docs/plans/2026-07-12-office-edge-mqtt-repo-extraction.md`
```
