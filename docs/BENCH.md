# Bench guide (M1–M5, access point)

This guide covers bench-testing on your desk: build DFU32, stage an image (over WiFi since M3a, from the browser over USB, or from the PC with esptool), then probe and flash an nRF52 repeater over BLE.

**You need:**
- a Feather ESP32-S3 (or another supported board) on USB;
- the repeater on USB to your computer, for `start ota` and `ver`;
- the MeshCore DFU `.zip` for that repeater.

Ideally the repeater is a sacrificial board on the OTAFIX bootloader. `flash` erases its app, and an OTAFIX board recovers over BLE if a flash fails.

## 1. Build and flash DFU32

Activate your ESP-IDF 6.1 environment first. Then build:

```bash
idf.py --preset feather_esp32s3 build
```

Then flash and open the monitor (use your own port):

```bash
idf.py --preset feather_esp32s3 -p /dev/cu.usbmodem1101 flash monitor
```

The monitor shows the boot banner, "layout self-check OK", the NimBLE address, and a `dfu32>` prompt. Type `help` to list the commands.

Once the prompt is up, log lines no longer reach the console, so they don't land in the middle of what you type. They are still shown while a command runs (`flash` and `probe` report their progress as log lines), and they always go into the log ring: `logs` prints the recent ones. `logs on` shows them live at the prompt too, and `logs off` hides them again. The choice is stored, so it survives a reboot; a new or factory-reset device starts with it off (`DFU32_CONSOLE_LOG` changes that default; the bench build, `sdkconfig.debug`, has it on). Several checks below watch for log lines such as "new firmware confirmed": run `logs on` first.

### Or flash a CI build from macOS

Each CI run uploads a `dfu32-<board>` artifact. Its `dfu32-<board>-merged.bin` contains the bootloader, partition table, OTA data and app as one image, written at offset 0. Use esptool, from your activated IDF environment (`python -m esptool`) or a standalone install (`brew install esptool` or `pipx install esptool`).

1. Find the port: `ls /dev/cu.usbmodem*` (Feather S3, native USB) or `ls /dev/cu.usbserial* /dev/cu.wchusbserial*` (Feather V2, USB-UART bridge).
2. The first time only, erase the factory firmware (Adafruit ships TinyUF2/CircuitPython). This also clears NVS and staging:

   ```bash
   python -m esptool --port /dev/cu.usbmodem1101 erase-flash
   ```

3. Write the merged image:

   ```bash
   python -m esptool --port /dev/cu.usbmodem1101 --baud 460800 write-flash 0x0 dfu32-feather_esp32s3-merged.bin
   ```

   The merged image is contiguous from `0x0` to the end of the app, and the gaps between segments are filled with `0xFF`. **That includes NVS, so it erases your stored `target`.** The staging partition lies beyond the app, so the staged image survives.

**Updating DFU32 later:** write only the app, at its offset. NVS (target) and staging are kept:

| Layout | Boards | App offset |
|---|---|---|
| 4 MB | Feather S3 | `0x20000` |
| 8 MB | Feather V2, N16R8, QuinLED ESP32, XIAO ESP32S3, XIAO ESP32C5 | `0x30000` |

```bash
python -m esptool --port /dev/cu.usbserial-575E0522651 --baud 460800 write-flash 0x30000 build/feather_esp32_v2/dfu32.bin
```

If flashing fails right after "Changing baud rate", the USB-serial link can't sustain that speed. This is common on the Feather V2 with the macOS built-in driver (`/dev/cu.usbserial-*`). Retry with `--baud 115200`.

If esptool can't connect at all, the board isn't in download mode: hold **BOOT**, tap **RESET**, release BOOT, then retry. This is normal while the factory TinyUF2 firmware is still on the Feather S3. Tap RESET after flashing if the board doesn't restart on its own.

Open a serial terminal afterwards to get the `dfu32>` prompt, e.g. `idf.py -p PORT monitor` or `screen /dev/cu.usbmodem1101 115200`.

## 2. Find the repeater's MAC

On the repeater's serial console, or remotely as admin over LoRa, run:

```
start ota
```

It replies `OK - mac: XX:XX:XX:XX:XX:XX` and advertises as e.g. `RAK4631_OTA`. Store that MAC on DFU32:

```
dfu32> target XX:XX:XX:XX:XX:XX
```

To pick the repeater from a list instead, run `scan` and look for the `*_OTA` name.

## 3. Probe: the frame-size test (non-destructive)

With the repeater still in `start ota` mode:

```
dfu32> probe
```

`probe` connects and does the buttonless jump into the bootloader. It reports the bootloader's details:
- DIS firmware revision and model;
- bootloader class;
- ATT MTU and the packet size DFU32 will use;
- PHY.

Then it sends SYS_RESET, so the repeater reboots into its normal app. START is never sent and nothing is erased.

What to look for:
- **packet size 244**: the buttonless path keeps MTU 247 (the fast path; open question 1 answered).
- **packet size 20**: either the MTU stayed at 23, or the bootloader wasn't recognised. The "DIS firmware rev" line tells you which.
- The **DIS firmware rev** string, e.g. `0.9.2-OTAFIX2.2-BP1.3 s140 6.1.1`, confirms the bootloader classifier (open question 7).

Please paste the `PROBE OK` block back so the spec defaults can be updated.

Useful options:
- `probe --no-reset` leaves the repeater in its bootloader, for example to rerun `probe` against the bootloader directly. Run `blreset` afterwards, or power-cycle it.
- `probe --wait 120` scans for longer.

If the repeater doesn't come back after `probe`, power-cycle it. Nothing was erased.

## 4. Stage an image

### Over WiFi (M3a)

Package the release on your computer and serve it over plain HTTP:

```bash
python3 tools/dfu32_pack.py RAK_4631_repeater-v1.18.0-81dbae5.zip --board rak4631 --out site/rak4631
```

Or let `dfu32_meshcore_fetch.py` find and download the MeshCore release for you, then pack it the same way (`--latest repeater` instead of `--tag` takes the newest release; `--list` shows the nRF52 env names):

```bash
python3 tools/dfu32_meshcore_fetch.py --tag repeater-v1.18.0 --env RAK_4631_repeater --board rak4631 --out site/rak4631
```

```bash
python3 -m http.server -d site 8000
```

In the DFU32 monitor, join your WiFi network once (it's remembered across reboots, and it survives an app-only update but not a merged-bin flash), then tell the target where its manifest lives and which board it is:

```
dfu32> wifi MyNetwork MyPassword
dfu32> target board rak4631
dfu32> target url http://<your-computer-ip>:8000/rak4631/manifest.json
dfu32> check
dfu32> stage
dfu32> staged
```

- `wifi` on its own shows the IP, RSSI and the `dfu32-xxxx.local` name.
- `check` fetches the manifest and compares it with the target's board and the staged image. It writes nothing.
- `stage` downloads, verifies and stages the image. Run it again and it notices that the same image is already staged, re-verifies it and skips the download (`stage --force` downloads anyway).
- The `--board` you pack with must match `target board` (case-insensitive), or `stage` stops with `BOARD_MISMATCH` before anything is erased.

Worth trying on the bench:
- **Wrong board:** `target board heltec_t114`, then `stage`. Expect `BOARD_MISMATCH`, and `staged` still shows the old image.
- **Bad hash:** edit one character of `bin.sha256` in `manifest.json`, then `stage --force`. Expect `HASH_MISMATCH`. The old image is gone at this point, because the download had already started.
- **Wrong size:** append a byte to `firmware.bin`. Expect `SIZE_MISMATCH` before anything is erased, because the server's `Content-Length` disagrees with the manifest.
- **404:** point `target url` at a missing file. Expect `HTTP_ERROR: HTTP 404`.
- **WiFi drop:** turn the router's WiFi off and on again. `wifi` should show it reconnecting, with the backoff capped at 30 s.

### Uploaded to DFU32 over WiFi

No server needed: DFU32 takes the image from its web UI or the API. In the web UI, open **Image** and pick the DFU `.zip`; the browser unpacks and checks it, and **Stage** uploads it. Or from your computer:

```bash
python3 tools/dfu32_stage_image.py RAK_4631_repeater-v1.18.0-81dbae5.zip --upload dfu32-xxxx.local
```

If DFU32 requires a token, add `--token <token>` (or set `DFU32_TOKEN`). Both send `POST /api/v1/staging` with the `.bin` as the body and the `.dat`, version (from a MeshCore file name unless you give `--version`), optional `--board` and the `.bin`'s SHA-256 in the query. Afterwards `staged` should end with `result OK`, with `from upload:<zip name>` and an empty `target`. The image isn't tied to the target, and without `--board` DFU32 doesn't compare it with `target board`.

Worth trying on the bench:
- **Wrong .dat:** zip a `.dat` from another build with the `.bin`. The UI and the tool refuse it before uploading; with `curl` (below), DFU32 answers `422 DAT_CRC_MISMATCH` and nothing is staged.
- **Board check:** upload with `--board heltec_t114` while `target board` is `rak4631`, then flash from the staged image: expect `BOARD_MISMATCH` before the repeater is touched.
- **During a job:** start a flash, then upload. Expect `409 BUSY`, and the staged image is unchanged.
- **By hand**, from an unpacked zip:

  ```bash
  curl -X POST --data-binary @app.bin \
    "http://dfu32-xxxx.local/api/v1/staging?version=v1.18.0-81dbae5&dat=$(xxd -p app.dat | tr -d '\n')"
  ```

### From the browser over USB

On [dfu32.app](https://dfu32.app/), click **Connect device**, pick DFU32's port, then choose **Stage nRF52 image** and the DFU `.zip`. Check the version, then click **Stage**. The image carries no board, so DFU32 doesn't compare it with `target board`: picking the right zip is up to you. The page validates the package like `dfu32_stage_image.py`, finds the staging partition from the partition table, writes it and restarts DFU32. Quit any serial monitor first so the port is free. When DFU32 is back, `staged` should end with `result OK`.

If it stalls (for example at *Reading the partition table*), open the page as `https://dfu32.app/?trace=1` and stage again: esptool-js then logs every serial exchange to the browser console as `TRACE` lines, and the esptool-js log is printed (as a warning) when staging fails.

### From the PC with esptool

On your computer, build the staging image:

```bash
python3 tools/dfu32_stage_image.py RAK_4631_repeater-v1.18.0-81dbae5.zip --board rak4631 -o staging.img
```

The tool validates the image and prints the flash command. Quit the monitor (`Ctrl-]`) so the port is free, then write the image to the staging partition. For the 4 MB layout:

```bash
python -m esptool --port /dev/cu.usbmodem1101 write-flash 0x300000 staging.img
```

On the 8 MB layout (Feather V2, N16R8, QuinLED ESP32, XIAO ESP32S3, XIAO ESP32C5) the offset is `0x630000`.

Back in the monitor, check the image:

```
dfu32> staged
```

It should end with `result OK`.

## 5. Flash

1. Run `start ota` on the repeater again if it rebooted.
2. Run:

   ```
   dfu32> flash --yes
   ```

DFU32 waits up to 10 minutes for the target, enters the bootloader, checks the SoftDevice requirement, and streams the image. It prints:
- per-phase timings;
- throughput;
- `FLASH OK`, or the failure and whether the repeater's app was erased.

Afterwards, run `ver` on the repeater.

To cancel, press **Ctrl+C** (or Ctrl+D) in the console. `scan`, `probe` and `blreset` stop the same way, and so does an API job stopped with `POST /jobs/current/abort` or `job abort`.
- While DFU32 is still waiting for the target, or anywhere before START, the repeater's app is left untouched. If the repeater has already jumped into its bootloader, DFU32 sends SYS_RESET so it restarts the app (after a jump that can take up to 5 s more). If that fails, the abort message says so; run `blreset`.
- During the transfer, DFU32 stops before the next packet and sends SYS_RESET. The app is already erased by then; run `flash --yes` again (an OTAFIX bootloader waits in BLE OTA mode, usually at MAC+1).
- Once the last packet is sent, the flash finishes instead (a few seconds).
- A BLE connect already in progress finishes first (10 s at most).

An aborted flash is recorded as `FAILED` with failure kind `ABORTED`. `idf.py monitor` passes Ctrl+C to the board; exit the monitor with Ctrl+].

Tuning knobs:

| Option | Default | Use |
|---|---|---|
| `--prn N` | 4 | Packets per receipt (up to 8). Try 2 if transfers stall. The console's `flash` takes PRN, interval, attempts and settle from these flags only, never from the stored target's tuning knobs. |
| `--packet N` | automatic | Cap the packet size, e.g. `--packet 20` to compare throughput. |
| `--interval MS` | 30 ms | Request a fixed BLE connection interval. Shorter means more packets per second, but **on OTAFIX, 11.25 ms and below overrun the bootloader** (see results). `probe` takes it too, and both report the interval actually negotiated. |
| `--settle MS` | 500 | Delay between START and the size packet. |
| `--attempts N` | 3 | Total attempts (1–10). After a stream overrun or link loss, the next attempt uses a 30 ms interval (if it was shorter), then halves PRN. |
| `--force-prn` | off | Allow PRN above 8. It overruns OTAFIX at fast intervals. |
| `--wait S` | 600 | How long to wait for the target. |
| `--wifi on\|off` | on | WiFi stays up during the flash (SPEC §7.1). `--wifi off` stops it for the transfer and restores it afterwards. The run record's `wifi_off` shows which was used. |

## 6. Over the HTTP API (M3b)

Everything above can be done with `curl` from the PC. DFU32 answers on `http://dfu32-xxxx.local/` (the name is in the boot log and in `wifi`); use the IP if your OS doesn't resolve `.local`. Set a shell variable first:

```bash
DFU=http://dfu32-xxxx.local/api/v1
```

**Turn on the token** (optional: with none set, the calls below also work without `-H "Authorization: …"`). The token is shown only this time; DFU32 keeps just its SHA-256. If you lose it, `token rotate` on the console prints a new one (`token clear` turns it off).

```bash
curl -s -X POST $DFU/claim
```

```bash
TOKEN=<token from the reply>
```

Every other call sends `-H "Authorization: Bearer $TOKEN"`. `GET /status` works without it.

**Set up the target** (a `PUT` to a new id creates a target, up to `DFU32_MAX_TARGETS`; add `"default":true` to make it the default):

```bash
curl -s -X PUT $DFU/targets/t096 -H "Authorization: Bearer $TOKEN" -d '{"name":"Bench T096","board":"heltec_t096","mac":"F4:1C:36:A7:33:95","manifest_url":"http://<pc-ip>:8000/t096/manifest.json"}'
```

Tuning knobs go in the same record: `prn` (1–8, default 4), `interval_ms` (15–100, default 30), `max_attempts` (1–10), `arm_timeout_s` (10–3600), `start_settle_ms`, `prn_timeout_ms`, `max_app_size`.

**Check, stage, flash:**

```bash
curl -s -X POST $DFU/targets/t096/check -H "Authorization: Bearer $TOKEN"
```

```bash
curl -s -X POST $DFU/targets/t096/flash -H "Authorization: Bearer $TOKEN" -d '{"wifi_off":true}'
```

The flash call returns `202` straight away and the job runs on its own: it fetches (or reuses) the image, verifies it, and arms (`AWAITING_TARGET`). Now send `start ota` to the repeater, over USB or **remotely over LoRa from the companion app** (that's the M3b "done when"). Poll the job:

```bash
watch -n1 "curl -s $DFU/status"
```

With `"wifi_off":true` the API goes quiet from the moment the target is seen until WiFi is back (about a minute for the T096 image). With `"wifi_off":false` `status` shows the live phase, bytes and rate. Body fields, all optional: `source` (`manifest` or `staged`), `arm_timeout_s`, `wifi_off` (default: config `wifi_off_dfu`).

Other calls:

| Call | What it does |
|---|---|
| `POST /targets/t096/stage` | Stage without arming (`{"force":true}` re-downloads). Async; poll `status`. |
| `POST /jobs/current/abort` | Stop the job. During the transfer this leaves the target erased (the reply says so); flash again with `{"source":"staged"}`. |
| `GET /targets/t096/runs` · `GET /runs/7` | Run records; the second includes the log. |
| `GET /staging` (`?verify=1` re-hashes) · `DELETE /staging` | The staged image. |
| `POST /ble/scan` with `{"duration_s":10,"dfu_only":true}` | Advertisers, strongest first, with `dfu` and `matches_target` hints. Run `start ota` first. |
| `GET /logs` then `GET /logs?since=<next>` | Live log tail. |
| `GET /config` · `PUT /config` | `hostname`, `ntp_server` (both need a reboot), `wifi_off_dfu`, `dfu_deadline_max_s`. |
| `POST /system/reboot` · `POST /system/token/rotate` · `POST /system/token/clear` | |

The console's `job` shows the same state as `status`; `job abort` aborts.

### M3b bench checklist

`tools/dfu32_bench.py` runs this whole list for you; see [§7](#7-automated-bench-run).

- **Happy path with curl only:** claim, PUT target, flash, `start ota` from the companion app, `status` ends `SUCCEEDED`; `GET /targets/t096` shows `last_ok_version`.
- **Bad hash:** edit `bin.sha256` in the manifest, `POST /stage` with `{"force":true}`. `status` ends `FAILED` with `HASH_MISMATCH`.
- **Wrong board:** `PUT` the target with `"board":"rak4631"`, then flash. `FAILED`, `BOARD_MISMATCH` (from the manifest, or from the staged header with `"source":"staged"` when that header names a board), and the repeater is never touched.
- **Arm timeout:** flash with `{"arm_timeout_s":30}` and don't run `start ota`. `FAILED`, `TARGET_NOT_FOUND`, with a run record.
- **Busy:** while a job runs, a second `flash`, `stage`, `ble/scan` or target `PUT` gets `409`; so does the console's `scan`.
- **Abort while armed:** `POST /jobs/current/abort` during `AWAITING_TARGET`: `FAILED`, `ABORTED`, target untouched.
- **Offline re-flash from staging:** stage while the router is up, start a flash with `{"source":"staged"}`, then switch the router's WiFi off and run `start ota`. Follow it on the console with `job`. It must succeed without the network. Because WiFi was already down when the target was seen, DFU32 doesn't insist on reconnecting afterwards (no reboot); `status` answers again once the router is back.
- **Restore watchdog and run deadline** (needs the debug build: the `dfu32-<board>-debug` CI artifact, or `idf.py --preset <profile> -B build/<profile>-debug -DDFU32_DEBUG_ENDPOINTS=ON build`; never ship it):
  - `POST /debug/fault` `{"restore_fail":true}`, then flash with `"wifi_off":true`. After the transfer, DFU32 restarts WiFi and counts the restore as failed (the fault stands for a dead radio), retries once, then reboots. Each wait ends as soon as WiFi reconnects (60 s at most), so on a working network this takes seconds, not minutes. The run record is already written and WiFi comes back after the reboot.
  - `{"deadline_s":20}`: the run is aborted 20 s after the target is seen, recorded as `DEADLINE_EXCEEDED`, and WiFi is restored.
  - `{"stall_s":40}`: the DFU task blocks without a heartbeat; the stall watchdog reboots after about 30 s and the next boot records `ABORTED_BY_REBOOT`.
- **Router gone during the transfer** (normal build, SPEC §7.3 layer 4): flash with `"wifi_off":true` and switch the router's WiFi off once the transfer starts. After the transfer DFU32 waits up to 60 s for WiFi, tries once more, then logs a warning that the home network is gone but the radio works, and keeps running (no reboot). With AP mode on, its access point is up by then and a phone on it stays connected. WiFi comes back by itself once the router does.
- **WiFi on vs off:** at least 5 runs each with `"wifi_off":true` and `false`. Compare `rate_x10_kBps`, attempts and failures in `GET /targets/t096/runs`. Done 2026-11-07 (results below): WiFi off is about 20% faster, but both finish in under a minute with no failures, so `wifi_off_dfu` defaults to off (WiFi stays on).

## 7. Automated bench run

`tools/dfu32_bench.py` runs the §6 checklist (all but the offline re-flash, which needs the router switched off), plus the M2b run-record checks, from your computer. It types on DFU32's console over USB serial, calls the HTTP API, serves the firmware itself (with deliberately broken copies for the failure cases), and uses esptool when a check needs a different DFU32 build. It only stops for things it can't do:

- **`start ota` on the repeater.** It rings the terminal bell, prints what to do, and carries on by itself once DFU32 sees the repeater. With `--repeater-port` it sends `start ota` over the repeater's USB console instead. Check 3.5, the M3 "done when", always asks you to send it **over LoRa from the companion app**.
- Nothing needs the router switched off. The WiFi-drop test (§4) and the offline re-flash (§6) are left to do by hand.
- **Fully unattended:** with `--repeater-port` and `--unattended`, nothing waits for you. 3.5 sends `start ota` over USB instead of LoRa (the report says so), and any check that would need a person is skipped.

You need Python 3.8+ and esptool, which brings pyserial with it: `pip install esptool`. Close any serial monitor first, so the port is free.

### Run it

Download the CI artifacts for your board. `dfu32-<board>` contains the merged image and the app-only `dfu32.bin`. `dfu32-<board>-debug` contains `dfu32-<board>-debug.bin`: the same app with the fault endpoints. It is a separate artifact so it can never be shipped by mistake.

```bash
python3 tools/dfu32_bench.py --port /dev/cu.usbserial-575E0522651 \
  --zip Heltec_T096_repeater-v1.18.0.zip --board heltec_t096 --mac F4:1C:36:A7:33:95 \
  --wifi-ssid MyNetwork --wifi-pass MyPassword \
  --merged-bin dfu32-feather_esp32_v2-merged.bin --app-bin dfu32.bin \
  --debug-app-bin dfu32-feather_esp32_v2-debug.bin
```

- `--merged-bin` is the one-off flash for the new layout. It wipes NVS, so the script joins WiFi again with `--wifi-ssid`/`--wifi-pass` (or set `DFU32_WIFI_PASS`). Leave it out on later runs, and the app-only `--app-bin` is flashed instead, which keeps WiFi, the token and the target. Leave both out to test whatever is already on the board.
- Section 4 flashes `--debug-app-bin` and puts `--app-bin` back afterwards. Without a debug build, section 4 is skipped.
- The script serves the firmware on port 8000 (`--site-port`) at your computer's LAN address. If DFU32 can't reach it, pass `--host-ip`.
- `python3 tools/dfu32_bench.py --list` lists the checks. `--only 3.1,3.5`, `--sections 1,2`, `--skip 3.11` and `--minimum` pick a subset. `--minimum` is what unblocks M4: 3.1, 3.2, 3.5 and 5.1.
- `--compare-runs N` sets how many flashes 5.1 does per WiFi setting (default 3, so 6 flashes; the WiFi default is already decided, so this now only watches for regressions).

A full run flashes the repeater about 20 times and takes roughly an hour, most of it in transfers and waiting for `start ota`. Ctrl+C stops after cleaning up: it aborts a running flash at a safe point, the same as typing Ctrl+C on the console.

### What it changes on DFU32

- It turns live log output on (`logs on`) after every boot, since it reads DFU32's log lines off the console. It leaves it on.
- It needs an API token, so it claims the device, or takes a new one with `token rotate`. **Any token you were using stops working.** The new one is saved as `token.txt` in the results folder. 3.1 also turns the token off and on again (with `token clear` and `POST /system/token/clear`).
- It creates or overwrites its own target (`--target-id`, default `t096`) next to yours. It leaves it there when the run ends.
- The console checks act on the default target, so they make the bench target the default. When the run ends, your default is the default again. This also happens after Ctrl+C.
- When DFU32 is full, the checks that need the bench target are skipped. Free a slot, or pass `--allow-delete-target`. With it, the script saves one of your targets (not the default, if it can help it), deletes it, and puts it back with the same settings when the run ends. Saving it needs the API, so without WiFi the check is skipped anyway. If DFU32 is full then, it deletes the bench target first to make room. The target's last good flash (`last_ok_version`) is not kept.
- Putting things back is best effort. The report lists what was done under "After the run", and anything that failed, with the settings to restore by hand.
- 3.13 renames DFU32 to `bench-dfu`, reboots, then renames it back and reboots again (`--keep-hostname` skips the rename back).
- The staged image ends up as the image under test.

### What you get

Each run writes a new folder under `bench-results/` (`--out` overrides it):

- `report.md`: one line per check (PASS, WARN, FAIL, SKIP or ERROR), then everything each check verified. 5.1 ends with the WiFi on/off comparison table.
- `report.json`: the same, with run records, timelines and samples.
- `serial.log`: everything DFU32 printed, timestamped, with the script's own notes (`###`) in between.
- `http.log`: every API call and its response.
- `wifi_compare.csv`: the 5.1 runs.
- `soak.csv`: the 6.1 runs, one row each, written as the soak goes.

WiFi passwords and API tokens are replaced with `<redacted>` in all of these, so the folder can be sent back as it is.

A WARN means the device did what it should but something looked off: a timing outside the expected range, an mDNS name that didn't resolve on your computer, or an 8 ms interval that happened not to overrun. The note says which.

### Order and dependencies

The checks run in checklist order, except that 3.3 (BLE scan) runs right after 3.5. The scan needs `start ota`, and a repeater left in OTA mode would let 3.5 start without the LoRa command it is meant to test. When a check needs the repeater *not* to advertise (3.7, 3.8, 3.10) and an earlier `start ota` hasn't been used up by a flash, the script asks you to reboot the repeater first, or sends `reboot` over `--repeater-port`.

Each check sets up what it needs (WiFi, token, target, staged image), so any of them can run on its own with `--only`. After a check that leaves the repeater's app erased (1.3, 3.9, 4.2), the script recovers it by flashing the staged image again. No `start ota` is needed for that, because the OTAFIX bootloader is waiting.

### Soak (M6)

Check 6.1 is the M6 soak: N flashes in a row, alternating between two versions, with faults mixed in. It only runs when you ask for it with `--soak N`; on its own, `--soak` runs just the soak.

```bash
python3 tools/dfu32_bench.py --port /dev/cu.usbserial-575E0522651 --repeater-port /dev/cu.usbmodem1101 --unattended \
  --zip Heltec_T096_repeater-v1.18.0-81dbae5.zip --soak-zip Heltec_T096_repeater-v1.17.0-0a1b2c3.zip \
  --board heltec_t096 --mac F4:1C:36:A7:33:95 --soak 20 \
  --debug-app-bin dfu32-feather_esp32_v2-debug.bin --app-bin dfu32.bin
```

- Odd runs flash `--zip`, even runs `--soak-zip` (`--soak-bin`/`--soak-dat` work too), so every successful flash changes the version. Each run points the target at that image's manifest and flashes with `source: manifest`, so the download and staging are part of every run. Without a second image every run flashes the same one, and the report warns.
- Every third run (`--soak-fault-every`) gets the next fault in turn from `--soak-faults` (default `reset,abort,deadline,stall,restore`; `none` for clean runs only):
  - `reset`: DFU32 is reset at 20% of the transfer (expects `ABORTED_BY_REBOOT`);
  - `abort`: `POST /jobs/current/abort` at 20% (expects `FAILED ABORTED`);
  - `deadline`, `stall`, `restore`: the §14.2 debug faults, as in checks 4.1-4.3. They need the debug build (`--debug-app-bin`, put back with `--app-bin` afterwards) and are left out, with a note, without it.
- After a run that didn't flash, the soak flashes the staged image again (`source: staged`), as you would by hand. A run counts as **recovered** when the target's last run is a new `SUCCEEDED` record and `last_ok_version` is that run's image. With `--repeater-port`, the repeater's `ver` must also show it when the version contains `v<x.y.z>-<commit>` (as `dfu32_meshcore_fetch.py` and MeshCore's zip names do).
- 6.1 fails if any run is not recovered; that is the M6 bar (zero unrecovered failures on OTAFIX). A run without a fault that needed a recovery flash is a WARN. If the repeater stops answering `ver` after a failed run, the soak stops there.
- Without `--repeater-port` you'll be asked for `start ota` on every run, so use it with `--unattended` for a soak. 20 runs on the T096 take about 30-40 minutes.

### Developing the runner

`tools/bench/fake_dfu32.py` is a rough simulator of DFU32's console and API. `tools/test_bench.py` runs the script against it, together with unit tests for the output parsers. These run in CI with the other tool tests, on a subset of the checks. `DFU32_BENCH_SIM=all` runs every check (about 2.5 minutes). When the real device and the simulator disagree, fix the simulator.

## 8. Provisioning, LEDs and button (M4a)

These need a phone or a computer with Bluetooth, and eyes on the board, so the bench runner doesn't cover them yet.

**Improv BLE.** Use the Home Assistant companion app (Settings → Devices → "Discovered"), or https://www.improv-wifi.com/ in desktop Chrome or Edge ("Connect device to Wi-Fi").

1. **Fresh device:** flash the merged bin (it wipes NVS), or run `wifi forget` and reboot. The boot log says "no WiFi network stored", `improv` shows "open", and the NeoPixel blinks white slowly.
2. **Provision:** pick "DFU32" (or `dfu32-xxxx`) in the Improv client and enter the SSID and passphrase. Within about 10 s the client shows success and offers `http://<ip>/`, the NeoPixel goes dim green, and `wifi` shows the network. About 5 s later `improv` shows "closed".
3. **Wrong passphrase:** after `wifi forget` and `improv start`, send a wrong passphrase. After about 30 s the client shows "unable to connect"; retrying with the right one works. If a network was stored before, `wifi` shows it again after the failed attempt.
4. **Identify:** the Improv web page's identify, if offered, blinks the NeoPixel white quickly for 10 s.
5. **Busy:** while Improv is open, the console's `scan` says "Improv BLE provisioning is open", and `POST /flash` answers `409` with holder `improv`. `improv stop` frees it.
6. **Device info:** the Improv web page shows DFU32, the firmware version (from `git describe`, e.g. `v0.3.0-12-gabc1234`), the chip and board (e.g. `ESP32-S3 / feather_esp32s3`) and the hostname. `/api/v1/status` shows the same version.

**Button** (BOOT on the Feather S3, N16R8, QuinLED ESP32, XIAO ESP32S3 and XIAO ESP32C5, GPIO38 on the Feather V2). Watch the NeoPixel while holding:

7. **Hold 2–5 s:** amber slow blink while held; on release `improv` shows "open" and the NeoPixel blinks white. It closes by itself after 5 minutes.
8. **Hold 5–15 s:** amber fast blink; on release the log says "API token cleared", `GET /status` shows `"claimed":false`, and the API works without a token again.
9. **Hold 15 s or more:** solid amber; on release DFU32 erases its settings and WiFi and reboots into Improv. `runs` and `staged` still show the run history and the staged image.
10. **Short press (< 2 s):** nothing happens.

**LEDs** during an API flash with `"wifi_off":false`: blue pulse while fetching or verifying, cyan blink while armed, magenta getting brighter during the transfer (the red LED blinks), solid green for 10 s on success. For a failure, abort mid-transfer: the NeoPixel blinks red fast and the red LED stays on until a later flash succeeds. A failure before START (e.g. arm timeout) shows solid red until the next job. With the router off (and DFU32's AP mode off), the NeoPixel blinks dim yellow.

## 9. Web UI and firmware update (M4b)

Open `http://dfu32-xxxx.local/` (or the IP) in a desktop and a phone browser.

1. **Token:** with no token set the page opens on Status with no sign-in. **System → Access → Require a token** shows the token once. Reload: you are still signed in. In a private window you get **Sign in**; a wrong token says so, the right one works. **Turn off token** makes the private window work without signing in.
2. **Improv redirect:** after provisioning over Improv BLE (§8), the client's "visit device" link opens this page, ready to use.
3. **Target:** run `start ota`, **Scan**, **Use as target** fills the MAC; fill in id, board and manifest URL, **Save**. Reloading shows the saved values. Change one tuning value and save.
4. **Happy path from the UI only:** **Check** shows the version and board match; **Flash**, then `start ota` over LoRa from the companion app. The job card shows armed (countdown), then the progress bar and rate, then succeeded, with a link to the run. This is the M4 "done when" (after joining WiFi over Improv).
5. **Abort mid-transfer:** the page asks first and then warns that the repeater is erased; **Flash** with *staged image* recovers it.
6. **Runs:** the list shows the flashes; a run's page has the attempts and the log. **Logs** tails live while a flash runs.
7. **Firmware update:** **System → Firmware update** with the CI `dfu32.bin` for this board. The bar fills, the device reboots, and the page says "Back up on <version>". `runs`, the targets and WiFi are kept. Start a flash within a second of the reboot announcement: it is refused as busy.
8. **Wrong image:** upload another board's `dfu32.bin` (e.g. the N16R8 build to a Feather S3): refused before anything is written, naming both boards, and the page shows that error (not a connection reset). The merged `.bin`, on any chip: refused as "this is the merged image, for a fresh install over USB", naming `dfu32-<board>.bin` to upload instead.
9. **Rollback rules:**
   - With the router on throughout, the console says "new firmware confirmed: WiFi and the HTTP API are up", and a later reboot stays on the new version.
   - Switch the router's WiFi off as soon as the upload finishes. After 90 s the console says "confirmed: WiFi works but … isn't reachable" (a router outage is not the firmware's fault), and it stays on the new version once the router is back.
   - DFU32's own access point never confirms a provisioned image (SPEC §9.5): the confirm log never names the access point.
   - A real rollback needs a build that breaks itself, which a normal build can't do. Use the console log: a self-check failure, or "shows no station WiFi activity", followed by "rolling back to the previous image", and the page reports the old version.
10. **Busy:** while a flash runs, **Install** answers busy.

## 10. Improv Serial and the browser installer (M5)

Improv Serial shares the console port with the REPL (SPEC §9.2). Before the installer page serves a build with it (it deploys from `main`), the PR build can be checked with https://www.improv-wifi.com/ in desktop Chrome or Edge: **Connect device to Wi-Fi → via USB/Serial**. Close any serial monitor first; only one program can hold the port.

1. **Fresh device:** `idf.py -p PORT erase-flash`, then flash the build. Connect from improv-wifi.com: within a couple of seconds it shows DFU32, the version, the chip and board (`ESP32-S3 / feather_esp32s3`) and the hostname, and lists nearby networks. Pick yours, enter the passphrase: it shows success and a link to `http://<ip>/`. The console log says "joined …; provisioned", and `improv` shows Improv BLE "closed" (it had opened because no network was stored).
2. **Wrong passphrase:** after `wifi forget`, try a wrong one. After about 25 s the page shows "unable to connect"; the right one then works. With a network stored beforehand, `wifi` shows it again after the failed attempt.
3. **Already provisioned:** connect again. The page shows the device as connected, with its link, and offers to change WiFi; changing it works.
   - **Provisioned, not joined yet:** update DFU32 from dfu32.app (no erase), or press RESET and connect within a second or two. The dialog offers "Change Wi-Fi" (not "Connect to Wi-Fi") at once, without "Visit Device"; connect again once the console says "WiFi connected" and the link is there. Choosing "Change Wi-Fi" in that window lists no networks (DFU32 doesn't scan while it joins its stored network), so the form opens on "Join other…" for typing the name; a device whose stored network is gone for good stays like this, and changing WiFi that way works.
4. **Terminal still works:** close the browser tab and open a monitor (`idf.py -p PORT monitor`). The prompt, arrow-key history, Tab completion and hints work as before. Typing a command that starts with a capital `I` (`Improv` → "Unrecognized command") echoes the `I` at most 0.1 s late.
5. **Cut-off frame:** with the monitor closed, send half a frame and then a command (opening the port this way doesn't reset the board):

   ```bash
   python3 -c "import serial,time; s=serial.Serial(); s.port='PORT'; s.baudrate=115200; s.dtr=False; s.rts=False; s.open(); s.write(b'IMPROV\x01\x03\x05ab'); time.sleep(1); s.write(b'wifi\r'); time.sleep(2); print(s.read(s.in_waiting).decode(errors='replace'))"
   ```

   The output has "dropped a cut-off Improv frame" and then the `wifi` status: the command after the broken frame ran.
6. **During a flash:** while an API flash is armed or transferring, WiFi settings from improv-wifi.com fail with "unable to connect" and the log says the radio is in use; the network list is empty. Nothing else changes.
7. **BLE window closing mid-attempt:** with no network stored (Improv BLE opens by itself), send WiFi settings for an unreachable network from improv-wifi.com, and run `improv stop` within the 25 s. The log says "the attempt keeps the BLE lease", and a `POST /flash` meanwhile answers `409` until the attempt fails; then it is accepted.
8. **Ctrl+C:** `scan 20` in the monitor, then Ctrl+C: it still aborts.
9. **Feather V2** (UART console): repeat 1, 4 and 5 on it.

Once `main` has it, the installer page itself (MILESTONES M5 bench):

10. **Install and provision:** from a manual `pages` deployment: a Feather S3 (erased) and a Feather V2. Install, enter the SSID and passphrase, and "Visit device" opens DFU32's web UI on Status (no token is set yet). Then, on the configured board:
    - a. **Survives a reboot:** press RESET, then power-cycle the board. It rejoins the same network without asking.
    - b. **Wrong passphrase:** give Improv a wrong passphrase. It reports "unable to connect"; after a RESET, the previous network is still the one in use.
    - c. **Corrected passphrase:** give Improv the same SSID with the right passphrase, then RESET. It rejoins (a config that differs only in the password is saved).
    - d. **Wrong passphrase on an erased board:** on a board with no network (installed with "Erase device"), give a wrong passphrase. It reports "unable to connect"; after a RESET the boot log says there are no WiFi credentials and Improv BLE opens by itself.
11. **Update keeps settings:** install again on a configured device without "Erase device": WiFi, the token, the targets and the staged image are kept, and the page recognises DFU32 afterwards.
12. **Notices:** the page's "Third-party notices" link opens `THIRD_PARTY_NOTICES.txt`.
13. **No board chosen:** reload the page, pick no board, and click **Connect device** on a configured device that runs an older build. The dialog shows the board in the device line, the page's picker switches to that board, and **Update DFU32** installs the right image and keeps settings. On an erased chip, **Install DFU32** with no board says the board is not supported.
14. **Earlier version:** choose an earlier release under **Choose a version** and update a configured device without erasing: `/api/v1/status` reports that version, and settings are kept. Choose the latest again to go back.
15. **Custom build:** download a PR run's `dfu32-<board>` artifact, choose **Custom build from a .zip…** and pick it. The page names the board and version; installing keeps settings and the device reports the PR's version. With another board's artifact, the dialog refuses to install and the page says which board the device is.

## 11. Access point fallback (SPEC §9.5)

These need a phone (ideally an iPhone and an Android phone), a laptop, and the console. Start with `ap on` and no password unless a step says otherwise; `ap` shows the state after every change.

**Basics:**

1. **Off by default:** a freshly erased board has `ap` "off" and no `dfu32-xxxx` network, even with no WiFi stored.
2. **No network stored:** `wifi forget`, then `ap on`. `dfu32-xxxx` appears at once, open; the NeoPixel blinks dim blue; `ap` and the web UI show the open-AP warning while no token is set.
3. **Start delay:** with a network stored, `ap delay 30` and switch the router off. The access point comes up about 30 s after the IP is lost, and `ap` counts down meanwhile. Switch the router back on with no phone on the access point: it goes away about 30 s after DFU32 has its IP again.
4. **Idle limit:** with a network stored, `ap delay 30`, `ap idle 300` and the router off, with no phone on it. The access point comes up about 30 s after the IP is lost and goes away 5 minutes later (the log says "access point down: idle limit reached"); `ap` then counts down and it is back about 30 s later. Join a phone before the 5 minutes are up: it stays up while the phone is on, and the 5 minutes start again when it leaves. `ap idle off`: it stays up. `ap idle 299` answers `Not saved: …`. Repeat with `wifi forget`: the access point comes up at once, and after an idle take-down it returns after the start delay.
5. **Password:** `ap password "two words here"`; `ap` says WPA2, a phone on it is dropped and joins with the new password. `ap password clear` opens it again. `ap password short` answers `Not saved: …` and changes nothing. The password never appears in `logs`, `GET /config` (only `ap_password_set`) or `/status`.
6. **Off wins:** `ap off` with a phone on it takes it down.
7. **Factory reset:** with the access point up, hold the button 15 s. No `dfu32-xxxx` appears before the reboot, and afterwards `ap` is off.

**From a phone:**

8. **Captive pop-up** on iOS, Android, Windows and macOS: joining `dfu32-xxxx` opens the sign-in sheet with the web UI on the WiFi view. Note per OS that the sign-in sheet has short-lived storage (the token must be pasted again) and may block file inputs (Image upload, firmware update). `http://192.168.4.1/` in a normal browser always works, and so does `http://dfu32-xxxx.local/` where the phone resolves `.local`.
9. **Set the network:** **Scan**, pick the network, **Connect**. The phone drops for a few seconds while the AP moves to the router's channel (CSA), then the page shows "joined" with the new address. Note per OS how long the drop lasts, and whether the 30 s grace is enough for the page to show the result before the AP goes away. A wrong password shows "wrong password", and the previous network is still stored.
10. **Failed attempt under the pause:** with a network stored, the router off and a phone on the access point, **Connect** to a network with a wrong password. After the failure the previous network is stored again, and `ap` says station retries are paused (no connect attempts in the log) until the phone leaves; then the station retries at once.
11. **Android without internet:** whether Android offers "Keep WiFi connection?" or quietly switches to mobile data or another WiFi network.
12. **Strict pause:** with a network stored and the router off, keep a phone on the access point. `ap` and the web UI say station retries are paused, the console shows no connect attempts, and the page loads without drops. Leave: the station retries at once. **Connect** from the phone still runs while it is paused.
13. **Sleeping phone:** lock a phone that's on the access point for several minutes. It isn't dropped by the 60 s inactivity limit while it is merely asleep, and a phone switched off without leaving is dropped after about 60 s (`ap` client count), so retries resume.
14. **Scan disruption:** while a phone on the access point loads pages, run **Scan**. The phone stays associated (IDF's default 30 ms home-channel dwell between scanned channels).
15. **Rebinding guard:** from a laptop on the access point, `curl -i -H 'Host: example.com' http://192.168.4.1/api/v1/status` answers `421`, and `curl -i http://192.168.4.1/generate_204` answers `302` to `http://192.168.4.1/`. From the LAN nothing changes (unknown paths are 404). A Host too long to read fails closed: `curl -i -H "Host: $(printf 'a%.0s' $(seq 80))" http://192.168.4.1/api/v1/status` answers `421`; with no Host at all (`curl -0 -i -H 'Host:' …`) it answers `200`.

**Radio and driver:**

16. **Mode changes:** `set_mode(APSTA→STA)` keeps an associated station connected (the access point going down doesn't drop the home network), and the RAM-stored AP config survives `APSTA→STA→APSTA`: the AP comes back with its own name and security, never the driver's default open `ESP_xxxxxx` network, also right after boot.
17. **Default route:** with the access point up and the station then joining, manifest fetches and SNTP work again once the station has its IP (esp_netif switches the default route back on `GOT_IP`).
18. **Transfer with WiFi off:** with a phone on the access point, flash with `"wifi_off":true`. The access point and the phone drop during the transfer and come back after it.
19. **Heap:** on the classic ESP32 (RAK11200, Feather V2), record the minimum free internal heap with the access point up, a phone joined and a BLE flash with WiFi on.
20. **ESP32-C5:** the access point follows the station to a 5 GHz channel, which 2.4 GHz-only phones can't see; record that, and the DFS scan time.
21. **Subnet clash:** a home LAN on 192.168.4.0/24 collides with the access point's subnet while both are up. This is documented, not handled: note what breaks.

**Installer page:**

22. **Enable AP mode:** install with **Enable AP mode** ticked and a password. After the dialog closes, the page reports "AP password set" and "AP mode on"; `ap` on the console agrees, and the password never shows on the page or in its `?trace=1` log. A password containing `IMPROV` is refused before anything is sent. On older firmware the page says it is too old. A native-USB board that re-enumerated asks for **Connect** again.

## 12. SSH console proof of concept (SPEC §10.5)

On an 8 MB+ board (a Feather V2 and a XIAO ESP32S3 between them cover the classic ESP32 and the S3), from a laptop on the same network with OpenSSH. Every session end logs a line like `ssh: session closed: internal heap … free (min …, largest …), PSRAM … free; stack left: sshd … of 12288, ssh_cmd … of 12288`; copy those lines into the results.

**Set up:**

1. **Off by default:** `ssh` says off, and `ssh dfu32@<host>` is refused (connection refused).
2. **Needs a credential:** with no token and no key, `ssh on` answers `Not saved: add a public key or require an API token first`.
3. **Key:** `ssh key ` followed by the line from `~/.ssh/id_ed25519.pub`, then `ssh on`. `ssh` shows the key's fingerprint (compare with `ssh-keygen -lf ~/.ssh/id_ed25519.pub`), the host key fingerprint, and "listening on port 22". The log has `made a new Ed25519 host key in … ms` (note the time) and `listening on port 22`.

**Log in:**

4. **First connection:** `ssh dfu32@dfu32-xxxx.local`. The host key fingerprint OpenSSH shows matches the one from `ssh`. You get the banner and `dfu32>`. Note whether OpenSSH 10.1+ prints its post-quantum warning, and its exact wording.
5. **Commands:** `help`, `target`, `staged`, `runs`, `logs 2000`, `ssh`: each prints on the SSH terminal and nothing extra appears on the serial console. At the same time, the serial console still works (run `target` there while the SSH session is open).
6. **A BLE command:** `scan 5` over SSH prints its table; `probe` shows its progress (log lines) in the SSH terminal. Ctrl+C during `scan 10` aborts it. While it runs, `probe` on the serial console answers `Busy: console is using BLE/staging`.
7. **Exec:** `ssh dfu32@<host> runs; echo $?` prints the runs and `0`. `ssh dfu32@<host> nosuch; echo $?` prints `Unrecognized command` and `127`. `ssh dfu32@<host> 'wifi forget'; echo $?` is refused with `1`.
8. **Token password:** `token rotate` on the serial console, then `ssh -o PubkeyAuthentication=no dfu32@<host>` and paste the token as the password: logged in, and the log says `with the API token`. A wrong password fails; five wrong ones in a minute make the next check wait a second (the HTTP API sees `429` meanwhile).
9. **Other keys:** an ECDSA P-256 key and an RSA-3072 key (`ssh key …` with each) log in; an RSA-1024 key is refused at login.
10. **Second connection:** with one session open, a second `ssh` ends at once with `Received disconnect … too many connections: an SSH session is already open` (note what OpenSSH prints exactly). A connection that never logs in (`nc <host> 22`) is dropped after 30 s, and a new `ssh` works then.
11. **Disconnect during a command:** start `scan 30` over SSH and close the terminal. The serial console's `ssh` says the command from a closed session is still running; the log later says `'scan 30' from a closed session returned 0`. Log in again while it runs: the banner says so, and a command answers `Busy: …`.
12. **SFTP refused:** `sftp dfu32@<host>` fails with "subsystem request failed"; the log says `refused subsystem 'sftp'`.
13. **Off:** `ssh off` closes an open session and stops listening; `ssh hostkey new` changes the fingerprint (`ssh-keygen -R <host>` before connecting again).

**Memory, the main question:**

14. With a session open and `flash --yes` running over SSH with WiFi kept on, note the minimum free internal heap and both stack figures. On the Feather V2 (classic ESP32) this decides whether SSH stays on for the classic ESP32 profiles (OPEN_QUESTIONS 16).

## Bench results so far

| Date | DFU32 | Target / bootloader | Image | Settings | Stream | Total |
|---|---|---|---|---|---|---|
| 2026-11-04 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 (MAC+1 after jump) | 413,680 B MeshCore repeater | 244 B, PRN 8, default interval | 44.9 s (9.2 kB/s) | 53.0 s, `ver` OK |
| 2026-11-04 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 | same | 244 B, PRN 16, default interval | 41.8 s (9.8 kB/s) | 50.4 s |
| 2026-11-04 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 | same | 244 B, PRN 30, default interval | 40.4 s (10.2 kB/s), 1,206 TX back-off retries | 49.4 s |
| 2026-11-05 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 | same | 244 B, PRN 16, **interval 7.5 ms** | link lost after 2.3 s (bootloader reset) | **failed** |
| 2026-11-05 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 (already in BL at MAC+1) | same | 244 B, PRN 16, **interval 7.5 ms** | 0.4 s at 29.5 kB/s, then `10 03 06` OPERATION_FAILED | **failed** |
| 2026-11-05 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 | same | 244 B, PRN 8, **interval 7.5 ms** | link lost about 4.5 s in | **failed** |
| 2026-11-05 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 | same | 244 B, PRN 8, **interval 11.25 ms** | link lost about 3.4 s in | **failed** |
| 2026-11-05 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 | same | 244 B, PRN 8, default range → **30 ms negotiated** | 44.8 s (9.2 kB/s) | 51.0 s |
| 2026-11-05 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 | same | 244 B, PRN 8, **interval 20 ms** | **33.2 s (12.4 kB/s)** | **38.4 s** |
| 2026-11-05 | Feather V2 (1M PHY) | Heltec T096, OTAFIX 2.3 | same | 244 B, PRN 8, **interval 15 ms** (2 runs, both OK) | 27.9 s (14.8 kB/s) | |
| 2026-11-05 | Feather V2 (1M PHY), **M2a retries** | Heltec T096, OTAFIX 2.3 | same | `--interval 8` | attempt 1: LINK_OR_OVERRUN after 27 KB; attempt 2 at 30 ms: 44.9 s | **61.0 s, recovered by itself** |
| 2026-11-05 | Feather V2 (1M PHY), **M2a retries** | Heltec T096, OTAFIX 2.3, **power-cycled at ~12%** | same | default (20 ms) | attempt 1: link lost after 52 KB; attempt 2 found the bootloader at MAC+1, 30 ms: 45.2 s | **65.3 s, recovered by itself** |
| 2026-11-07 | Feather V2 (1M PHY), API, **WiFi off** (5 runs, bench runner 5.1) | Heltec T096, OTAFIX 2.3 | 413,680 B MeshCore repeater v1.18.1 | default (20 ms), staged | 12.3 kB/s mean, all first attempt | **39.0 s mean, 5/5** |
| 2026-11-07 | Feather V2 (1M PHY), API, **WiFi on** (5 runs, bench runner 5.1) | Heltec T096, OTAFIX 2.3 | same | default (20 ms), staged | 10.2 kB/s mean, all first attempt | **47.2 s mean, 5/5**: chosen default for WiFi (live progress, under a minute) |

PRN 8 → 30 gains only about 11%. Throughput sits around 41 packets/s regardless, which looks like about one 244-byte packet per connection event. At PRN 30, NimBLE's TX buffers also fill up; the back-off retries absorb it. So the radio schedule is the limit, not receipt round trips or nRF flash.

**At a 7.5 ms interval the radio outran the bootloader.**
- OTAFIX sends a receipt when a packet *arrives*, not when it's written to flash. Its lazy-erase path holds only **8 pending packets**, and a page erase (about 85 ms) stalls writes.
- With PRN 16, up to 16 unwritten packets can pile up, giving `10 03 06` OPERATION_FAILED or a bootloader reset.
- PRN 8 did **not** fix it at 7.5 or 11.25 ms. Receipts acknowledge *arrival*, so DFU32 keeps sending while earlier packets still wait behind a lazy page erase (about 85 ms per 4 KB page). The PRN window therefore does not bound OTAFIX's pending writes.
- What bounds them is the arrival rate during an erase: at most about 8 packets per 85 ms, roughly 94 packets/s or about 23 kB/s (an estimate from the source, not measured). The default interval (about 41 packets/s observed) stays well inside that.
- **Measured:** throughput scales with 1/interval at about **one 244-byte packet per connection event** (30 ms: 38 packets/s, 20 ms: 51 packets/s). That suggests data length extension isn't in effect, to be checked in M2.
  - The default 15–30 ms range negotiates 30 ms.
  - 11.25 ms works out to about 89 packets/s, right at the ~94 packets/s OTAFIX erase limit, which fits it failing.
  - 20 ms works (+35% over the default). 15 ms (about 67 packets/s) is the next test.
- Options:
  - an interval between the old default and 11.25 ms. 20 ms and 15 ms both work. **20 ms became the default** (roughly 2× under the erase limit; 15 ms is faster but has less margin). The default has since moved to **30 ms with PRN 4**, chosen for margin and not re-benched: the "default (20 ms)" rows above are from before that, and from the 30 ms row a default run is about a quarter slower than they show;
  - pacing around 4 KB page boundaries, an experimental `--page-pause` idea;
  - M2 retries falling back to the default interval and PRN after a link loss or `06` in the stream.
- The 2 s supervision timeout cut the buttonless jump from 4.5 s to 2.4 s.

Next to test:
- `--interval` (the build that also logs the negotiated interval);
- whether data length extension is actually active;
- 2M PHY (Feather S3).

## Run history

Every `flash` is recorded in the `runlog` partition (14 slots on 4 MB flash, 16 on 8 MB; the oldest is overwritten):

- `runs`: one line per run (result, duration, attempts, whether the target was erased, version or error).
- `run N`: that run's full JSON summary and its log.
- `logs [bytes]`: recent captured log output (default 4 KB).
- `logs on` / `logs off`: show log lines live at the prompt, or not (§1; stored, off on a new device).

If DFU32 reboots in the middle of a flash, the next boot logs a warning and records `ABORTED_BY_REBOOT`. When the transfer had begun, the record has `target_erased: possibly`; run `flash --yes` again.

## If `probe` can't find the bootloader after the jump

DFU32 logs every DFU-looking advertiser it saw, by name, legacy DFU UUID or Secure DFU UUID. Then:
- If nothing was seen, run `scan 10` right away and look for a `*DFU*` name or anything near the repeater's MAC. On the repeater, `get bootloader.ver` (before probing) tells us which bootloader it runs.
- If the board is stuck in its bootloader (on OTAFIX and older upstream it advertises forever), run `blreset` or power-cycle it. Nothing has been erased.
- `Secure DFU FE59` means the board's bootloader uses Nordic Secure DFU, which DFU32 does not support.

## If a flash fails

- After a failure DFU32 sends SYS_RESET. An OTAFIX bootloader then comes back in BLE OTA mode, usually at **MAC+1**, and DFU32 finds it there. Run `flash --yes` again; no `start ota` is needed, because the app is gone and the bootloader is waiting.
- If START reports `INVALID_STATE`, run `blreset`, then `flash --yes`.
- If the board is in USB DFU (upstream bootloader ≤ 0.9.x, or after a power cut), double-tap reset and copy the MeshCore `.uf2` to the drive that appears.
