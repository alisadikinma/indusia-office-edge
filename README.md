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

## What's in this repo

Two edge devices, one broker:

| Path | What it is | Runs where |
|---|---|---|
| `adapter/` | Node.js bridge: RFID reader's TCP-text stream → MQTT `irn/gate/<id>` | **Docker, on the office PC** (`docker compose up`) |
| `ble-station/` | ESP32 firmware (C++/PlatformIO): reads GLTV7B over BLE → MQTT `irn/fuel/<sensor_id>` | **Flashed onto each ESP32**, not the PC — see `ble-station/README.md` |
| `mosquitto/` | Local broker config (listener, ACL, VPS bridge) both devices publish to | **Docker, on the office PC** |
| `certs/` | VPS CA cert, pins the TLS bridge | On the office PC (gitignored, provisioned per §1b) |

Install steps below (§1-2) cover the **office PC** side (`adapter/` + `mosquitto/`).
Flashing an ESP32 fuel station is a separate procedure in `ble-station/README.md`.

---

## 0. What this stack does — and does NOT do

**It moves messages. It never touches a database.**

There is no database connection anywhere in this repo: `docker-compose.yml` runs
exactly two containers (mosquitto + reader-adapter), the adapter's only dependency
is `mqtt`, and no `DATABASE_URL` exists in `.env.example`. Writing to the database
is done **solely** by the backend API on the VPS (`indusia-ai-logistics`).

```
device  ──►  THIS STACK  ──►  VPS broker  ──►  backend API  ──►  database
             relay + disk                      validates &
             buffer only                       writes rows
```

So when a technician asks "why isn't the reading in the system?", the answer is
**never** "office-edge failed to update the database" — office-edge never had that
job. Either the message did not reach the VPS (this repo's problem, §7) or the
backend rejected it after it arrived (the backend's logs, §7.1).

> Indonesian walkthrough of the full chain, with flow diagrams and the per-side
> algorithms: `docs/hardware/esp32-mqtt-ke-database.md` in the
> `indusia-ai-logistics` repo. Hand that to a field technician first.

## 0.1 Data contract (fixed — do not change)

| Source | Topic | Payload | Notes |
|---|---|---|---|
| RFID gate | `irn/gate/<gate_id>` | `{gate_id, epc, epc_hex, rssi?, read_at}` | **`epc` is DECIMAL** (see §4) |
| Fuel (ESP32) | `irn/fuel/<sensor_id>` | `{sensor_id, raw_level, recorded_at, source, station_id, sig}` | ESP32 publishes directly. **`station_id` + `sig` are mandatory** — see §4.1 |
| Station liveness | `irn/station/<station_id>/status` | any JSON | ESP32 heartbeat ~30 s; backend reads only the topic |
| Bridge | `irn/# out 1` | — | forwards everything under `irn/#` to VPS, QoS1 |

Backend consumers (`indusia-ai-logistics`) — **three separate services**, not one.
Look in the right one when reading logs:

| Topic | Consumer service | Log prefix |
|---|---|---|
| `irn/gate/+` | `apps/api/src/gate/gate-mqtt.service.ts` | `[gate-mqtt]` |
| `irn/fuel/+` | `apps/api/src/fuel/fuel-mqtt.service.ts` | `[fuel-mqtt]` |
| `irn/station/+/status` | `apps/api/src/fuel/station-heartbeat.service.ts` | `[station]` |

The gate consumer matches `epc` against the master-data `rfid_tag` column — which
is **decimal**, hence the reader's hex is converted (§4).

---

## 1a. Software to install on the office PC (do this first)

The whole stack runs in Docker containers, so you only install **two** things:

| OS | Install | Gives you |
|---|---|---|
| **Windows / macOS** | [Docker Desktop](https://www.docker.com/products/docker-desktop/) | Docker Engine + `docker compose` + GUI |
| **Linux** | Docker Engine + `docker-compose-plugin` ([docs](https://docs.docker.com/engine/install/)) | Docker Engine + `docker compose` |
| all | **Git** ([git-scm.com](https://git-scm.com/downloads)) — or just download the repo ZIP from GitHub | to fetch this repo |

- On **Docker Desktop**, open Settings → General and enable **“Start Docker Desktop when you log in”** so the stack comes back up after a reboot/power-cut.
- Verify the install:

```bash
docker --version          # e.g. Docker version 27.x
docker compose version    # e.g. Docker Compose version v2.x
git --version             # any recent version
```

Nothing else is needed on the PC — no Node.js, no mosquitto, no build tools. The
RFID reader and ESP32 are separate devices on the LAN (no software on the PC).

## 1b. What to request from your Indusia admin

Three items — **ask the Indusia/VPS admin** (they produce them with the commands in
the [Admin appendix](#admin-appendix--indusia-vps-side) at the bottom):

1. **`ca.crt`** — the VPS broker's CA certificate (pins the TLS bridge). You save it as `certs/ca.crt`.
2. **`bridge-office` password** — the MQTT user the office bridge logs in with.
3. **VPS host** — `api-irn.indusia.ai` (bridge connects to `api-irn.indusia.ai:8883`).

**How you should receive them:** `ca.crt` is not secret — a file attachment or a paste
is fine. The **`bridge-office` password IS a secret** — the admin should send it via a
password manager or an encrypted channel, **never plain email/WhatsApp/chat**.

## Office-PC hardware / network prerequisites

- Always-on PC, **static LAN IP** (e.g. `192.168.1.10`).
- The RFID reader set to **plain-text output over its TCP socket** (§4).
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

### 2.4 Config-file ownership — handled automatically (no action needed)

**mosquitto 2.1 refuses to start if its config files are world-readable or not owned
by the `mosquitto` user (uid 1883)** — the tell-tale failure is a crash loop with
`Error: Unable to open acl_file` / `Unable to open pwfile`. On Windows/macOS this
bites even harder because bind mounts always present files as root-owned and
world-readable, and you can't `chown` them from the host.

**You no longer fix this by hand.** `docker-compose.yml` mounts the config files
read-only as a *source* (`/mosquitto/config-src`), then copies them into the image's
own `/mosquitto/config` with `mosquitto:mosquitto 0600` at container start. This is
portable across Linux, Windows, and macOS — nothing to run here.

### 2.5 Point the bridge at the VPS

The VPS host is already set in `mosquitto/mosquitto.conf`
(`address api-irn.indusia.ai:8883`). Only edit that line if your site bridges to a
different host.

**The bridge password is NOT stored in `mosquitto.conf`.** The config keeps the
`remote_password <BRIDGE_PASSWORD>` placeholder (so no secret is committed to git);
the real password is read from `.env` as `BRIDGE_PASSWORD` and injected into the
config at container start. Just set it in `.env` in the next step.

### 2.6 Fill `.env` (reader-adapter settings)

```bash
cp .env.example .env      # then edit the values below
```

Where each value comes from:

| Variable | Where you get it |
|---|---|
| `BRIDGE_PASSWORD` | The **`bridge-office` password** from your Indusia admin (§1b). Injected into `mosquitto.conf` at container start — the config file itself keeps the placeholder. |
| `READER_HOST` | The **static LAN IP you assign to the RFID reader** in its config utility (e.g. `192.168.1.50`). Give the reader a fixed IP on the same subnet as this PC. |
| `READER_PORT` | The reader's **TCP data-output port**, from its manual/config screen (commonly `6000` or `100`). Same place where you enable text output (§4). |
| `GATE_ID` | The gate label **your Indusia admin tells you to use** (e.g. `gate-P` for the main POS Satpam). It appears in the topic + `GateEvent`, so it must match the gate registry. |
| `BROKER_USER` | `gate` (fixed — the user you created in §2.2). |
| `BROKER_PASS` | The **`gate` password you chose yourself in §2.2** — reuse the exact same one. |

> `READER_HOST`/`READER_PORT` describe the reader you're installing; `GATE_ID` comes
> from the admin; `BROKER_USER`/`BROKER_PASS` are the local broker creds you just made.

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

## 4.1 ESP32 fuel station

The ESP32 reads the GLTV7B over BLE and talks to this PC's **local** mosquitto broker
over the LAN. It is an ordinary MQTT client (no TLS on the LAN hop — TLS is only the
office→VPS bridge). See `ble-station/README.md` in this repo.

### Connection settings (flash these)

| Setting | Value |
|---|---|
| `MQTT_HOST` | This PC's **static LAN IP** (`OFFICE_LAN_IP` in `.env`, e.g. `192.168.1.10`) |
| `MQTT_PORT` | `1883` (plain MQTT/TCP) |
| TLS | **off** — LAN hop is plaintext; the bridge adds TLS to the VPS |
| `MQTT_USER` | `station` |
| `MQTT_PASSWORD_F` | the **`station` password** from §2.2 (broker rejects anonymous — `allow_anonymous false`) |
| `clientId` | unique per device (e.g. `station-<sensor_id>`); duplicate IDs kick each other off |

### Writing data (publish) — this is the normal path

The `station` user may publish under **`irn/fuel/#`** and **`irn/station/#`** only
(scoped by `mosquitto/acl`). Anything it publishes under `irn/#` is forwarded to the VPS
by the bridge, disk-buffered when the WAN is down.

- **Fuel reading** → topic `irn/fuel/<sensor_id>`, QoS 1, JSON body. These are the
  **actual** fields the backend requires — not an illustration. Anything missing
  `station_id` or `sig` is dropped (see the warning at the end of this section):

  ```json
  {"sensor_id":"AABBCCDDEEFF","raw_level":29222,"recorded_at":"2026-07-12T04:30:00Z","source":"yard_station","station_id":"yard-1","sig":"867bf662b6bdbac4"}
  ```

  `raw_level` is the **raw** 16-bit sensor value, never litres or a percentage —
  the backend applies each sensor's own calibration (`scale_k × raw + scale_b`).
  Converting on the device produces numbers that get calibrated a second time.

- **Heartbeat / status** → `irn/station/<station_id>/status`, every ~30 s. Treat this
  as **required, not optional**: if the backend hears nothing for `STATION_SILENCE_S`
  (default 300 s) it raises a critical *"BLE station mati"* alert to the owner. A
  station that never sends a heartbeat looks permanently dead.

Use **QoS 1** so a read survives a flaky Wi-Fi moment (the broker ACKs with PUBACK once
it has taken ownership; it then store-and-forwards to the VPS).

Minimal Arduino (PubSubClient) shape:

```cpp
client.setServer(MQTT_HOST, 1883);
client.connect("station-GLTV7B-01", "station", MQTT_PASSWORD_F);   // auth required
// publish a reading:
client.publish("irn/fuel/GLTV7B-01", payloadJson, false);          // QoS 0 API; use a QoS1 lib call if available
```

### Reading data (subscribe) — needs an ACL grant first

By default the `station` user is **publish-only** — it has no `topic read` rule, so any
`SUBSCRIBE` is silently denied (you'll see `Denied SUBSCRIBE` only with `log_type debug`).
That's intentional: the fuel station normally just pushes data up.

If you want a **downlink** (e.g. calibration, OTA trigger, config from the backend),
add a scoped read rule to `mosquitto/acl` and restart mosquitto:

```
user station
topic write irn/fuel/#
topic write irn/station/#
topic read  irn/station/+/cmd          # <-- add this line to allow downlink commands
```

Then the device subscribes to its own command topic:

```cpp
client.subscribe("irn/station/GLTV7B-01/cmd", 1);   // now permitted by the ACL
```

Keep the read scope tight (`irn/station/<id>/cmd`), never a broad `irn/#`, so one
station can't read another's traffic. Restart after editing the ACL:
`docker compose restart mosquitto`.

> ⚠️ **`STATION_HMAC_KEY` is not optional.** Every fuel reading must carry a
> `station_id` and a `sig` (HMAC-SHA256, first 8 bytes as hex) signed with a key
> that matches the backend's `.env` **exactly**. Broker credentials only prove
> *who connected*; the signature proves *the numbers are genuine* — without it a
> leaked broker password would be enough to fake fuel levels and hide theft.
>
> Flashing with only `MQTT_HOST` + broker credentials produces the worst failure
> mode in this system: the ESP32 connects, publishes, logs no error, and **every
> reading is silently dropped by the backend**. Get the key from the Indusia admin
> and sign with `station_auth_sign()` from the firmware repo — never reimplement
> the signer, one byte of format drift rejects everything.
>
> Confirm on the VPS side that readings actually land (`fuel_reading`,
> `source = yard_station`) before leaving the site. The gate path has no signing
> requirement; the fuel path does.

---

## 5. Monitoring

Bridge state → `$SYS/broker/connection/irn-vps/state` (`1` up / `0` buffering):

```bash
docker compose exec mosquitto mosquitto_sub -t '$SYS/broker/connection/irn-vps/state' -C 1
```

If the bridge stays down, the disk queue grows (up to `max_queued_messages 100000`).
Watch disk space on the office PC.

---

## 6. Updating the stack (routine, safe)

Installing is one-time (§2). **Updating** is what you do afterwards whenever Indusia
ships a fix — most often to the reader-adapter's line parser. It is a different
procedure and it does **not** touch your secrets.

Your `.env`, `mosquitto/passwd`, and `certs/*` are all gitignored, so `git pull`
can never overwrite them. The buffered message queue lives in the `mosquitto-data`
Docker volume and survives container restarts — **an update loses no readings**.

```bash
cd indusia-office-edge
git pull                                # fetch the new code
docker compose up -d --build            # rebuild adapter + restart what changed
docker compose ps                       # both services must show Up
docker compose logs -f --tail=50        # watch for reconnects, Ctrl-C when clean
```

`--build` is required: the adapter is built from source (`build: ./adapter`), so
without it Docker keeps running the old image and the pull appears to do nothing.

`mosquitto/mosquitto.conf` **is** tracked, but it holds no secret of yours — the
bridge password stays a `<BRIDGE_PASSWORD>` placeholder and is injected from `.env`
at container start (§2.5), so an update overwrites nothing you own. The one case
that needs care is a site that edited the `address` line to bridge somewhere other
than `api-irn.indusia.ai`:

```bash
git stash                                    # park your edited address line
git pull
git stash pop                                # reapply
grep address mosquitto/mosquitto.conf        # confirm it is still YOUR host
```

Skip this if you never touched that line — which is the normal case.

**Verify after every update** — the bridge is up and data still flows:

```bash
docker compose exec mosquitto mosquitto_sub -t '$SYS/broker/connection/irn-vps/state' -C 1
# expect: 1
```

Then confirm one real read reaches the VPS (§3). "Containers are Up" is not proof.

**Rolling back** if an update misbehaves:

```bash
git log --oneline -5          # find the previous commit
git checkout <previous-sha>
docker compose up -d --build
```

Report the problem to Indusia with `docker compose logs --tail=100` attached.

---

## 7. Troubleshooting (real failure modes)

| Symptom (log) | Cause | Fix |
|---|---|---|
| `Error: Unable to open acl_file` / `pwfile` — mosquitto crash-loops | the compose copy-and-chown step (§2.4) didn't run — e.g. you reverted `docker-compose.yml` to bind-mount straight onto `/mosquitto/config` | use the shipped `docker-compose.yml` (mounts to `/mosquitto/config-src` + copies at start) |
| `set BRIDGE_PASSWORD in .env` — compose refuses to start mosquitto | `BRIDGE_PASSWORD` missing/empty in `.env` | add it to `.env` (§2.6), then `docker compose up -d` |
| `Error creating bridge: Name does not resolve` | `address` in `mosquitto.conf` points at an unresolvable host | §2.5 — set the real VPS host |
| `Client ... disconnected: not authorised` | wrong `BROKER_USER`/`BROKER_PASS`, or user not in passwd | check `.env` vs `mosquitto/passwd` |
| Bridge won't connect / TLS error | wrong/old `ca.crt`, or host ≠ cert SAN, or firewall 8883 | verify with the `openssl s_client` in §3 |
| Reader-adapter: raw bytes but nothing published | line format ≠ `parseLine` | tune `adapter/src/parse-frame.ts` + test |
| Bridge down but reads not lost | expected — buffering | drains in order on reconnect |
| `git pull` done but behaviour unchanged | rebuilt image never made — old container still running | re-run with `docker compose up -d --build` (§6) |
| **Message visible on the VPS but no database row** | **not an office-edge fault** — the backend rejected it after arrival | read the backend log, §7.1 |

### 7.1 Reached the VPS but never became a row

This is the case that wastes the most time on site, because everything on the office
side looks healthy — and it is. The message crossed the bridge; the backend then
refused it. **Only the backend log says why.** Ask the VPS admin for lines matching
the prefix from the §0.1 table:

| Backend log contains | Meaning | Who fixes it |
|---|---|---|
| `unsigned payload … reading rejected` | fuel reading has no `station_id`/`sig` | technician — firmware not signing (§4.1) |
| `invalid signature … reading rejected` | `STATION_HMAC_KEY` mismatch | technician — key ≠ backend `.env` |
| `stale/future recorded_at … reading rejected` | device clock wrong | technician — ESP32 NTP failed |
| `malformed payload` | JSON truncated/corrupt | technician — firmware buffer too small |
| `unknown sensor_id … reading skipped` | sensor never paired | **admin** — pair it in the web app |
| `sensor … is inactive — reading skipped` | sensor paired but disabled | **admin** — re-enable it |
| `[gate-mqtt] malformed payload` | gate JSON missing `epc`/`read_at` | technician — check adapter output |
| gate read accepted but no match | `epc` decimal ≠ master-data `rfid_tag` | technician — tune `hexToDecimal` (§4) |

`rejected` = the message is at fault (technician). `skipped` = the message is fine
but the device is not registered (admin). Different people, different fix — do not
treat them as the same failure.

---

## Architecture reference (in `indusia-ai-logistics`)

- VPS TLS setup: `infra/mosquitto/README-tls.md`
- Gate contract + matching: `apps/api/src/gate/gate.service.ts`, `gate-mqtt.service.ts`
- Design + plan: `docs/plans/2026-07-12-office-edge-mqtt-repo-extraction.md`

---

## Admin appendix — Indusia (VPS side)

The VPS bridge endpoint is already provisioned (TLS 8883 listener, `bridge-office`
user, server cert with SAN `api-irn.indusia.ai` + VPS IP). Use this to hand credentials
to a technician, or to provision a new site.

**1. Send the technician `ca.crt`** (not secret — file/paste is fine). On the VPS:

```bash
cat /home/claudesn/irn-src/infra/mosquitto/certs/ca.crt
```

The technician saves the output as `certs/ca.crt`.

**2. The `bridge-office` password.** Set once when the user was created with
`mosquitto_passwd`; only the hash is stored, so the plaintext is **not recoverable** —
keep it in the Indusia password manager. To rotate:

```bash
cd /home/claudesn/irn-src/infra/mosquitto
docker run --rm -v "$(pwd)":/mosquitto/config eclipse-mosquitto:2 \
  mosquitto_passwd -b /mosquitto/config/passwd bridge-office '<new-strong-password>'
# apply (explicit -p/-f — see note below):
docker compose -p irn-prod -f ../deploy/docker-compose.prod.yml up -d mosquitto
```

Then update `remote_password` in every office site's `mosquitto/mosquitto.conf`.

**3. VPS host:** `api-irn.indusia.ai` (resolves to the VPS; the cert SAN matches).

> ⚠️ Operate the prod stack with **explicit** `-p irn-prod -f docker-compose.prod.yml`.
> The VPS resolves a different default compose project name (`irn-cargo`) otherwise,
> which spawns a rogue stack. Config files under `infra/mosquitto/` must be owned by
> uid 1883 (`chown 1883:1883`, `chmod 0600`) or mosquitto 2.1 refuses to start.
