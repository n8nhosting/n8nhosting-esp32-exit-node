# ESP32 Exit-Node Proxy Platform

Latest continuation: [work summary](docs/dashboard-review/08-work-summary-and-next-steps.md)
and [Claude handoff](docs/superpowers/plans/2026-10-22-claude-continuation-handoff.md).
These distinguish deployed behavior, remaining activation and hardware evidence.

Customer portal: Thai, English, Simplified Chinese, Japanese, Russian and
Vietnamese at `/portal/<locale>/`. Admin **Settings → Portal marketing** manages
localized SEO and optional consent-gated analytics IDs. See the
[language/SEO/SEM activation guide](docs/dashboard-review/07-portal-language-seo-sem-analytics.md)
and [commerce/provider handoff](docs/dashboard-review/06-platform-commerce-acceptance.md).
Public canonical metadata requires the explicitly configured HTTPS
`PORTAL_BASE_URL`; provider activation and campaign spending are separate steps.

Rent out a home/office internet connection as a proxy with a **Thai exit IP**,
using an **ESP32-S3 N16R8** or an **ESP32-C3 Super Mini** at home as the exit
node and a **VPS** (GOST) as the customer-facing proxy. The ESP32 sits behind
NAT and dials **out** to the VPS, so no port-forwarding at home is needed.

| Board | Streams per link | Notes |
|---|---|---|
| ESP32-S3 N16R8 (16 MB flash, 8 MB PSRAM) | 40, 32 KB window | the original node; ~9–12 Mbps per board |
| ESP32-C3 Super Mini (4 MB flash, no PSRAM) | 4, 8 KB window | cheaper node from firmware 2.4.22; single core, less RAM |

Both boards run the same firmware tree (`firmware/`), built with a per-board
sdkconfig overlay; the broker learns a board's limits from its HELLO. From
2.4.23 a board also reports its health every 30 s (a `STATS` frame on the
link: internal RAM free / lowest, CPU load, image and flash sizes), which the
dashboard shows in the Devices table's **Health** cell; uptime is carried by
the broker between reports, so it is right for older firmware too. From
2.4.26 an S3 also adds the chip's temperature and, with a BMP280/BME280 module
on SDA GPIO 8 / SCL GPIO 9 (3V3, GND), room temperature and air pressure.
With resistor dividers on GPIO 15 / 16 (C3: GPIO 3 / 4) it also reports an 18650 cell's and a
solar panel's voltage, charted per board and alerted below 3.5 V; see
[docs/BATTERY_SOLAR.md](docs/BATTERY_SOLAR.md) for the wiring.

```
 customer abroad                         VPS (Coolify)                         home
 ───────────────        HTTP CONNECT        ┌───────────────┐    SOCKS5    ┌──────────┐   WiFi STA
  curl -x user:pass  ───────────────────▶   │     gost      │ ───────────▶ │  broker  │ ◀━━━━━━━━━ ESP32-S3
  @vps:8080                                  │ auth+limit+   │              │  :1080   │   (1 TLS link, dials out)
                                             │ quota (plugin)│              │  :7000 ◀━┼━━━━━━━━━━━ mux1 streams
                                             └──────┬────────┘              └──────────┘               │
                                                    │ plugins                                          ▼
                                             ┌──────▼────────┐                                  home router → Thai IP
                                             │   admin-api   │  users / billing / webhook
                                             └───────────────┘
```

The exit is the home WiFi: the ESP32 resolves DNS and `connect()`s out through
its STA uplink, so traffic leaves with the home connection's Thai IP.

## Components

| Dir | What it is | Tested |
|-----|-----------|--------|
| `firmware/` | `esp32_nat_router` fork + **`rproxy`** component: reverse dialer over **one multiplexed TLS link (CA pinned)** with up to 40 (S3 N16R8) or 4 (C3 Super Mini) concurrent streams and per-stream flow control, **zero-touch provisioning** (broker/token baked at build), MAC identity, **OTA on command**, AP auto-off, minimal UI (no Firewall/VPN/PCAP), "Proxy service: online/connecting/error" on the status page. Prebuilt S3 N16R8 bins in `firmware/prebuilt_s3n16r8/`. | builds clean on ESP-IDF 5.5.6; wire protocol covered by broker tests |
| `broker/` | Go broker: **TLS** ESP32 link (`:7000`, multiplexed `mux1`; still accepts the v1.2 one-DIAL-per-connection pool) ⇄ GOST SOCKS5 upstream (`:1080`); node registry by **MAC** (online, exit IP, traffic, block/allow), **OTA push** with status (queued → sent → ok / rolled back), `/status` `/nodes`. | `go test -race` (70 top-level tests in source on 2026-10-22, including: relay, 1 MB integrity, concurrency, safety filter, TLS pinning, blocking, OTA and OTA status, persistence; mux: 40 streams on one link, slow-stream isolation, legacy+mux side by side, idle eviction/reaping; slots: pinned routing, offline refusal, `SLOT_SECRET` fail-closed, dedicated boards kept out of the pool; gost slot-config generator, which needs `sh`) |
| `admin-api/` | Go: **admin dashboard** (users; **devices** by MAC with name, `shared`/`dedicated` kind, lat/lon, operator-entered WiFi password shown masked, notes; OTA push with a firmware version picker; **capacity measurement** and the admission rule) + user/billing REST + GOST **auth/limiter/observer** plugins + payment webhook. PBKDF2 password hashing, SQLite store (no cgo). | `go test -race` (150 top-level tests / 279 cases including subtests on 2026-10-22: users, auth/limiter/observer plugins, payment webhook, SQLite store and import, devices, slots and pool flag, per-board admission, capacity measurement, metrics/events/alerts, commerce, customer portal, marketing, dashboard markup) + headless-browser suites (`tools/portal_marketing_smoke.cjs`, `tools/dashboard_commerce_smoke.cjs`); section 6 of the [Claude handoff](docs/superpowers/plans/2026-10-22-claude-continuation-handoff.md) has the rerun commands |
| `flasher/` | ESP Web Tools static page to flash the board from Chrome/Edge + configure it. | manifest validated |
| `deploy/` | Full-stack `docker-compose.yml` for Coolify (gost + broker + admin-api + flasher). | YAML validated |

### Upgrading devices to the multiplexed link

Since the mux release each ESP32 keeps **one** TLS link to the broker and every
customer connection runs as a stream inside it (frame format in
`broker/mux.go`), instead of one pre-opened TLS connection per customer.
Deploy the new **broker first**: it serves old (pool) and new (mux) devices at
the same time. Then OTA the devices. New firmware refuses to talk to an old
broker (it logs "broker does not support the mux link").

## Customer ports and capacity

Each board gets its own **slot port** in `3131`–`3160` (slot N ↔ port `3130+N`).
The slot is assigned in the console's device editor. Customers connect to
`proxy.<domain>:<port>` with their credentials, and `/credentials` returns the
port for their slot. A slot port pins the customer to that device's exit IP.
When a shared board is full or has no usable link, a new connection may be
carried by another shared board behind the **same public IP** (with a quarter
of its streams kept for its own customer), so the exit IP does not change.
Dedicated boards never take part, a different exit IP is never used, and
`SLOT_OVERFLOW=0` on the broker turns this off. Port `3128` remains the legacy
shared pool.

How many customers a board takes is set by its measured capacity. Seats are
counted **per board (MAC)**, also when several boards share one public IP; the
IP group is shown for information only
([per-board seats](docs/superpowers/specs/2026-10-22-per-board-seats-design.md)):

- **Shared** device with a positive measurement:
  `max_users = min(3, max(1, floor(capacity_mbps / 5)))`, so a measured
  ~2.6 Mbps C3 gets 1 seat. This is an admission allowance, not a promise of
  5 Mbps per customer.
- **Dedicated** device: 1 customer, who reserves that one board (not the other
  boards behind the same `remote_ip`). The board itself never carries `3128`
  pool traffic (admin-api tells the broker on every slot or kind change).
- **Unmeasured** shared device (capacity not positive): 0 seats, no new
  bindings until it has been measured.
- A pending, unpaid portal order holds a seat on its board until its
  reservation expires (renewing an active subscription takes no second seat).
- The limiter is capped at the device's capacity.

**Measure** (in the device editor) downloads `speedtest.bin` through the
device's slot as a temporary `_measure-*` user and records the capacity. A
measurement taken while customers are active is a lower bound, so the console
shows the active-stream count next to the result.

| Env var | Default | What it does |
|---------|---------|--------------|
| `SLOT_COUNT` | `30` | Number of slot ports (`3131`–`3160`) |
| `SLOT_SECRET` | none (alphanumeric, required) | Secret each slot's gost uses to authenticate to the broker (same value for both). Must be set: without it gost refuses to start (`gen-config.sh` exits before writing the slot services, so port `3128` stays down too) and the broker refuses every `slot-N` login |
| `SPEEDTEST_URL` | `https://flash.jbacteam.com/speedtest.bin` | File the Measure button downloads |

### Cutover for existing users

Saving a slot on a board immediately scopes every user bound to that board to
the slot's port: from that moment they are refused on `3128`. Switch over like
this:

1. Set `SLOT_SECRET` and `SLOT_COUNT` in Coolify (see the table above), open
   the slot ports on the VPS firewall, and deploy.
2. Check that an **unbound** user still works on the pool port:
   `curl -x http://u:p@proxy.<domain>:3128 https://ifconfig.me` (prints the
   exit IP).
3. For each user already bound to a board, either tell them the new port
   first and then set the board's slot, or, at the moment they switch:
   **unassign** the user → set the board's **slot** → **Measure** →
   **assign** the user again, then send them the new port (`Copy conn`).
   Unassigning first keeps them on `3128` while the slot is set and measured.
4. Rollback: stop admin-api, run `mv /data/users.json.imported /data/users.json`
   in its `/data` volume, and redeploy the previous image. Usage recorded
   since the cutover is lost (and a later roll-forward ignores the restored
   file while `platform.db` still has users).

`/data` now holds `platform.db` plus its `platform.db-wal` and
`platform.db-shm` files. Back it up with SQLite-aware tooling (for example
`sqlite3 /data/platform.db ".backup /data/platform.db.bak"`), or stop admin-api
and copy all three files together: copying `platform.db` alone from a running
instance can miss committed data still in the `-wal` file.

## Deploy on Coolify (one stack)

1. In the **ESP32 Proxy Server** project → **+ New Resource → Public/Private Git
   Repository** → this repo → **Build Pack: Docker Compose**, compose path
   `deploy/docker-compose.yml`, branch `main`.
2. Set Environment Variables (see `deploy/.env.example`): `API_USER`, `API_PASS`,
   `POOL_TOKEN`, `ADMIN_TOKEN`, `PAYMENT_WEBHOOK_SECRET`, `GOST_PLUGIN_SECRET`
   (alphanumeric), and the broker TLS pair `TLS_CERT_B64` / `TLS_KEY_B64`
   (`base64 -w0 broker.crt`, signed by the CA baked into the firmware — see
   `docs/SECURITY.md`), and `SLOT_SECRET` (alphanumeric, required; see
   "Customer ports and capacity"). Optionally `SLOT_COUNT` (default 30),
   `SPEEDTEST_URL`, `PROXY_PORT` (default 8080) and `POOL_PORT`.
3. Deploy. Then in **Domains**, map `gost` **18080** → `gost-api.<domain>`,
   `flasher` **80** → `flash.<domain>`, and `admin-api` **8088** →
   `admin.<domain>` (the dashboard; sign in with `ADMIN_TOKEN`).
4. Point your existing **GOST UI** at the new `gost-api.<domain>` with
   `API_USER`/`API_PASS`. (The standalone `gost-proxy` you had can be removed —
   this stack replaces it and adds auth/limit/quota + the ESP32 chain.)

Ports to open on the VPS firewall: **8080** (customers' pool port, or your
`PROXY_PORT`), **3131–3160** (slot ports, `3130+SLOT_COUNT` at most) and
**7000** (your ESP32).

## Flash & configure a board (ESP32-S3 N16R8 or ESP32-C3 Super Mini)

Open `flash.<domain>` in Chrome/Edge: flash → join home WiFi (STA) on the
board's one-page setup portal. That's it — the firmware carries the broker
address, token and CA, so the device connects on its own (TLS), turns its setup
AP and portal off, and appears in the dashboard under **Devices** by MAC with
its chip, uptime and (from firmware 2.4.23) RAM / CPU / flash. Admins can
block/allow a device or push a firmware update (**Update FW**, which picks
the image built for that board's chip) from the row's **⋯** menu. Since
2.4.22 the board has no management web UI; the dashboard and the serial
console are the operator's tools, and the portal returns whenever the uplink is
down for more than 90 s.

Rebuild with your own secrets: copy `firmware/sdkconfig.prov.example` →
`sdkconfig.prov`, fill in broker host + `POOL_TOKEN`, put your CA at
`firmware/components/rproxy/broker_ca.pem`, run `firmware/build_s3n16r8.sh`
and/or `firmware/build_c3mini.sh`, then archive each build with
`tools/fw_release.py add firmware/build_s3n16r8` / `add firmware/build_c3mini`
(one version, one image per chip) and promote with `tools/fw_release.py latest
<version>`. Never commit `sdkconfig.prov`. Every release stays available for
rollback (flasher version picker, dashboard **Update FW**); see
[docs/FIRMWARE_RELEASES.md](docs/FIRMWARE_RELEASES.md). Flash a C3 from the
command line with esptool's `--after watchdog_reset` (its USB-JTAG otherwise
stays in download mode on Windows).

## Manage users / devices / billing

Use the **dashboard** at `admin.<domain>` (Overview, Users, Devices, Settings).
The same operations are available as REST (Bearer `ADMIN_TOKEN`):

```
POST   /api/users                 {username,password,rate_mbps,quota_gb,expires_at}
GET    /api/users                 list
GET    /api/users/{name}          one (incl. usage_bytes, usage_month)
PUT    /api/users/{name}          update any field
DELETE /api/users/{name}
POST   /api/users/{name}/enable | /disable | /reset-quota | /extend {days}
GET    /api/devices               ESP32 nodes: mac, online, exit IP, traffic, firmware
POST   /api/devices/{mac}/block | /allow | /forget | /ota {url,version} | /ota-cancel
GET    /api/overview              dashboard summary (users + broker)
POST   /webhook/payment           PSP -> activate/extend (X-Webhook-Token or HMAC)
```

Customers connect with **HTTP CONNECT or SOCKS5** on the same port
(`gost` handler `auto`), e.g. `curl -x socks5h://user:pass@VPS:3128 https://…`.

GOST calls `/gost/auth`, `/gost/limiter`, `/gost/observer` itself (wired by
`deploy/gost/gost.yaml`). Auth denies disabled/expired/over-quota users; the
limiter enforces `rate_mbps`; the observer accumulates monthly usage.

See `docs/SECURITY.md` and `docs/LEGAL.md` before taking paying customers.

## Status / what is tested here

Everything except live hardware and a live GOST instance was tested in CI-style
runs: the firmware **compiles** for S3 N16R8 (app 1.38 MB in a 3 MB slot); the
broker + the exact ESP32 wire protocol + SOCKS5 + relay + safety filter pass an
in-process integration suite; the admin-api plugin/billing logic passes unit
tests. You still need to **flash a real board and verify on hardware**, and
confirm the GOST plugin wiring against your running GOST (the observer byte
semantics may need `USAGE_MODE` calibration — see `docs/USAGE.md`).

Firmware is MIT (fork of martin-ger/esp32_nat_router); platform code is MIT.
