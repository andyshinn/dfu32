# Milestone plan

Each milestone ends with something demonstrable on the bench.

**Bench kit:**
- Feather ESP32-S3 #5477 (4 MB flash / 2 MB PSRAM) running DFU32
- XIAO nRF52840 with the OTAFIX bootloader and a MeshCore repeater build (sacrificial). Match the production repeaters: OTAFIX 2.2 (`0.9.2-OTAFIX2.2-BP1.3`) or newer.
- A PC on the XIAO's USB CDC port for `start ota` and `ver`, and for UF2 recovery

## M0: Skeleton (½ day)

- IDF v6.1 project, `sdkconfig.defaults` plus the `feather_esp32s3` / `feather_esp32_v2` / `esp32s3_n16r8` / `rak11200_rak19007` / `quinled_esp32` / `xiao_esp32s3` / `xiao_esp32c5` profiles, `partitions/4mb.csv` and `8mb.csv`.
- `idf_component.yml` with `esp-nimble-cpp` pinned to 2.6.0.
- GitHub Actions: build esp32s3 + esp32, enforce the app size budget (fail above 1.30 MB on the 4 MB profile), run host unit tests.
- `components/dfu_proto` with CRC16, the `.dat` parser, the chunk planner and host tests (§14.1 subset).
- **Done when:** CI is green and the host tests pass.
- **Status:** implemented.
  - Host tests pass on GCC 13 and Clang. They include CRC16 checks against four real MeshCore v1.18.0 images.
  - The partition and size-budget scripts are tested.
  - The firmware build is verified by CI and on the developer's machine, not in the authoring environment (no ESP-IDF toolchain there).
  - Beyond the plan, `dfu_proto` also gained the Control Point encoders and notification decoder that M1 needs.

## M1: Smallest end-to-end proof: flash one known-good image (2–3 days)

The goal is to prove the BLE protocol path and nothing else. No WiFi, no HTTP, no UI.
- `tools/dfu32_stage_image.py`: takes a MeshCore DFU `.zip` (or `.bin` + `.dat`), validates it, and writes a staging-partition image (§8 header + bin). Flash it with esptool or `parttool.py`.
- Firmware: NimBLE central plus a **USB-serial bench console**. This replaces the planned BOOT-button trigger, because it gives a safer and more useful test tool. Commands:
  - `target <MAC>`: store the repeater's app MAC.
  - `scan`: list advertisers.
  - `staged`: show and verify the staged image (SHA-256, `.dat`, CRC16, prechecks).
  - `probe`: the non-destructive link test. It finds the target (MAC or MAC+1), does the buttonless jump, and reads Version, DIS, MTU and PHY. It reports the packet size, then sends SYS_RESET. It never sends START.
  - `flash --yes`: one full attempt. The SD requirement is checked before START. The transfer runs START → INIT → PRN → RECEIVE → stream → VALIDATE → ACTIVATE (PRN 8 by default then, 4 now; `--prn`, `--packet` and `--settle` are tunable). It sends SYS_RESET after a failure.
  - `blreset`: send SYS_RESET to a bootloader left mid-session.
- Transfer logic lives in `dfu_proto::run_transfer()` behind an `ITransport` interface. It is host-tested against a simulated bootloader (`test/host/fake_bootloader.hpp`).
- Everything is logged, including MTU, packet size, DIS string, per-phase timings and throughput.
- **Done when:** on the XIAO you run `start ota`, run `flash --yes` on the Feather, the repeater reboots, and `ver` shows the flashed version. Done three times in a row.
- **Also answers:** open questions 1, 7 and 8 (run `probe` first), and an initial throughput number. Based on these, update SPEC §5/§6 defaults.
- **Status:** **first end-to-end flash succeeded on 2026-11-04.** A Feather V2 flashed a Heltec T096 on OTAFIX 2.3 with a 413,680 B MeshCore repeater image in 53 s (stream 9.2 kB/s), and `ver` confirmed it. Runs 2 and 3 (PRN 16 and 30) also succeeded, so the **"three in a row" criterion is met**. Throughput was 9.2 / 9.8 / 10.2 kB/s. Connection-interval tuning continues into M2. See [BENCH.md](BENCH.md).
  - Host tests pass (48 C++ tests, 10 Python), including the transfer engine against the simulated bootloader.
  - The firmware build is verified by CI.

## M2: Robust DFU client (3–4 days)

- The full client FSM (§6.4): every response check, a per-op timeout, PRN byte-count verification, ENOMEM back-pressure handling, and the `.len ≤ mtu−3` assertion.
- Recovery (§6.5): SYS_RESET, MAC+1 re-scan, backoff, configurable attempts. Bootloader classification and the `SD_REQ_MISMATCH` precheck before START.
- All §7.2 prechecks. The `job_active` NVS flag and `ABORTED_BY_REBOOT` detection.
- The `runlog` partition and run records; the log ring.
- Mock-transport state machine tests on the host (§14.1).
- *Optional, recommended:* the `test/fakeboot` fixture on the Feather V2 (§14.3).
- **Bench:**
  - link drop mid-transfer leads to automatic recovery and success;
  - power cut mid-transfer, then reflash from staging;
  - bad `.dat` / SD mismatch is refused before START;
  - the throughput matrix (PRN × MTU × PHY). WiFi on vs off is compared in M3, once WiFi exists.
- **Done when:** the §14.4 failure rows that don't need networking all pass, and the run records show the right error codes.
- **Split into two PRs:**
  - **M2a, robust flashing:**
    - retries with SYS_RESET between attempts;
    - backoff that degrades after overruns (from the M1 bench findings);
    - PRN cap of 8, stale-session recovery, target-gone detection;
    - `flash --attempts N`;
    - the retry policy is pure, host-tested logic (`dfu_proto/retry.hpp`).
  - **M2b, observability:**
    - run records in `runlog`, the log ring, `job_active` reboot detection;
    - `runs`, `run N` and `logs` console commands;
    - the transfer wakes immediately on disconnect, instead of waiting out the receipt timeout (about 3 s saved per failed attempt).

    The pure parts (`LogRing`, slot codec, ring rotation, JSON) are host-tested in `components/runlog`.

## M3: Networking & API (3–4 days)

- `net_mgr`: WiFi STA, mDNS, SNTP, stop/restore, and the run deadline + restore verification (§7.3). Improv Serial moved to M5, with the browser installer: it shares the console port with the REPL and is only useful from the installer page.
- `fetcher` + `manifest`: HTTP fetch into staging with streaming SHA-256 and read-back verification.
- Orchestrator job FSM (§7): check / stage / flash (arm, then wait) / abort.
- `api`: claim, token auth, status, targets, runs, logs, staging, **BLE scan** endpoint, system reboot/rotate.
- `tools/dfu32-pack` (zip → bin/dat/manifest.json).
- **Bench:**
  - happy path driven by `curl` from the PC;
  - bad hash;
  - wrong board;
  - arm timeout;
  - WiFi-restore watchdog (debug fault endpoint);
  - an offline re-flash from staging with the AP off;
  - **WiFi on vs off during the transfer** (`wifi_off` per request): at least 5 runs each, comparing rate, PRN timeouts and failures in the run records. This sets the shipped `wifi_off_dfu` default. **Done 2026-11-07:** WiFi stays on by default (47 s vs 39 s, no failures either way).
- **Done when:** a full flash is done end to end using only HTTP calls and `start ota` sent **remotely over LoRa** from a companion app.
- **Split into two PRs:**
  - **M3a, fetch and stage (implemented):**
    - `components/net`: WiFi STA (credentials in the IDF WiFi NVS), reconnect with backoff, mDNS `dfu32-xxxx.local`, SNTP, and `stop()`/`restore()` for the handover;
    - `components/fetch`: HTTP GET with redirects, manifest fetch, the `.dat` before anything is erased, then the `.bin` streamed into staging;
    - `components/dfu32_core` (pure, host-tested): a thin wrapper over `espressif/cjson`, URL resolution, manifest parse and validation, §7.2 prechecks, the staging writer (lazy sector erase, read-back, header last) and target-config validation;
    - `components/config`: target settings as one atomic NVS record (`tgt0`), reading an M1 target until the first save;
    - console: `wifi`, `target board|url|id|maxapp|clear`, `check`, `stage`;
    - `tools/dfu32_pack.py`, with a golden manifest shared with the C++ tests.
  - **M3b, orchestrator and API (implemented; benched 2026-11-07 with `tools/dfu32_bench.py`):**
    - `components/job`: one job at a time on its own task (stage, or flash = arm then wait); a device-wide lease so the console and the API's scan can't collide with a job (`409 Busy`);
    - radio handover: WiFi stays up while fetching and waiting, and stops only once the target is seen (per request `wifi_off`, default config `wifi_off_dfu`);
    - SPEC §7.3 layers: the run deadline (`esp_timer`, `DEADLINE_EXCEEDED`), a stall watchdog fed by heartbeats from every blocking BLE wait (reboots after 30 s of silence), restore verification (retry once, then reboot), the `job_active` marker;
    - `components/api`: the §10.1 endpoints on `esp_http_server`, bearer token, set by `POST /claim` (only its SHA-256 in NVS; optional since the token became opt-in, SPEC §9.3), constant-time compare, the 5-failure throttle, mDNS `_http._tcp`; fault injection behind `CONFIG_DFU32_DEBUG_ENDPOINTS`;
    - pure, host-tested parts in `dfu32_core`: the job state machine and request parsing, route matching, base64url, the auth throttle, device settings, per-target tuning knobs, scan hints;
    - run records gain `target_id`, `trigger`, `source` and `started_unix`;
    - console: `job [abort]`, `token [rotate|clear]`.

    The bench checklist is in [BENCH.md §6](BENCH.md#6-over-the-http-api-m3b).

## M4: UI, provisioning & polish (4–5 days)

- Web UI: status, target form with the **scan picker**, runs, logs, system. `GET /` always works, because that's where an Improv redirect lands; with no token set it opens straight to Status.
- Improv core plus Improv BLE (only while unprovisioned), built on `improv-wifi/sdk-cpp` (SPEC §4.1, §9.2). Keep the core separate from the transport so M5 can add Improv Serial without changing it:
  - takes the WiFi settings, saves them with `net::set_credentials`, waits for the connection (with a timeout), then reports provisioned with the redirect URL `http://<ip>/`, or reports an error;
  - answers device info with `DFU32`, the firmware version, the chip (since M5 with the board profile: `ESP32-S3 / feather_esp32s3`) and the hostname.
- The button (clear the API token / factory reset) and the LED states, built on `espressif/button` and `espressif/led_indicator` + `led_strip` (SPEC §4.1) rather than local code.
- DFU32 self-OTA upload with rollback (`esp_ota_mark_app_valid_cancel_rollback` once WiFi and HTTP are up).
- Firmware version from the git tag: CI checks out full history (`fetch-depth: 0`) so `git describe` gives `v0.4.0` rather than a bare hash. The same string shows in `/api/v1/status`, the UI, Improv device info and, in M5, the installer manifests.
- `docs/RECOVERY.md` and `docs/OPERATOR.md` (MeshCore walkthrough, including remote `start ota`).
- **Done when:** a Feather flashed with `idf.py` joins WiFi over Improv BLE (for example from Home Assistant or Chrome) and then completes a repeater flash using only the web UI.
- **Split into two PRs:**
  - **M4a, provisioning and device (implemented, awaiting bench):**
    - `components/improv`: a transport-agnostic Improv core (WiFi settings, identify, device info; pure and host-tested) over the vendored `improv-wifi/sdk-cpp` 1.2.7, plus the Improv BLE transport (NimBLE GATT server, advertising with Improv service data). Open while no network is stored, for 5 minutes after a 2 s button press, or with `improv start`; it holds the BLE lease while open. A failed attempt puts the previous network back;
    - `components/indicator`: NeoPixel and red-LED patterns with `espressif/led_indicator` on `led_strip`, and the button with `espressif/button` (release after 2 s = Improv, 5 s = clear the API token, 15 s = factory reset, with amber feedback while held). Pattern choice and hold timing are pure and host-tested;
    - firmware version from `git describe` (CI checks out full history);
    - console: `improv [start|stop]`.
  - **M4b, web UI and self-OTA (implemented, awaiting bench):**
    - the web UI in one vanilla HTML file (`components/api/ui/index.html`): a sign-in screen (only while a token is set; the claim screen was dropped when the token became optional), Status (job, progress, Check / Stage / Flash / Abort, staged image), Target (form, tuning, BLE scan picker), Runs (history and detail with the log), Logs (live tail), System (settings, firmware upload, token on / rotate / off, reboot). Gzipped at build time by `tools/dfu32_ui.py`, about 10 KB of the 40 KB budget, checked in CI;
    - `POST /api/v1/system/ota`: checks chip, project and a new board tag in the image before writing (pure, host-tested), streams into the other slot, reboots; the new image confirms itself once WiFi and the API are up within 90 s, otherwise it rolls back;
    - `docs/OPERATOR.md` (MeshCore walkthrough, remote `start ota`) and `docs/RECOVERY.md`.

## M5: Browser installer (2–3 days)

A static page on GitHub Pages that flashes DFU32 over Web Serial and sets WiFi with Improv Serial in the same session. It needs a desktop browser with Web Serial (Chrome, Edge or Firefox 151+) and a USB cable, and no toolchain. Details in SPEC §9.4.

**Status:** everything below is implemented; the bench is next ([BENCH.md §10](BENCH.md#10-improv-serial-and-the-browser-installer-m5)).

- **Improv Serial in firmware** (implemented: `main/console_io.cpp`, `improv/serial_frame.hpp`, `improv/src/improv_serial.cpp`; SPEC §9.2), on the console port (USB-Serial-JTAG on the S3, UART0 at 115200 on the classic ESP32), using the M4 Improv core:
  - the REPL currently uses `esp_console_new_repl_stdio`, so linenoise owns stdin. Replace it with a small reader: frames that start with `IMPROV` go to the Improv parser, and everything else goes to the line editor and `esp_console_run`. Typing in a terminal must work as it does today;
  - resync as in SPEC §9.2: a partial header goes back to the line editor; after the header, a bad checksum, an oversized length or 250 ms of silence drops the frame. The framing state machine is pure and host-tested;
  - it starts early enough in boot to answer within ESP Web Tools' post-install wait (10 s by default);
  - it stays on after provisioning, so the page can recognise an installed DFU32 and offer to change WiFi or open the device's page. USB access already allows this through the `wifi` console command.
- **`web/`**: `index.html` plus a little CSS. No framework and no build step.
  - The `<esp-web-install-button>` comes from ESP Web Tools, pinned to an exact version.
  - A board picker sets the button's `manifest`. One manifest can't serve every board, because the Feather S3, the N16R8 and the XIAO ESP32S3 are all `ESP32-S3`.
  - With no board chosen, the button ("Connect device") still connects with a board-less manifest. Improv device info reports the board (`ESP32-S3 / feather_esp32s3`), and the page fills in that board's builds, so an installed DFU32 can be updated and managed without picking its board.
  - The button's `unsupported` slot shows a message in browsers without Web Serial.
  - A warning next to the button: choosing "Erase device" removes WiFi, the token and the target.
  - Links to the README, `OPERATOR.md` and `RECOVERY.md`.
- **`tools/dfu32_web_manifest.py`** (with unit tests, like the other tools) writes `manifest-<board>.json` from a build's `flasher_args.json`:
  - one build per board: its `chipFamily`, plus the separate parts at their offsets (bootloader, partition table, otadata, app). Not the merged `.bin`: raw merging fills the gaps with `0xFF`, so updating from the page would wipe NVS (WiFi, token, target) and `runlog`;
  - `new_install_prompt_erase: true`, so a fresh install can start from blank flash;
  - `version` is the M4 firmware version string.
- **Partition baseline:** `tools/check_partitions.py` checks `nvs`, `runlog` and `staging` against a committed baseline, so a layout change that would break keep-settings updates can't land by accident (SPEC §9.4).
- **CI**: a `pages` job in `ci.yml` (details in SPEC §9.4):
  - runs on `push` to `main`, `release: published` and `workflow_dispatch`. Each run builds the firmware (a release run from the tag) and uses that run's artifacts;
  - deploys only for the latest stable release, never a pre-release or a patch to an older line, under a `pages` concurrency group;
  - pushes and manual runs don't deploy: after v0.5.1 the page serves releases only (a `main` deploy and a release of the same commit shared one Pages deployment name, so the release never went live; SPEC §9.4);
  - generates the manifests and copies `web/`, the parts and the manifests into one directory;
  - it publishes that directory with `actions/upload-pages-artifact` and `actions/deploy-pages`. The `.bin` files have to be served from Pages itself, because release-asset downloads don't send CORS headers;
  - it also attaches the merged `.bin` files to the release for esptool users, and the app-only `dfu32-<board>.bin` files for updating from the device's web UI;
  - one-time repo settings: Pages → Source → "GitHub Actions", and a `v*` tag rule in the `github-pages` environment's deployment branches and tags (by default it rejects tag refs).
- `THIRD_PARTY_NOTICES`, generated from `dependencies.lock`, ships on the page and with each release (moved here from M6, because this is the first milestone that publishes binaries). **Implemented:** `tools/dfu32_notices.py` (with tests) writes it from the lock files, the vendored Improv SDK and the pinned ESP Web Tools version, plus ESP-IDF's copyright list for the locked release. It is committed; CI fails when it is stale or a dependency has no license entry. The page links `THIRD_PARTY_NOTICES.txt`, and releases carry it.
- README: an "Install from your browser" link, and a note that the merged `.bin` is for fresh installs and resets settings.
- **Bench:**
  - from a manual `pages` deployment of `main`: Feather S3 (erased) and Feather V2: install, enter the SSID and passphrase, then "Visit device" opens the web UI;
  - a wrong passphrase shows the Improv error, and the retry works;
  - coming back with DFU32 installed: the page recognises it, and updating keeps WiFi, the token, the target and the staged image;
  - the console REPL still works in a terminal afterwards, including after a cut-off Improv frame;
  - after the first release is published, the page serves it. Publishing a pre-release leaves the page alone.
- **Done when:** someone else can go from a fresh Feather to a successful repeater flash using only the browser (moved here from M4).

## M6: v1.0 hardening (2 days)

- Soak test: 20 consecutive flashes with alternating versions, mixed with injected faults. Zero unrecovered failures on OTAFIX. **Runner ready:** `tools/dfu32_bench.py --soak 20` (check 6.1, [BENCH.md §7](BENCH.md#soak-m6)), tested against the simulator; awaiting the bench.
- Validate on the Feather V2 (classic ESP32, BLE 4.2) and an N16R8 DevKit.
- `tools/dfu32-meshcore-fetch` (release asset resolution through the GitHub API). **Implemented** as `tools/dfu32_meshcore_fetch.py`, with tests against a fake GitHub API.
- Fix defaults from the measurements (PRN, `wifi_off_dfu`, timeouts). Release builds with debug endpoints compiled out. Tag v1.0, which also publishes the installer page.

## Live BLE signal monitor (specified, scheduling open)

Specified in [SPEC §10.4](../SPEC.md#104-live-ble-signal-monitor-specified-not-yet-implemented). It can land before or after M6.

- `dfu32_core/ble_monitor.hpp`, pure and host-tested: the 64-slot table (eviction, the target pinned and never evicted, one pinned row fed by the app MAC and MAC+1), the 128-entry name cache, the time-weighted EMA, min/max, stale and drop ages, bars, the filters with their defaults and `all`, and the NDJSON line.
- `components/job`: a preemptible lease holder (`monitor`) that hands over to any other acquirer instead of causing a `409`, except target `PUT`/`DELETE`, which coexist with it; target changes re-pin the monitor; any credential change ends open streams: a token set (`POST /claim`), rotated, or cleared (over HTTP, on the console or with the button).
- `dfu_ble`: make the "DFU-looking advertisers" log hint in `note()` case-insensitive too, so it agrees with `classify_dfu`.
- `components/dfu_ble`: the monitor scan (2 s active / 28 s passive cycle, duplicate filter off, no NimBLE result list), viewer counting with the 10 s grace, and the job feed from `find_target`.
- `components/api`: `GET /api/v1/ble/monitor` (stream and `?once=1`) on its own task with async requests, at most 2 streams, 10 minutes each.
- UI: the Target view's scan section becomes the live list (filters in the browser, the target pinned with a sparkline, pause when hidden).
- Console: `monitor` (a refreshed table, `--plain`, the same filter switches).
- `docs/OPERATOR.md` (using it to place the box, and a Home Assistant `rest` sensor on `?once=1` polling every 10 s) and a bench check in `docs/BENCH.md`.
- **Done when:** with a repeater in `start ota` mode, the UI, `curl -N` and the console all show it with live RSSI; moving it shows in the smoothed value within a few seconds; starting a flash from another tab takes the radio at once, and the monitor shows the job's scan, then resumes after the run.

## Multiple targets (implemented, awaiting bench)

Moved up from the post-v1 list: DFU32 remembers several repeaters, so their MACs don't have to be copied from `start ota` each time. SPEC §9.1, §10.1, §10.2.

- `DFU32_MAX_TARGETS` defaults to 5 (1–10). Each target is one JSON record in its own NVS slot (`tgt0`..`tgt9`), so a save is still one atomic write; `tgt_def` names the default. A single-target build's `tgt0` (or an M1 target) loads as slot 0 unchanged.
- `dfu32_core/target_table.hpp`, pure and host-tested: slots, the cap, the default (the first target, or the one named; deleting it moves it to the first remaining one) and the NVS writes each change needs.
- One shared staging slot, not one per target. Staging for one target replaces another's image; the staged image is re-checked (size, board) against whichever target flashes it.
- API: `GET /targets` lists all with the default and `max_targets`; `PUT` to a new id creates a target (`409 TARGET_LIMIT` when full) and takes `"default": true`; `POST /targets/{id}/default`; `/status` lists every target with `default` and `default_target`; `POST /staging` takes `target=<id>`; `matches_target` names any matching target. The old rule that an id-less console target adopts the first id it is `PUT` under is gone: it is just the target `target`.
- Console: commands act on the default target; `target list`, `target use <id>`, `target add <id> [<MAC>]`, `target delete <id>`.
- UI: a selected target (remembered per browser, else the default), a picker on Status and Runs, and on Target a list with **Edit**, **Make default** and **Add target**.
- Bench tools: `fake_dfu32` models several targets; `runner.ensure_target` treats `TARGET_LIMIT` as "full".

## SSH console (specified, scheduling open)

Specified in [SPEC §10.5](../SPEC.md#105-ssh-console-specified-not-yet-implemented): the serial console's commands over SSH, on the 8 MB+ boards only, off by default. No SFTP/SCP in the first pass.

- **Step 1, proof of concept (gate).** Before anything else, check the items listed under "To confirm in the proof of concept" in SPEC §10.5.13:
  - `david-cermak/libssh` 0.12.2 builds on IDF 6.1 with DFU32's mbedTLS configuration and logs in from OpenSSH 10;
  - the real size (`size-components`) on `xiao_esp32s3` and `feather_esp32_v2`;
  - per-task stdout on IDF 6.1's C library;
  - whether `esp_console_run` shares a static buffer;
  - the disconnect sent to a second connection before key exchange;
  - internal heap and stack on a classic ESP32.

  Put the numbers in SPEC §10.5.2 and §12.2.

  **Status (2026-11-29): builds on all seven boards; waiting on the bench.** Sizes are in SPEC §10.5.2 (`xiao_esp32s3` 1,574,336 B, 50% of its slot; libssh 223 KB; the 4 MB images +336 B). Per-task stdout and `esp_console_run` were answered from the IDF 6.1 source (picolibc: commands now write through a thread-local stream; `esp_console_run`'s buffer is static, so SSH has its own dispatch). The PoC (`components/sshd`) builds what the bench needs: login by key or token, shell and exec, the second-connection refusal, and heap and stack figures logged at every session end. The bench checks are in [BENCH.md §12](BENCH.md#12-ssh-console-proof-of-concept-spec-105).
- **Step 2, implementation:**
  - `dfu32_core/ssh.hpp`, pure and host-tested: settings and their validation, authorized-key parsing and normalisation, SHA256 fingerprints, the listening rule and the methods offered, `ssh::parse_command`, exit status mapping;
  - `dfu32_core/line_editor.hpp`, pure and host-tested: the SSH shell's line editor (history, Tab completion, escape sequences split across reads);
  - `components/sshd`: the listener and libssh event loop (`sshd` task), host key generation and storage, the algorithm lists, publickey and token-password auth with the shared throttle, one session, the 30 s login limit, keepalive, the 30 min idle limit, the command task (`ssh_cmd`) with the VFS stdout bridge, following the log ring while a command runs, Ctrl+C, and commands that carry on after a disconnect;
  - `components/config`: the `ssh_*` keys; `components/net`: mDNS `_ssh._tcp`;
  - `main/console.cpp`: DFU32's own command table for SSH dispatch, per-console state (live logs, the log toggle, `AbortOnCtrlC`'s input), the `ssh` command, the line limit raised to 1024 and the input buffer to 2048, and `wifi` join and `forget` refused over SSH;
  - `components/api`: the `ssh_*` fields of `/config`, `device.ssh` in `/status`, `POST /system/ssh/hostkey`, and ending sessions when the token changes;
  - UI: the System view's SSH section;
  - build: `Kconfig` `DFU32_SSH`, `sdkconfig.ssh`, the 8 MB+ profiles turn it on, and `THIRD_PARTY_NOTICES` with libssh (LGPL-2.1) and `sock_utils`;
  - docs: `docs/OPERATOR.md` (turning it on, adding a key, checking the host key fingerprint, `-t` for commands to abort, `ssh-keygen -R` after a factory reset) and a bench section in `docs/BENCH.md`.
- **Done when:** on a Feather V2 and a XIAO ESP32S3:
  - an operator adds a key in the web UI and turns SSH on, then logs in from OpenSSH and stages and flashes a repeater from the SSH shell, with progress shown and Ctrl+C working before START;
  - `ssh dfu32@<host> 'runs'` works from a script with the right exit status;
  - the 4 MB images are no bigger than before.

## Later (post-v1, in rough priority order)

1. MQTT + Home Assistant discovery (`update` entity, progress, Flash button), with `espressif/mqtt`.
2. Ed25519-signed manifests (backward-compatible `sig` field), verified with `espressif/libsodium`.
3. On-device raw DFU `.zip` ingestion with miniz on 8 MB+ profiles.
4. Optional wired trigger plugin (UART / USB host) for unattended updates.
5. Optional HTTPS fetch (`DFU32_HTTPS`) with the IDF cert bundle.
