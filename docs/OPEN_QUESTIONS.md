# Open questions & assumptions

Items are ranked by how much the design changes if the answer differs from the assumption.
- **Q** = needs your answer.
- **B** = needs a bench measurement.
- **A** = an assumption the spec runs on; confirm or correct it.

## Decisions already made (from the grilling session, for the record)

| Topic | Decision |
|---|---|
| OTA trigger | Manual (`start ota` over serial or remote admin over LoRa); DFU32 only scans |
| Flow | Arm, then wait (stage and verify first, then scan up to `arm_timeout_s`) |
| Update policy | Manual only, no polling |
| Staging partition | v1, and it is the primary store (flash, survives reboot). PSRAM holds buffers and logs. |
| Board safety rail | Configured `target.board` (the UI's ID), when set, must be in `manifest.boards` |
| Target identity | Configured **app** MAC; DFU32 accepts MAC or MAC+1 that advertises the DFU UUID |
| BLE picker | `POST /api/v1/ble/scan` plus "Use as target" in the UI |
| API auth | Optional bearer token, off until turned on (LAN device); hash stored in NVS |
| Provisioning | Improv Serial + Improv BLE (BLE only while unprovisioned) |
| Home Assistant | REST in v1; MQTT discovery in a later milestone |
| Remote access | LAN/subnet router only; MicroLink dropped |
| Artifact trust | HTTP + SHA-256 (signature can be added later) |
| Manifest | One manifest per target URL, one image |
| Web UI | Full config UI |
| Multi-target | Data model keyed by ID. First capped at 1; now up to `DFU32_MAX_TARGETS` (default 5, 1–10), one of them the default, all sharing one staging slot |
| Old bootloaders | Warn only |
| Retries | Configurable, default 3 full restarts with backoff |
| Hardware | Portable, 4 MB flash floor, **2 MB PSRAM required**; bench on Feather ESP32-S3 #5477 (4 MB/2 MB) (+ Feather V2) |
| WiFi during transfer | Option (`wifi_off_dfu` + per-request `wifi_off`); default on (WiFi kept up), from the 2026-11-07 bench A/B |
| Live BLE signal monitor (SPEC §10.4) | One shared monitor for the console, UI and API; the target pinned on top; yields the radio to jobs and shows what the job's scan sees; NDJSON stream over `GET` (no WebSocket) plus `?once=1`; runs while watched (10 s grace, 10 min per stream); smoothed RSSI with bars, min/max, stale at 10 s; filters on by default (DFU-looking, ≥ −90 dBm), each can be turned off, `all` shows everything; 64-slot table, evicting the weakest; one-shot scan kept; console `monitor` redraws like `top` |
| SSH console (SPEC §10.5) | The console's commands over SSH (shell and exec), off by default like the token; 8 MB+ boards only; `david-cermak/libssh` (LGPL-2.1) with DFU32's own glue; one public key (set in the web UI or on the console) or the API token as the password while a token is set; never listens without one of them; Ed25519 host key in NVS; port 22 by default; one session; a disconnect never aborts a command; `wifi` join and `forget` refused over SSH; no SFTP/SCP in the first pass |
| Reference bootloader | OTAFIX 2.2 (`0.9.2-OTAFIX2.2-BP1.3`) on the production repeater |
| Logs | RAM ring + persisted run records (last 14–16) |
| License | MIT |

## Ranked open items

1. **B — Behaviour of the buttonless → bootloader jump with an ESP32 central.**
   - Source says: after writing `01 04` to the app's CP, the bootloader comes up at the **same** MAC with SD already initialised (GPREGRET 0xB1).
   - Unconfirmed:
     - whether the app's SoftDevice config (Bluefruit's MTU/bandwidth settings) carries over and limits the bootloader's MTU on this path;
     - whether DLE/2M survive the jump;
     - how long until the bootloader advertises;
     - whether the link must be dropped by DFU32 or by the target.
   - *Impact:* chunk size (20 vs 244 → about 5–10× throughput), timeouts, and the SCAN_BL step. This is the first thing M1 measures.
   - **Source hint (M1):** MeshCore's `startOTAUpdate` calls `Bluefruit.configPrphBandwidth(BANDWIDTH_MAX)` before `Bluefruit.begin()`. That configures the app's SoftDevice for MTU 247, and on the 0xB1 path the bootloader inherits the app's SoftDevice. 244-byte packets are therefore likely. Confirm with the M1 `probe` command (see `docs/BENCH.md`).
   - **Also found:** the app's OTA advertising has no DFU service UUID, so target matching on the exact app MAC is by address only (SPEC §5.2 updated).
   - **Bench result, nRF54 (XIAO nRF54LM20A, Feather V2):**
     - buttonless jump OK, taking about 4.5 s (link supervision timeout);
     - app MTU 92 (MeshCore `configPrphConn(92, …)`);
     - bootloader at the **same MAC** with **MTU 247**;
     - SYS_RESET returned the board to its app.

     This exposed an nRF54 bootloader class (device type 0x0054), now handled.
   - **Answered for nRF52840 (Heltec T096, OTAFIX 2.3):** MTU 247, so **244-byte packets** after the buttonless jump. The bootloader came up at **MAC+1** (peer data not accepted), which DFU32 handles. With its factory Heltec bootloader (0.9.0-dirty) the T096 never advertised after the jump; OTAFIX fixed that.
   - **Possible M2 tweak:** lower the supervision timeout from 4 s to about 2 s. That would cut the jump time by about 2 s and detect a dropped link mid-transfer sooner.

2. ~~**Q — Which bootloader is on your repeaters?**~~ **Answered:** the first repeater reports `0.9.2-OTAFIX2.2-BP1.3`.
   - OTAFIX 2.2 has MTU 247, DLE, lazy erase, +8 dBm, and BLE OTA recovery after a failure or power cut. That's the best case, and the spec's reference target.
   - Still to do: check any other repeaters. Ikoka's bootloader is in neither repo.
   - **New sub-item (B):** `get bootloader.ver` reads the UF2 string from flash. The BLE DIS Firmware Revision string that DFU32 reads is built differently (`<git ver> s140 <SD ver>`). M1 logs the DIS string so the classifier regex can be confirmed against real output.

3. ~~**B — Real `.bin` sizes and word alignment of your MeshCore builds.**~~ **Answered (M0):** MeshCore repeater v1.18.0 `.bin` sizes, all word-aligned:
   - RAK4631: 440 924 B
   - RAK3401: 410 036 B
   - XIAO: 360 768 B
   - your RAKSHARE build: 409 216 B

   That's about 55% of the app ceiling, so the brief's "~800 KB" was really the region limit, not the image size. The 832 KB staging partition has ample headroom. DFU32's CRC16 matches the `.dat` on all four images. The RAKSHARE UF2 payload is byte-identical to its `.bin` and loads at `0x26000` (S140 6.1.1 app start).

4. ~~**B — Default for WiFi-off during the transfer.**~~ **Answered (2026-11-07): WiFi stays on by default** (`wifi_off_dfu` = false). On the bench, WiFi off was about 20% faster (12.3 vs 10.2 kB/s, 39 vs 47 s for the T096 image) with no failures either way; under a minute is fast enough, and WiFi on keeps live progress. History: **resolved as an option:** config `wifi_off_dfu`, a per-request `wifi_off` override, and a UI checkbox, recorded in every run record. You'll compare on/off on the bench, and the shipped default comes from that. Your hypothesis is that nRF52 flash writes are the bottleneck, so it may not matter. Original notes:
   - The spec defaults to **true**, as you preferred: there is no live HTTP progress during the transfer; the LED and run record cover it.
   - On S3, software coexistence may make WiFi-on transfers reliable enough to keep live progress.
   - Plan: measure both in the M2 throughput matrix, then decide the default. Do you want the default fixed now regardless?

5. **A — App size fits 1.44 MB OTA slots on the 4 MB layout.**
   - Estimate: 1.0–1.2 MB for WiFi + NimBLE (central + peripheral) + httpd + mDNS + UI.
   - If it's over budget, fallbacks in order: (a) drop mDNS, (b) make Improv BLE a separate build flavour, (c) treat 4 MB as "no self-OTA" (one app slot), (d) raise the floor to 8 MB.
   - *Your call needed only if (c) or (d) becomes necessary.*

6. ~~**Q — Which Feather ESP32-S3, and its pins?**~~ **Answered:** the 4 MB flash / 2 MB PSRAM version (#5477). PSRAM is now required.
   - The pins are verified from Adafruit's arduino-esp32 and CircuitPython board files (SPEC §4).
   - Feather S3: NeoPixel GPIO33, power GPIO21, red LED GPIO13, BOOT GPIO0.
   - Feather V2: NeoPixel GPIO0, power GPIO2, red LED GPIO13, button GPIO38.
   - learn.adafruit.com isn't reachable from the build session, so the pinout page itself wasn't read.

7. **A — The DIS Firmware Revision string is available in the bootloader on both entry paths.**
   - DFU32 uses it to classify the bootloader and cross-check `sd_req` before START.
   - If it's missing on the 0xB1 path, classification falls back to `unknown` (warn), and the `SD_REQ_MISMATCH` precheck can only run on B2.
   - *Impact:* safety-rail coverage, not architecture.

8. **B — Erase time with the radio active (upstream).**
   - Source estimate is about 85–90 ms/page, so about 17–18 s for 800 KB. The START timeout is 60 s.
   - *Impact:* only timeout tuning.

9. **B — PRN default (8) and msys mbuf pool sizing.**
   - ESPHome claims a bootloader OOM above 8 unacknowledged packets. The MeshCore FAQ suggests 8–10.
   - *Impact:* throughput tuning. `CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT` will be tuned to whatever PRN × fragments needs.

10. **Q — A second `start ota` while already in OTA mode is unverified (it calls `Bluefruit.begin` twice).**
    - DFU32 doesn't care. But if your habit is to "run it again to be sure", we should check that it doesn't hang the repeater.
    - *Impact:* operator docs only.

11. **A — Improv implementation: use `improv-wifi/sdk-cpp`** (SPEC §4.1), not an in-tree protocol implementation. DFU32 writes only the transports: NimBLE GATT in M4, the console port in M5. Confirm its IDF fit when it's vendored in M4.

12. **A — No HTTPS in v1.**
    - `CONFIG_ESP_HTTP_CLIENT_ENABLE_HTTPS=n` saves roughly 100+ KB.
    - If your artifact server will only serve HTTPS (e.g. GitHub release URLs directly), this flips. `dfu32-meshcore-fetch` exists so your own server mirrors the artifacts over HTTP.

13. **A — The repeater app's BLE address is random static (the FICR default) and stable across reboots.**
    - The scan picker captures the type either way. If an app ever used a resolvable private address, MAC matching would break. Not the case for MeshCore, whose BLE is only on during OTA.

14. **Q (later) — Auto-trigger via wire.** You chose manual. If unattended flashing becomes interesting later, the options are UART to the repeater's `Serial1` (MeshCore doesn't use it today, so it would need firmware support) or USB host to its CDC port (needs an S3 USB-host-capable board and a cable).

15. **Live BLE signal monitor (SPEC §10.4): to check once it is built.**
    - **B: stopping an active scan.** The monitor never stops an active window early (the esp-nimble-cpp 2.6.0 crash). Confirm on the bench that a preemption during a passive window is clean, and measure what the 2 s active windows cost in job start latency. If stopping an active scan turns out to be safe after all, preemption can be immediate.
    - **B: bar thresholds.** −60/−70/−80/−90 dBm are a guess. Calibrate them against flash success and throughput at a few distances (the M2 throughput matrix is a good place), on both the S3 and the classic ESP32.
    - **B: scanning with WiFi up on a classic ESP32.** A continuous scan relies on software coex. Check that HTTP stays usable on the Feather V2 while the monitor runs.
    - **A: LRU purge.** `lru_purge_enable` lets the server close the least recently used socket when it runs out, which may be a stream. The UI reconnects; if it happens in practice, lower the stream limit or raise `max_open_sockets`.
    - **B: names.** Scan-response-only names arrive only in active windows. The spec reduces the gap with an active window at the start of every session and resume, 8 s passive windows while a visible entry is nameless, and a 128-entry name cache that outlives the table. Devices first seen during a job's passive scan are still nameless until the job ends. This is a real cost for picking a target, not an assumption; measure on the bench how long a new device stays nameless, with and without a job running.

16. **SSH console (SPEC §10.5): to settle in the proof of concept or before release.**
    - ~~**Q: post-quantum key exchange.**~~ **Decided (2026-11): off for now.** The first pass offers only Curve25519, so OpenSSH 10.1 and later warn on every connection that it isn't post-quantum. Turning on libssh's `mlkem768x25519-sha256` (`CONFIG_LIBSSH_MLKEM`) costs about 80 KB of flash, which the 8 MB boards can spare, and about 40 KB more stack on the `sshd` task, which is the real cost: internal RAM is tightest on the classic ESP32 boards. Options: leave it off and document how to silence the warning; turn it on for the S3 and C5 boards only; or find out whether the stack can live in PSRAM (the task also writes NVS when it makes the host key, which a PSRAM stack doesn't allow, so that would move to another task).
    - ~~**A: per-task stdout.**~~ **Answered from the IDF 6.1 source:** IDF 6.1 uses picolibc, whose `stdout` is one global, so per-task stdout isn't available; `main/console.cpp` writes through a thread-local stream instead (the "per-task writer" below, done in the PoC). Original note: the spec assumed the `ssh_cmd` task can have its own stdout while the serial REPL keeps the real one. The libssh port's example swaps the global stdout instead. If IDF 6.1's C library can't do it per task, console output needs a per-task writer in place of `printf` (a mechanical change across `main/console.cpp`, about 1,300 lines).
    - ~~**A: `esp_console_run` shares a static line buffer.**~~ **Answered: it does** (`s_tmp_line_buf`). Original note: if it does, the SSH path must not call it (the spec dispatches through DFU32's own table either way); if it doesn't, the serial REPL can stay on it unchanged.
    - **B: internal RAM on the classic ESP32** (Feather V2, QuinLED) with a session open (libssh's small allocations go to internal RAM below `SPIRAM_MALLOC_ALWAYSINTERNAL`), the `sshd` and `ssh_cmd` stacks, and a BLE flash running with WiFi kept on. If it is too tight, the fallback is to leave SSH off on the classic ESP32 profiles.
    - **Q: `wifi` over SSH.** The first pass refuses `wifi <ssid>` and `wifi forget` over SSH, because a wrong network strands the session. A later pass could run the join as the same rollback attempt the web UI uses (`PUT /api/v1/wifi`, §9.5) instead.
    - **Q (later): SFTP/SCP.** Left out of the first pass. When it comes back: libssh's SFTP server sources (not compiled by the port today) and a small virtual filesystem, for example `put app.bin` and `app.dat` to stage an image, `get` for run logs. `scp` then works too, since OpenSSH 9.0 runs it over SFTP.
    - **Q (later): more than one key.** One key for now; a list would be `ssh_key0`…`ssh_keyN` like the targets.
