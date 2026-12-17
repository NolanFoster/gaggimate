# CloudLink spike: can the display hold a permanent TLS link to the cloud?

**Status: experiment, not for release.** Nothing here is built into the normal firmware.

## Why

A remote MCP server (usable from claude.ai and the mobile apps, with OAuth) cannot reach a
machine on a home network. The plan is for the machine to dial out instead: the display keeps a
`wss://` WebSocket open to a relay (a Cloudflare Worker plus Durable Object), and the MCP server
talks to the machine through it. The open question is RAM. TLS on this SDK keeps two 16 KB record
buffers in **internal** RAM (`CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN=16384`,
`CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC`), which LVGL, WiFi, BLE and task stacks already compete for.
This spike measures that cost on real hardware before anything is built on it.

## What is in it

| Piece | Where |
| --- | --- |
| Firmware plugin: outbound WebSocket, status frames, heap reports | `src/display/plugins/CloudLinkPlugin.{h,cpp}` |
| Build environments | `display-cloudlink`, `display-headless-cloudlink` in `platformio.ini` |
| Relay that records the reports | `scripts/cloudlink-relay/` (Cloudflare Worker) |

The plugin:

- Runs its own task (`cloudlink`, core 0, priority 1, below the temperature-control task), so a slow
  network never blocks the main loop. The main loop only queues messages.
- Uses `esp_transport` directly (the SDK's `esp_websocket_client` cannot use the firmware's CA
  bundle) with the same trusted roots as OTA (`lib/OTA/certs/ca_roots.pem`), which cover Cloudflare.
- Wraps mbedTLS's allocator to count exactly how many bytes TLS holds, and can move TLS's large
  blocks (1 KB and up, i.e. the record buffers) to PSRAM with `CLOUDLINK_TLS_PSRAM=1`. The counter
  includes every mbedTLS user (WPA, OTA, HomeKit), not only the link.
- Sends a status frame every second (about the size of the web UI's fast `evt:status`) and a heap
  report every 10 s, and answers `req:ping` / `req:heap` from the relay.

## Heap report fields

Logged on serial (`CloudLink` tag) and sent to the relay as `evt:cloudlink:heap`.

| Field | Meaning |
| --- | --- |
| `phase` | `nowifi`, `wifi` (no link yet) or `connected` |
| `if` / `il` / `im` | Internal RAM: free, largest free block, lowest free since boot |
| `pf` / `pl` | PSRAM: free, largest free block |
| `tlsI` / `tlsP` | Bytes mbedTLS holds now, in internal RAM / PSRAM |
| `tlsIPeak` | Peak mbedTLS internal bytes since the last connect attempt (the handshake peak) |
| `stackFree` | Link task stack never used, in bytes (to size the 8 KB stack down) |
| `loopGapMax` | Longest main-loop gap since the last report, ms (normal is about 50) |
| `sendMax` | Slowest send since the last report, ms |
| `ctlHealthy` | Controller logic task is healthy |
| `hsMs`, `conn`, `connFail`, `disc`, `drops`, `tx`, `rx`, `connSec` | Handshake time, connection counters, traffic |

## Running it

### 1. Deploy the relay (free Cloudflare account)

```shell
cd scripts/cloudlink-relay
npm install
npx wrangler login
openssl rand -hex 32            # the device token; keep it
npx wrangler secret put DEVICE_TOKEN
npx wrangler deploy             # prints https://gaggimate-cloudlink-relay.<you>.workers.dev
```

### 2. Build and flash the firmware

```shell
export CLOUDLINK_URL=wss://gaggimate-cloudlink-relay.<you>.workers.dev/device
export CLOUDLINK_TOKEN=<the hex token>
pio run -e display-cloudlink -t upload          # LilyGo T-RGB with screen
# or: pio run -e display-headless-cloudlink -t upload
pio device monitor                              # watch the CloudLink lines
```

The URL and token are compiled in from the environment, so they never land in the repo. Do not
share the built image. It contains the token.

### 3. Watch it

```shell
T="Authorization: Bearer $CLOUDLINK_TOKEN"
R=https://gaggimate-cloudlink-relay.<you>.workers.dev
curl -s -H "$T" "$R/stats?n=5" | jq .summary   # per-phase summary
curl -s -H "$T" "$R/ping"                      # round trip through the link
curl -s -H "$T" "$R/heap"                      # ask for a report now
npx wrangler tail                              # live log
```

## Test plan

Run each for at least 30 minutes, then save `/stats`:

1. **Idle, stock TLS:** machine in standby, link up.
2. **Brewing, stock TLS:** pull a few shots and open the web UI on a phone at the same time. This
   is the worst case for RAM (web UI, history writes, BLE scale).
3. **Reconnects:** toggle the router or block the host for a minute, a few times. Look for
   `internalFreeMin` drifting down across reconnects (a leak) and for `disc`/`conn` counts.
4. **Repeat 1 to 3 with `CLOUDLINK_TLS_PSRAM=1`.**
5. **Baseline:** for comparison, `heapFree` / `heapLargest` from `/api/status` on the stock
   `display` build in the same situations.

## How to read the result

- `tlsI` (stock) is the steady cost of the link. `tlsIPeak` minus `tlsI` is the extra needed during a
  handshake, so `il` must stay above that while connected, or reconnects will fail.
- Good enough to proceed: internal free stays well clear of zero during brewing with the web UI
  open (as a rough bar, over 30 KB at its lowest), `loopGapMax` stays near the normal 50 ms,
  `ctlHealthy` never goes false, and free memory does not drift across reconnects.
- If stock TLS is too costly and `CLOUDLINK_TLS_PSRAM=1` fixes it without errors over a day, the
  PSRAM allocator becomes part of the real design. If neither fits, fall back to a small always-on
  computer at home that holds the link instead of the display.

## Not tested yet

Everything above is built and the relay was exercised locally with a simulated device, but the
firmware has **not run on hardware**: the reconnect handling, the transport's handling of control
frames, and the PSRAM allocator are unverified until the first on-device run.
