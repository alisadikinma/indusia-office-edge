# IRN Office-Edge Stack — Technician Runbook (IND-44)

Store-and-forward MQTT bridge for yard telemetry (RFID gate reads + ESP32 fuel
station). Devices publish to the **office PC** local broker over LAN; the broker
disk-queues and bridges to the VPS over TLS 8883. When the Batam internet link
drops, readings buffer on disk and drain in order when the link returns.

```
Yard gate (POS Satpam): RFID reader + ESP32 fuel station
        │  locoM2 airMAX PtP (dedicated LAN-side link)
        ▼
IRN Office PC (this stack): mosquitto + reader-adapter
        │  internet (Batam, flaky) ← the weak link
        ▼
VPS: mosquitto 8883 TLS → NestJS backend
```

## Prerequisites (confirm before starting)

1. **Office PC** — always-on, static LAN IP (e.g. `192.168.1.10`), Docker +
   Docker Compose installed.
2. **VPS bridge endpoint** — TLS 8883 listener + `bridge-office` user already
   set up on the VPS mosquitto. See `infra/mosquitto/README-tls.md` for cert
   generation + user creation.
3. **Office IP is static?** — confirm with ISP. If dynamic, the VPS firewall
   allowlist on 8883 must be dropped (rely on TLS + strong password) or a
   WireGuard tunnel used. This is a deploy-time decision.
4. **Reader protocol doc** — the UHF reader's TCP frame spec (from the seller)
   is needed before the reader-adapter can parse frames. Until then, the adapter
   logs raw bytes but does not publish gate reads. See "Blocked" below.

## Provisioning (one-time setup)

### 1. Clone the repo on the office PC

```bash
git clone <repo-url> irn-edge
cd irn-edge/infra/office-edge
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

### 3. Copy the VPS CA cert

The bridge needs the VPS CA certificate to verify the TLS connection. Copy it
from the VPS (where it was generated per `infra/mosquitto/README-tls.md`):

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

The bridge password is the one set for the `bridge-office` user on the VPS
(`infra/mosquitto/README-tls.md` §5).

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
```

Verify both containers are running:

```bash
docker compose ps
# Expected: mosquitto (healthy), reader-adapter (running)
```

Check the bridge is connected to the VPS:

```bash
docker compose logs mosquitto | grep "bridge"
# Expected: "Connection irn-vps" state UP
```

### 7. Test tag → VPS (online)

From the office PC, publish a test message and confirm it reaches the VPS:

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

# Verify they're queued (not lost):
docker compose exec mosquitto mosquitto_sub -t '$SYS/broker/connection/irn-vps/state' -C 1
# Expected: 0 (bridge down)

# Restore the connection (remove firewall rule / reconnect cable).
# Wait ~5s, then verify on the VPS that all 5 messages drained in order:
mosquitto_sub -h localhost -p 1883 -u api -P devpass_api -t irn/gate/+ -C 5
# Expected: E280TEST1, E280TEST2, ..., E280TEST5 in order

# Buffer survives a broker restart:
docker compose restart mosquitto
# Messages already queued are retained on disk (persistence_location).
```

### 9. Set reader + ESP32 IPs

- **UHF RFID reader**: set a static LAN IP (e.g. `192.168.1.50`) + note its TCP
  port (commonly `6000` or `100`). Feed these into `.env` as `READER_HOST` /
  `READER_PORT`. The reader connects to the office PC over the locoM2 L2 bridge
  (same LAN subnet).

- **ESP32 fuel station**: flash with build flags pointing `MQTT_HOST` to the
  office PC LAN IP (`192.168.1.10`) + `MQTT_USER`/`MQTT_PASSWORD_F` to the
  `station` user. See `infra/firmware/ble-station/README.md` §"Site config".
  Reflash is hardware-gated.

### 10. Cleanup

After verifying the test tag reaches the VPS, the repo + Claude Code can be
removed from the office PC — the Docker containers keep running:

```bash
cd ../..
rm -rf irn-edge
# Containers persist: docker compose manages them via restart: unless-stopped
```

> The containers are managed by Docker's restart policy. They survive reboots.
> To manage them later: `docker compose -f /path/to/docker-compose.yml ...` —
> but the compose file is inside the repo. Either keep the repo or copy
> `docker-compose.yml` + `mosquitto/` + `certs/` elsewhere before deleting.

## Blocked: reader-adapter frame parser (Phase C2)

The UHF RFID reader emits raw EPC frames over TCP/IP using a vendor-specific
binary protocol (commonly `0xA0`-framed). The reader-adapter currently:
- ✅ Connects to the reader over TCP
- ✅ Reconnects on disconnect (fixed 2s interval)
- ✅ Publishes to `irn/gate/<GATE_ID>` QoS1 on the local broker
- ⛔ **Cannot parse frames** — `parseFrame()` is not implemented

**To unblock:** obtain the reader's protocol/SDK document from the seller (a
spec sheet or PDF). The adapter needs:
1. The frame delimiter/header byte(s)
2. The EPC field offset + length
3. The RSSI field offset (if present)
4. The CRC/checksum algorithm (if any)

Once the protocol is known, implement `parseFrame()` in
`infra/office-edge/adapter/src/parse-frame.ts` with a unit test against a real
sample frame. See `docs/plans/2026-07-11-mqtt-edge-buffering-bridge.md` Phase C2.

Until then, the adapter logs raw byte counts from the reader but does not
publish gate reads. Fuel station + heartbeat messages (ESP32) are unaffected —
they publish directly to the local broker and bridge to the VPS.

## Monitoring

The bridge publishes its state to `$SYS/broker/connection/irn-vps/state`:
- `1` = bridge connected to VPS
- `0` = bridge down (buffering)

To check bridge status:

```bash
docker compose exec mosquitto mosquitto_sub -t '$SYS/broker/connection/irn-vps/state' -C 1
```

If the bridge is down for an extended period, the disk queue grows (up to
`max_queued_messages 100000`). Monitor disk space on the office PC.

> Future: surface "bridge down / buffer growing" as an alert via the existing
> station-mati alert plumbing (design open item #4, not built yet).

## Troubleshooting

| Symptom | Check |
|---|---|
| Bridge not connecting | `docker compose logs mosquitto` — check TLS errors, wrong password, wrong VPS host |
| Messages not reaching VPS | Bridge state (`$SYS`), VPS firewall (8883 open to office IP?), VPS mosquitto logs |
| Reader-adapter not publishing | Reader powered? `READER_HOST`/`PORT` correct? Check `docker compose logs reader-adapter` — if it says "parser pending Phase C2", that's expected (blocked) |
| Buffer not draining after reconnect | `cleansession false` in conf? `max_queued_messages` not exceeded? Disk space? |
| ESP32 not reaching office broker | `MQTT_HOST` = office LAN IP? `MQTT_USER`/`PASSWORD` = station creds? Office broker `1883` accessible from LAN? |

## Architecture reference

- Plan: `docs/plans/2026-07-11-mqtt-edge-buffering-bridge.md`
- VPS TLS setup: `infra/mosquitto/README-tls.md`
- Firmware config: `infra/firmware/ble-station/README.md`
- Gate MQTT contract: `apps/api/src/gate/gate-mqtt.service.ts` (topic `irn/gate/+`, payload `{gate_id, epc, rssi?, read_at}`)
- Hardware checklist: `docs/plans/ind44-hardware-checklist.md`
