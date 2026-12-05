// SPDX-License-Identifier: MIT
//
// Bench console (USB serial): target, wifi, check, stage, scan, staged, probe,
// flash, runs, run, logs, blreset, job, token, improv, ap. The HTTP API and the web UI (M4)
// cover the same ground; the console stays as a debug tool. Commands that use
// BLE or the staging partition take the job lease, so they can't run while an
// API job does (and vice versa). The target commands act on the default
// target (`target use <id>` picks it). Ctrl+C or Ctrl+D aborts the BLE commands
// (scan, probe, flash, blreset); `job abort` stops an API job.
//
// Live log output: boot output reaches the console as always, but once the
// prompt is up log lines go only to the ring unless `logs on` (stored in NVS;
// CONFIG_DFU32_CONSOLE_LOG when unset), so they don't land in the middle of
// what is typed. While a command runs they are shown either way: nothing is
// being typed then, and flash/probe report their progress as log lines.
#include "console.hpp"

#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

#include "api/api.hpp"
#include "console_io.hpp"
#include "config/config.hpp"
#include "dfu32_core/manifest.hpp"
#include "dfu_ble/dfu_ble.hpp"
#include "fetch/fetch.hpp"
#include "improv/improv.hpp"
#include "job/job.hpp"
#include "net/net.hpp"
#include "dfu_proto/protocol.hpp"
#include "dfu_proto/retry.hpp"
#include "dfu32_core/ap.hpp"
#include "esp_console.h"
#include "linenoise/linenoise.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "runlog/run_record.hpp"
#include "runlog/runlog_idf.hpp"
#include "sdkconfig.h"
#include "sshd/sshd.hpp"
#include "staging/staging.hpp"

namespace dfu32 {
namespace {

constexpr const char* TAG = "console";

// ---- per-console output and input (SPEC.md §10.5.8) -------------------------------
//
// A command runs either for the serial console or for an SSH session. picolibc
// (IDF 6.1's C library) has one global stdout, so a session can't simply get
// "its own" stdout: every command here writes through con_printf() and
// con_out(), which use the calling task's stream (sshd sets one on its command
// task; everyone else gets stdout, the serial console). AbortOnCtrlC reads
// Ctrl+C the same way. Thread-local, so the serial REPL and an SSH command can
// run at the same time.
thread_local FILE* t_out = nullptr;
thread_local size_t (*t_in_read)(void*, void*, size_t, TickType_t) = nullptr;
thread_local void* t_in_ctx = nullptr;

FILE* con_out() { return t_out != nullptr ? t_out : stdout; }

[[gnu::format(printf, 1, 2)]] int con_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vfprintf(con_out(), fmt, ap);
    va_end(ap);
    return n;
}

// ---- helpers ------------------------------------------------------------------

// While a command runs, the REPL is not reading the console, so Ctrl+C would
// just sit in the input buffer. This watcher reads the console input (from the
// reader in console_io, which has already taken out any Improv frames) and
// turns Ctrl+C (0x03) or Ctrl+D (0x04) into ble::request_abort(). An abort can
// leave the target erased, so a read counts only if it holds nothing but those
// bytes: a paste or escape sequence that happens to contain one doesn't abort.
// Other keys typed meanwhile are discarded so they don't run as a command
// afterwards. Construct it on the command's stack; the destructor stops the
// watcher before the REPL reads input again.
class AbortOnCtrlC {
public:
    AbortOnCtrlC() : in_read_(t_in_read), in_ctx_(t_in_ctx) {
        ble::clear_abort();
        done_ = xSemaphoreCreateBinary();
        if (done_ == nullptr || xTaskCreate(&AbortOnCtrlC::run, "ctrl_c", 3072, this, uxTaskPriorityGet(nullptr),
                                            nullptr) != pdPASS) {
            ESP_LOGW(TAG, "Ctrl+C watcher not started; Ctrl+C won't abort this command");
            if (done_ != nullptr) vSemaphoreDelete(done_);
            done_ = nullptr;
            return;
        }
        con_printf("(Ctrl+C to abort)\n");
        std::fflush(con_out());
    }
    ~AbortOnCtrlC() {
        if (done_ != nullptr) {
            stop_.store(true);
            xSemaphoreTake(done_, portMAX_DELAY);
            vSemaphoreDelete(done_);
        }
    }
    AbortOnCtrlC(const AbortOnCtrlC&) = delete;
    AbortOnCtrlC& operator=(const AbortOnCtrlC&) = delete;

private:
    static bool only_abort_keys(const char* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            if (p[i] != 0x03 && p[i] != 0x04) return false;
        }
        return n > 0;
    }

    static void run(void* arg) {
        auto* self = static_cast<AbortOnCtrlC*>(arg);
        bool announced = false;
        while (!self->stop_.load()) {
            char buf[16];
            // The input of the console that runs the command: the serial
            // port, or the SSH session (captured in the constructor, which
            // runs on the command's task; this watcher is a task of its own).
            const size_t n = self->in_read_ != nullptr ? self->in_read_(self->in_ctx_, buf, sizeof(buf), pdMS_TO_TICKS(50))
                                                       : console_io::read(buf, sizeof(buf), pdMS_TO_TICKS(50));
            if (n == 0) continue;
            if (!announced && only_abort_keys(buf, n)) {
                ESP_LOGW(TAG, "abort requested from the console; stopping at the next safe point");
                ble::request_abort();
                announced = true;
            }
        }
        xSemaphoreGive(self->done_);
        vTaskDelete(nullptr);
    }

    size_t (*in_read_)(void*, void*, size_t, TickType_t) = nullptr;
    void* in_ctx_ = nullptr;
    SemaphoreHandle_t done_ = nullptr;
    std::atomic<bool> stop_{false};
};

bool has_flag(int argc, char** argv, const char* flag) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], flag) == 0) return true;
    }
    return false;
}

long opt_long(int argc, char** argv, const char* flag, long def) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], flag) == 0) return std::strtol(argv[i + 1], nullptr, 0);
    }
    return def;
}

/// The default target and its MAC; false (with a hint) if there is none or
/// it has no MAC. `cfg`, if given, receives the target's settings.
bool require_target(ble::Mac& mac, TargetConfig* cfg = nullptr) {
    TargetConfig t;
    bool found = false;
    if (!config::load_default_target(t, found)) {
        con_printf("Failed to read settings from NVS\n");
        return false;
    }
    if (found && !t.mac.empty() && ble::Mac::parse(t.mac, t.addr_type, mac)) {
        if (cfg != nullptr) *cfg = std::move(t);
        return true;
    }
    if (found) {
        con_printf("No target MAC set for the default target '%s'. Use: target <MAC> [random|public]\n"
                    "(MeshCore prints the MAC in its `start ota` reply; `target use <id>` picks another target.)\n",
                    t.effective_id().c_str());
    } else {
        con_printf("No target MAC set. Use: target <MAC> [random|public]\n"
                    "(MeshCore prints the MAC in its `start ota` reply.)\n");
    }
    return false;
}

/// The default target's settings (all defaults when there is none). Commands
/// that only need a manifest URL or board (check, stage) work without one.
TargetConfig default_target() {
    TargetConfig t;
    bool found = false;
    if (!config::load_default_target(t, found)) con_printf("Failed to read settings from NVS\n");
    return t;
}

void hex(const uint8_t* p, size_t n, char* out) {
    for (size_t i = 0; i < n; ++i) std::sprintf(out + 2 * i, "%02x", p[i]);
}

void print_link(const ble::LinkInfo& l) {
    con_printf("  reached at        %s%s%s\n", l.address.str().c_str(), l.found_at_plus_one ? " (MAC+1)" : "",
                l.via_buttonless ? " after buttonless jump" : " (already in bootloader)");
    con_printf("  DFU Version char  0x%04x\n", l.version_char);
    con_printf("  DIS firmware rev  \"%s\"\n", l.dis_fw_rev.c_str());
    con_printf("  DIS model         \"%s\"\n", l.dis_model.c_str());
    con_printf("  bootloader class  %s", dfu::to_string(l.bootloader.cls));
    if (l.bootloader.sd_fwid) {
        con_printf("  (%s %s, FWID 0x%04X)", l.bootloader.sd_variant.c_str(), l.bootloader.sd_version.c_str(),
                    l.bootloader.sd_fwid);
    }
    con_printf("\n");
    if (l.bootloader.device_type) {
        con_printf("  .dat device type  0x%04X required\n", l.bootloader.device_type);
    }
    con_printf("  ATT MTU           %u\n", l.mtu);
    con_printf("  packet size       %u bytes%s\n", l.packet_size,
                l.packet_size >= 244 ? "" : l.packet_size == 20 ? "  (legacy 20-byte mode)" : "");
    con_printf("  PHY tx/rx         %u/%u  (1 = 1M, 2 = 2M)\n", l.tx_phy, l.rx_phy);
    if (l.conn_interval) {
        const unsigned hundredths = l.conn_interval * 125u;  // 1.25 ms units -> 0.01 ms
        con_printf("  conn interval     %u.%02u ms, latency %u, supervision %u ms\n", hundredths / 100,
                    hundredths % 100, l.conn_latency, l.conn_timeout * 10u);
    }
    con_printf("  timings           find %" PRIu32 " ms, jump %" PRIu32 " ms, connect %" PRIu32 " ms\n", l.find_ms,
                l.jump_ms, l.connect_ms);
}

uint32_t uptime_s() { return static_cast<uint32_t>(esp_timer_get_time() / 1000000); }

/// Takes the BLE/staging lease or explains who has it.
bool acquire(job::Lease& lease) {
    if (lease.ok()) return true;
    const char* h = job::holder();
    if (h != nullptr && std::strcmp(h, "improv") == 0) {
        con_printf("Busy: Improv BLE provisioning is open. Set WiFi first, or `improv stop`.\n");
    } else if (h != nullptr && std::strcmp(h, "wifi-setup") == 0) {
        con_printf("Busy: WiFi setup from the web page is running; try again in half a minute.\n");
    } else {
        con_printf("Busy: %s is using BLE/staging. Wait for it (see `job`), or `job abort`.\n", h ? h : "something");
    }
    return false;
}

// ---- commands -----------------------------------------------------------------

void print_target(const TargetConfig& t, bool is_default) {
    // tools/bench/parse.py reads these lines (the first word after the label).
    con_printf("  id         %s%s\n", t.effective_id().c_str(), is_default ? " (default target)" : "");
    con_printf("  mac        %s", t.mac.empty() ? "(not set)" : t.mac.c_str());
    ble::Mac mac;
    if (!t.mac.empty() && ble::Mac::parse(t.mac, t.addr_type, mac)) {
        con_printf(" (%s), bootloader after reset at %s or %s", t.addr_type ? "random" : "public", mac.str().c_str(),
                    mac.plus_one().str().c_str());
    }
    con_printf("\n  board      %s\n", t.board.empty() ? "(not set: images aren't compared with it)" : t.board.c_str());
    con_printf("  manifest   %s\n", t.manifest_url.empty() ? "(not set)" : t.manifest_url.c_str());
    if (t.max_app_size) {
        con_printf("  max app    %" PRIu32 " B\n", t.max_app_size);
    } else {
        con_printf("  max app    default (798720 B for nRF52, none for nRF54)\n");
    }
}

constexpr const char* kTargetUsage =
    "Use: target [list | use <id> | add <id> [<MAC> [random|public]] | <MAC> [random|public] | board <ID>\n"
    "            | url <manifest-url> | id <slug> | maxapp <bytes> | clear | delete <id>]\n";

/// Prints the default target, or how to set one.
void show_default(const TargetTable& table) {
    const StoredTarget* def = table.default_target();
    if (def == nullptr) {
        con_printf("No target yet. Use: target <MAC> [random|public]\n");
        return;
    }
    print_target(def->cfg, true);
    size_t pos = 1;
    for (const auto& st : table.targets()) {
        if (&st == def) break;
        ++pos;
    }
    con_printf("  default    yes (%u of %u target%s; max %u)%s\n", static_cast<unsigned>(pos),
                static_cast<unsigned>(table.size()), table.size() == 1 ? "" : "s",
                static_cast<unsigned>(table.max_targets()), table.size() > 1 ? ": `target list` shows all" : "");
}

void list_targets(const TargetTable& table) {
    if (table.empty()) {
        con_printf("No targets yet. Use: target <MAC> [random|public], or target add <id> [<MAC> [random|public]]\n");
        return;
    }
    con_printf("  %-20s  %-17s  %-16s  %s\n", "ID", "MAC", "BOARD", "LAST OK");
    for (const auto& st : table.targets()) {
        const TargetConfig& c = st.cfg;
        con_printf("%c %-20s  %-17s  %-16s  %s\n", table.is_default(st.id()) ? '*' : ' ', st.id().c_str(),
                    c.mac.empty() ? "-" : c.mac.c_str(), c.board.empty() ? "-" : c.board.c_str(),
                    c.last_ok_version.empty() ? "-" : c.last_ok_version.c_str());
    }
    con_printf("%u of %u targets. * = default: check, stage, probe, flash and blreset use it (`target use <id>`).\n",
                static_cast<unsigned>(table.size()), static_cast<unsigned>(table.max_targets()));
}

bool commit(const TargetTable& table, const TargetWrites& w) {
    if (w.empty() || config::commit_targets(table, w)) return true;
    con_printf("Failed to save target to NVS\n");
    return false;
}

/// Stores `t` (create or update by id) and reports a refusal.
bool put_target(TargetTable& table, TargetConfig t) {
    const auto r = table.put(std::move(t));
    if (r.status != TargetTable::PutStatus::Created && r.status != TargetTable::PutStatus::Updated) {
        con_printf("Not saved: %s\n", r.error.c_str());
        return false;
    }
    return commit(table, r.writes);
}

/// Parses `<MAC> [random|public]` into `t`; false if the MAC is bad.
bool set_mac(TargetConfig& t, const char* mac_arg, const char* type_arg) {
    const std::string mac = normalize_mac(mac_arg);
    if (mac.empty()) return false;
    t.mac = mac;
    t.addr_type = (type_arg != nullptr && std::strcmp(type_arg, "public") == 0) ? 0 : 1;
    return true;
}

int cmd_target(int argc, char** argv) {
    const std::string field = argc >= 2 ? argv[1] : "";
    const std::string value = argc >= 3 ? argv[2] : "";
    const bool read_only = field.empty() || field == "list";
    // Changes hold the device-wide lease like the API's target PUT/DELETE, and
    // load the table under it: otherwise a console `target add` and an API
    // PUT could both pick the same free slot and one target would be lost.
    std::optional<job::Lease> lease;
    if (!read_only) {
        lease.emplace("config");
        if (!acquire(*lease)) return 1;
    }
    TargetTable table;
    if (!config::load_targets(table)) {
        con_printf("Failed to read settings from NVS\n");
        return 1;
    }
    if (field.empty()) {
        show_default(table);
        return 0;
    }
    if (field == "list") {
        list_targets(table);
        return 0;
    }

    if (field == "use") {
        if (value.empty()) {
            con_printf("Use: target use <id> (`target list` shows the ids)\n");
            return 1;
        }
        TargetWrites w;
        if (!table.set_default(value, w)) {
            con_printf("No target '%s' (`target list` shows the ids).\n", value.c_str());
            return 1;
        }
        if (!commit(table, w)) return 1;
        con_printf("Default target: '%s'. check, stage, probe, flash and blreset use the default target.\n",
                    value.c_str());
        show_default(table);
        return 0;
    }

    if (field == "add") {
        if (value.empty()) {
            con_printf("Use: target add <id> [<MAC> [random|public]]\n");
            return 1;
        }
        if (auto e = validate_target_id(value); !e.empty()) {
            con_printf("Not saved: %s\n", e.c_str());
            return 1;
        }
        if (table.find(value) != nullptr) {
            con_printf("Not saved: a target with id '%s' already exists (`target use %s` makes it the default).\n",
                        value.c_str(), value.c_str());
            return 1;
        }
        TargetConfig t;
        t.id = value;
        if (argc >= 4 && !set_mac(t, argv[3], argc >= 5 ? argv[4] : nullptr)) {
            con_printf("Not saved: bad MAC '%s' (e.g. F4:1C:36:A7:33:95)\n", argv[3]);
            return 1;
        }
        auto r = table.put(std::move(t));
        if (r.status != TargetTable::PutStatus::Created) {
            con_printf("Not saved: %s\n", r.error.empty() ? "the target was not created" : r.error.c_str());
            return 1;
        }
        // The new target becomes the default, so `target board ...` etc. edit it next.
        table.set_default(value, r.writes);
        if (!commit(table, r.writes)) return 1;
        con_printf("Target '%s' added; it is now the default target.\n", value.c_str());
        show_default(table);
        return 0;
    }

    if (field == "clear" || field == "delete") {
        std::string id = value;
        if (field == "clear") {
            id = table.default_id();
            if (id.empty()) {
                con_printf("No target to clear.\n");
                return 0;
            }
        } else if (id.empty()) {
            con_printf("Use: target delete <id> (`target list` shows the ids)\n");
            return 1;
        }
        TargetWrites w;
        if (!table.remove(id, w)) {
            con_printf("No target '%s' (`target list` shows the ids).\n", id.c_str());
            return 1;
        }
        if (!commit(table, w)) {
            con_printf("Failed to delete the target\n");
            return 1;
        }
        if (table.empty()) {
            con_printf("Target '%s' deleted. No targets left.\n", id.c_str());
        } else {
            con_printf("Target '%s' deleted. The default target is now '%s'.\n", id.c_str(),
                        table.default_id().c_str());
        }
        return 0;
    }

    // Everything else edits the default target; with none, it creates one
    // (id `target`, or the id given to `target id`).
    const StoredTarget* def = table.default_target();
    TargetConfig t = def != nullptr ? def->cfg : TargetConfig{};
    if (field == "id") {
        if (value.empty()) {
            con_printf("Use: target id <slug>\n");
            return 1;
        }
        if (def == nullptr) {
            if (auto e = validate_target_id(value); !e.empty()) {
                con_printf("Not saved: %s\n", e.c_str());
                return 1;
            }
            t.id = value;
            if (!put_target(table, std::move(t))) return 1;
        } else {
            TargetWrites w;
            if (auto e = table.rename(def->id(), value, w); !e.empty()) {
                con_printf("Not saved: %s\n", e.c_str());
                return 1;
            }
            if (!commit(table, w)) return 1;
        }
        show_default(table);
        return 0;
    }

    std::string err;
    if (field == "board") {
        err = validate_board(value);
        t.board = value;
    } else if (field == "url") {
        err = validate_manifest_url(value);
        t.manifest_url = value;
    } else if (field == "maxapp") {
        uint32_t bytes = 0;
        if (!parse_u32(value, bytes)) {
            con_printf("Not saved: '%s' is not a number of bytes (e.g. 802816 or 0xC4000; 0 = default)\n",
                        value.c_str());
            return 1;
        }
        err = validate_max_app_size(bytes);
        t.max_app_size = bytes;
    } else if (!set_mac(t, argv[1], argc >= 3 ? argv[2] : nullptr)) {
        // target <MAC> [random|public]
        con_printf("Bad MAC or field '%s'. %s", argv[1], kTargetUsage);
        return 1;
    }
    if (!err.empty()) {
        con_printf("Not saved: %s\n", err.c_str());
        return 1;
    }
    if (!put_target(table, std::move(t))) return 1;
    show_default(table);
    return 0;
}

// ---- networking (M3) -------------------------------------------------------------

/// The open-AP-without-token warning (SPEC.md §9.5) and its fix, when it applies.
void print_ap_warning(const char* label, bool enabled, bool open, bool claimed, bool active) {
    const char* w = ap::ap_warning(enabled, open, claimed, active);
    if (w != nullptr) con_printf("%s%s Set `ap password <pw>` or `token rotate`.\n", label, w);
}

int cmd_wifi(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "forget") == 0) {
        const bool ok = net::forget();
        con_printf("%s\n", ok ? "WiFi credentials cleared. `improv start` opens Improv BLE to set new ones."
                                : "Failed to clear WiFi credentials.");
        // No network stored: an enabled AP comes up at once (§9.5 rule 3).
        if (ok && net::status().ap.enabled) con_printf("AP mode is on, so the access point comes up now.\n");
        return ok ? 0 : 1;
    }
    if (argc >= 2) {
        const std::string ssid = argv[1];
        const std::string pass = argc >= 3 ? argv[2] : "";
        // The same rules as PUT /api/v1/wifi (dfu32_core, host-tested).
        if (const std::string e = ap::validate_wifi_credentials(ssid, pass); !e.empty()) {
            con_printf("Not saved: %s\n", e.c_str());
            return 1;
        }
        if (!net::set_credentials(ssid, pass)) {
            con_printf("Failed to store credentials.\n");
            return 1;
        }
        con_printf("Connecting to \"%s\"...\n", ssid.c_str());
        std::fflush(con_out());
        if (!net::wait_connected(20000)) con_printf("Not connected yet; it keeps retrying in the background.\n");
    }
    const net::Status st = net::status();
    con_printf("  hostname   %s (http://%s.local/)\n", st.hostname.c_str(), st.hostname.c_str());
    con_printf("  network    %s\n", st.provisioned ? st.ssid.c_str() : "(none: wifi <ssid> [password])");
    if (st.connected) {
        con_printf("  connected  yes, IP %s, RSSI %d dBm\n", st.ip.c_str(), st.rssi);
    } else {
        con_printf("  connected  no%s", st.stopped ? " (stopped for a transfer)" : "");
        if (st.last_disconnect_reason) con_printf(", last disconnect reason %u", st.last_disconnect_reason);
        con_printf("\n");
    }
    con_printf("  reconnects %" PRIu32 "\n", st.reconnects);
    con_printf("  clock      %s\n", st.time_synced ? "synced (SNTP)" : "not synced");
    if (st.ap.active) {
        con_printf("  access pt  up, \"%s\", %u client(s) (see `ap`)\n", st.hostname.c_str(), st.ap.clients);
    } else if (st.ap.supported) {
        con_printf("  access pt  %s (see `ap`)\n", st.ap.enabled ? "standby" : "off");
    }
    return 0;
}

bool require_network() {
    const net::Status st = net::status();
    if (st.connected) return true;
    // A phone on DFU32's access point may well be online itself; DFU32 isn't (no uplink, §9.5).
    con_printf(st.ap.active ? "WiFi is not connected (the access point has no internet; see `wifi`).\n"
                             : "WiFi is not connected (see `wifi`).\n");
    return false;
}

int cmd_check(int argc, char** argv) {
    const TargetConfig t = default_target();
    const std::string url = argc >= 2 ? argv[1] : t.manifest_url;
    if (url.empty()) {
        con_printf("No manifest URL. Use: check <url>, or set one with `target url <url>`.\n");
        return 1;
    }
    if (!require_network()) return 1;
    fetch::CheckReport r;
    const Status s = fetch::check(url, t.board, r);
    if (!s.ok()) {
        con_printf("CHECK FAILED: %s\n", s.str().c_str());
        return 1;
    }
    const Manifest& m = r.manifest;
    con_printf("  version    %s%s%s\n", m.version.c_str(), m.name.empty() ? "" : "  (", m.name.empty() ? "" : (m.name + ")").c_str());
    std::string boards;
    for (const auto& b : m.boards) boards += (boards.empty() ? "" : ", ") + b;
    con_printf("  boards     %s  -> target board \"%s\": %s\n", boards.c_str(), t.board.c_str(),
                t.board.empty() ? "not set, not compared" : r.board_ok ? "match" : "MISMATCH");
    con_printf("  bin        %" PRIu32 " B  sha256 %s\n             %s\n", m.bin.size, sha256_hex(m.bin.sha256).c_str(),
                m.bin.url.c_str());
    con_printf("  dat        %" PRIu32 " B  %s\n", m.dat.size, m.dat.url.c_str());
    if (!m.created.empty()) con_printf("  created    %s\n", m.created.c_str());
    if (r.staged_valid) {
        con_printf("  staged     \"%s\": %s\n", r.staged.version.c_str(),
                    r.staged_same ? "same image (stage/flash will reuse it)" : "different image");
    } else {
        con_printf("  staged     nothing\n");
    }
    return r.board_ok ? 0 : 1;
}

int cmd_stage(int argc, char** argv) {
    const TargetConfig t = default_target();
    std::string url;
    for (int i = 1; i < argc; ++i) {
        if (argv[i][0] != '-') url = argv[i];
    }
    if (url.empty() && t.manifest_url.empty()) {
        con_printf("No manifest URL. Use: stage <url>, or set one with `target url <url>`.\n");
        return 1;
    }
    if (!require_network()) return 1;
    job::Lease lease("console");
    if (!acquire(lease)) return 1;
    fetch::StageOptions o;
    o.force = has_flag(argc, argv, "--force");
    o.staged_at = net::unix_time();
    fetch::StageReport r;
    const Status s = fetch::stage(t, url, o, r);
    if (!s.ok()) {
        con_printf("STAGE FAILED: %s\n", s.str().c_str());
        if (r.invalidated) con_printf("The previous staged image was invalidated; stage again once this is fixed.\n");
        return 1;
    }
    if (r.reused) {
        con_printf("STAGE OK: \"%s\" was already staged and re-verified (%" PRIu32 " ms). Use --force to download "
                    "anyway.\n",
                    r.manifest.version.c_str(), r.ms);
    } else {
        con_printf("STAGE OK: \"%s\", %" PRIu32 " B in %" PRIu32 ".%" PRIu32 " s, verified. `flash --yes` when "
                    "ready.\n",
                    r.manifest.version.c_str(), r.bytes, r.ms / 1000, (r.ms % 1000) / 100);
    }
    return 0;
}

int cmd_scan(int argc, char** argv) {
    const long secs = argc >= 2 ? std::strtol(argv[1], nullptr, 0) : 8;
    job::Lease lease("console");
    if (!acquire(lease)) return 1;
    con_printf("Scanning %ld s...\n", secs);
    std::vector<ble::Advert> list;
    {
        AbortOnCtrlC watch;
        list = ble::scan(static_cast<uint32_t>(secs > 0 ? secs : 8) * 1000);
    }
    con_printf("%-17s  %-6s  %4s  %-4s  %s\n", "ADDRESS", "TYPE", "RSSI", "DFU", "NAME");
    for (const auto& a : list) {
        con_printf("%-17s  %-6s  %4d  %-4s  %s\n", a.mac.str().c_str(), a.mac.type ? "random" : "public", a.rssi,
                    a.dfu_service ? "yes" : "", a.name.c_str());
    }
    con_printf("%u device(s). MeshCore repeaters only advertise after `start ota` (name like RAK4631_OTA).\n"
                "Set one with: target <ADDRESS> [random|public]\n",
                static_cast<unsigned>(list.size()));
    return 0;
}

int cmd_staged(int, char**) {
    StagedImage img;
    if (!img.open()) {
        con_printf("No staging partition.\n");
        return 1;
    }
    if (img.header_status() != dfu::StagingHeaderError::Ok) {
        con_printf("Nothing staged (%s). Use `stage`, upload one from the web UI's Image page, or write one with "
                    "tools/dfu32_stage_image.py.\n",
                    dfu::to_string(img.header_status()));
        return 1;
    }
    const auto& h = img.header();
    char sha[65] = {};
    hex(h.bin_sha256.data(), 32, sha);
    con_printf("  bin        %" PRIu32 " B  sha256 %s\n", h.bin_size, sha);
    con_printf("  board      \"%s\"  version \"%s\"  target \"%s\"\n", h.board.c_str(), h.version.c_str(),
                h.target_id.c_str());
    // A manifest URL, or where the image came from: "upload:<file>" (web UI / API), "usb:<file>" (installer page).
    if (!h.manifest_url.empty()) con_printf("  from       %s\n", h.manifest_url.c_str());
    con_printf("Verifying...\n");
    const auto v = img.verify();
    if (v.init.sd_req_count) {
        con_printf("  dat        device_type 0x%04X  sd_req", v.init.device_type);
        for (uint16_t sd : v.init.softdevice_requirements()) con_printf(" 0x%04X", sd);
        con_printf("  crc16 0x%04X (bin 0x%04X)\n", v.init.firmware_crc16, v.bin_crc16);
    }
    con_printf("  result     %s%s\n", v.ok ? "OK" : "FAIL: ", v.error.c_str());
    return v.ok ? 0 : 1;
}

int cmd_probe(int argc, char** argv) {
    ble::Mac mac;
    if (!require_target(mac)) return 1;
    const bool reset = !has_flag(argc, argv, "--no-reset");
    const long wait_s = opt_long(argc, argv, "--wait", 60);
    job::Lease lease("console");
    if (!acquire(lease)) return 1;
    con_printf("Probing %s (waiting up to %ld s; run `start ota` on the repeater now if you haven't).\n"
                "Non-destructive: no START is sent%s.\n",
                mac.str().c_str(), wait_s, reset ? "; SYS_RESET at the end reboots the target into its app" : "");
    ble::ConnParams conn;
    conn.interval_ms = static_cast<uint16_t>(opt_long(argc, argv, "--interval", 0));
    ble::ProbeReport r;
    {
        AbortOnCtrlC watch;
        r = ble::probe(mac, static_cast<uint32_t>(wait_s) * 1000, reset, conn);
    }
    if (!r.ok) {
        con_printf("PROBE FAILED: %s\n", r.error.c_str());
        return 1;
    }
    con_printf("PROBE OK\n");
    print_link(r.link);
    if (!reset) {
        con_printf("Target left in its bootloader. Send `blreset` (or power-cycle) to return it to the app.\n");
    }
    return 0;
}

int cmd_flash(int argc, char** argv) {
    ble::Mac mac;
    TargetConfig tc;
    if (!require_target(mac, &tc)) return 1;
    if (!has_flag(argc, argv, "--yes")) {
        con_printf("This ERASES the target's application and flashes the staged image.\n"
                    "Re-run as: flash --yes [--attempts N] [--prn N] [--force-prn] [--packet N] [--interval MS]\n"
                    "                       [--settle MS] [--wait S] [--wifi on|off]\n"
                    "Ctrl+C or Ctrl+D aborts; before START the target is left untouched.\n");
        return 1;
    }
    job::Lease lease("console");
    if (!acquire(lease)) return 1;
    // Read the target again under the lease: target changes take it too, so
    // this is the target the flash really goes to.
    if (!require_target(mac, &tc)) return 1;
    StagedImage img;
    if (!img.open()) return 1;
    // The staged image is shared by every target, so check it against this
    // one (size limit and ID), as an API flash does (SPEC.md §8).
    const auto v = img.verify(tc.max_app_size);
    if (!v.ok) {
        con_printf("Staged image failed checks: %s. Nothing was touched.\n", v.error.c_str());
        return 1;
    }
    if (!staged_board_ok(img.header().board, tc.board)) {
        con_printf("BOARD_MISMATCH: the staged image is for ID \"%s\", target '%s' is \"%s\". Nothing was touched.\n"
                    "Stage an image for this target, or `target use <id>` to flash another target.\n",
                    img.header().board.c_str(), tc.effective_id().c_str(), tc.board.c_str());
        return 1;
    }
    ble::FlashOptions o;
    o.prn = static_cast<uint16_t>(opt_long(argc, argv, "--prn", dfu::kDefaultPrn));
    o.force_prn = has_flag(argc, argv, "--force-prn");
    o.max_packet = static_cast<uint16_t>(opt_long(argc, argv, "--packet", 0));
    o.start_settle_ms = static_cast<uint32_t>(opt_long(argc, argv, "--settle", 500));
    o.scan_ms = static_cast<uint32_t>(opt_long(argc, argv, "--wait", 600)) * 1000;
    o.conn.interval_ms = static_cast<uint16_t>(opt_long(argc, argv, "--interval", 0));
    const long attempts = opt_long(argc, argv, "--attempts", 3);
    o.attempts = static_cast<uint8_t>(attempts < 1 ? 1 : attempts > 10 ? 10 : attempts);
    con_printf("Staged image OK (%" PRIu32 " B, \"%s\"). Waiting up to %" PRIu32
                " s for %s: run `start ota` on the repeater now. Up to %u attempt(s).\n",
                img.header().bin_size, img.header().version.c_str(), o.scan_ms / 1000, mac.str().c_str(), o.attempts);

    runlog::RunLog* run_log = runlog::idf::open_run_log();
    job::RunContext ctx;
    ctx.seq = run_log ? run_log->next_seq() : 0;
    ctx.target_id = tc.effective_id();
    ctx.started_uptime_s = uptime_s();
    ctx.started_unix = net::unix_time();
    ctx.trigger = "console";
    ctx.source = "staged";
    const uint64_t log_mark = runlog::idf::log_position();
    if (run_log != nullptr) {  // without a run log an abort couldn't be recorded anyway
        runlog::idf::JobMarker marker;
        marker.seq = ctx.seq;
        marker.started_uptime_s = ctx.started_uptime_s;
        std::snprintf(marker.target, sizeof(marker.target), "%s", mac.str().c_str());
        std::snprintf(marker.version, sizeof(marker.version), "%s", img.header().version.c_str());
        runlog::idf::job_begin(marker);
        o.before_transfer = [](uint8_t) { runlog::idf::job_set_stage(runlog::idf::JobStage::Transferring); };
    }

    // SPEC.md §7.1: WiFi stays up during the transfer by default (bench: about
    // 47 s vs 39 s for the T096 image, no failures either way); `--wifi off`
    // stops it. The console is attended, so it skips the M3b run deadline and
    // simply restores WiFi afterwards.
    // A station that had no IP before (offline, or AP only) has nothing to wait
    // for: restore() then just restarts the driver, with the AP (§7.3, §9.5).
    bool wifi_off = false;
    bool was_connected = false;
    const char* wifi_opt = nullptr;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--wifi") == 0) wifi_opt = argv[i + 1];
    }
    if (wifi_opt != nullptr && std::strcmp(wifi_opt, "off") == 0 && net::status().initialised) {
        con_printf("WiFi is off until the flash finishes.\n");
        std::fflush(con_out());
        was_connected = net::status().connected;
        wifi_off = net::stop();
    }

    ble::FlashReport r;
    {
        AbortOnCtrlC watch;
        r = ble::flash(mac, img, img.header().bin_size, img.header().dat_bytes(), v.init, o);
    }

    if (wifi_off) {
        const bool back = net::restore(was_connected ? 30000 : 0);
        con_printf("WiFi %s%s.\n",
                    back ? "restored" : was_connected ? "restarted; still reconnecting in the background" : "restarted",
                    net::status().ap.active ? " (access point up; phones on it rejoin)" : "");
    }

    uint32_t recorded = 0;
    if (run_log != nullptr) {
        ctx.wifi_off = wifi_off;
        const std::string json = runlog::to_json(job::make_run_record(ctx, mac, img, r));
        recorded = run_log->append(json, runlog::idf::log_since(log_mark, runlog::kSlotPayloadMax));
        runlog::idf::job_end();
    }

    if (r.link.mtu) print_link(r.link);
    const auto& t = r.transfer;
    for (size_t i = 0; i < dfu::kTransferPhaseCount; ++i) {
        if (t.phase_ms[i]) {
            con_printf("  %-17s %" PRIu32 " ms\n", dfu::to_string(static_cast<dfu::TransferPhase>(i)), t.phase_ms[i]);
        }
    }
    const uint32_t stream_ms = t.phase_ms[static_cast<size_t>(dfu::TransferPhase::Stream)];
    if (stream_ms) {
        const uint32_t tenths = static_cast<uint32_t>(uint64_t{t.bytes_sent} * 10 / stream_ms);  // 0.1 kB/s
        con_printf("  throughput        %" PRIu32 ".%" PRIu32 " kB/s\n", tenths / 10, tenths % 10);
    }
    if (r.attempts.size() > 1 || !r.ok) {
        for (const auto& a : r.attempts) {
            con_printf("  attempt %u         interval %u ms, PRN %u: %s", a.number, a.params.interval_ms, a.params.prn,
                        a.failure == dfu::FailureKind::None ? "OK" : a.error.c_str());
            if (a.failure != dfu::FailureKind::None) {
                con_printf(" [%s, %" PRIu32 " B acked]", dfu::to_string(a.failure), a.transfer.bytes_acked);
            }
            con_printf("\n");
        }
    }
    if (r.ok) {
        con_printf("FLASH OK in %" PRIu32 ".%" PRIu32 " s%s%s. Check the repeater with `ver`.\n", r.total_ms / 1000,
                    (r.total_ms % 1000) / 100, r.attempts.size() > 1 ? " (after retries)" : "",
                    t.activate_disconnect_seen ? "" : " (no disconnect seen after ACTIVATE)");
        if (recorded) con_printf("Recorded as run #%" PRIu32 " (`run %" PRIu32 "` for details).\n", recorded, recorded);
        if (run_log != nullptr && !recorded) con_printf("Warning: could not write the run record.\n");
        return 0;
    }
    const bool aborted = r.aborted;
    con_printf("FLASH %s after %u attempt(s): %s\n", aborted ? "ABORTED" : "FAILED",
                static_cast<unsigned>(r.attempts.size()), r.error.c_str());
    if (recorded) con_printf("Recorded as run #%" PRIu32 " (`run %" PRIu32 "` for details and log).\n", recorded, recorded);
    if (run_log != nullptr && !recorded) con_printf("Warning: could not write the run record.\n");
    if (r.target_erased) {
        const bool recoverable = r.failure == dfu::FailureKind::LinkOrOverrun ||
                                 r.failure == dfu::FailureKind::Transient ||
                                 r.failure == dfu::FailureKind::StaleSession ||
                                 (aborted && r.sys_reset_after_failure);
        con_printf("The target's app was erased. The staged image is intact; run `flash --yes` again once the "
                    "cause is fixed.%s\n",
                    recoverable ? " OTAFIX waits in BLE OTA, usually at MAC+1."
                                : " Bootloader state unknown: check with `probe --no-reset` before retrying.");
    } else {
        con_printf("The target was not erased.\n");
    }
    return 1;
}

int cmd_runs(int argc, char** argv) {
    runlog::RunLog* run_log = runlog::idf::open_run_log();
    if (run_log == nullptr) {
        con_printf("No runlog partition.\n");
        return 1;
    }
    long limit = argc >= 2 ? std::strtol(argv[1], nullptr, 0) : 20;
    if (limit <= 0) limit = 20;
    const auto runs = run_log->list();
    if (runs.empty()) {
        con_printf("No runs recorded yet.\n");
        return 0;
    }
    con_printf("%5s  %-17s  %7s  %3s  %-6s  %s\n", "RUN", "RESULT", "TIME", "ATT", "ERASED", "VERSION / ERROR");
    long shown = 0;
    for (const auto& s : runs) {
        if (shown++ >= limit) break;
        const std::string result = runlog::json_get_string(s.json, "result");
        const uint64_t ms = runlog::json_get_uint(s.json, "duration_ms");
        size_t attempts = 0;
        for (size_t at = s.json.find("{\"n\":"); at != std::string::npos; at = s.json.find("{\"n\":", at + 1)) {
            ++attempts;
        }
        const std::string err = runlog::json_get_string(s.json, "error");
        con_printf("%5" PRIu32 "  %-17s  %3u.%01us  %3u  %-6s  %s%s%s\n", s.seq, result.c_str(),
                    static_cast<unsigned>(ms / 1000), static_cast<unsigned>((ms % 1000) / 100),
                    static_cast<unsigned>(attempts), runlog::json_get_string(s.json, "target_erased").c_str(),
                    runlog::json_get_string(s.json, "image_version").c_str(), err.empty() ? "" : " / ", err.c_str());
    }
    return 0;
}

int cmd_run(int argc, char** argv) {
    runlog::RunLog* run_log = runlog::idf::open_run_log();
    if (run_log == nullptr || argc < 2) {
        con_printf("Usage: run <N>  (see `runs`)\n");
        return 1;
    }
    runlog::RunSlot slot;
    if (!run_log->get(static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 0)), slot)) {
        con_printf("Run %s not found (rotated out, or never recorded).\n", argv[1]);
        return 1;
    }
    con_printf("run #%" PRIu32 "\n%s\n--- log (%u bytes) ---\n", slot.seq, slot.json.c_str(),
                static_cast<unsigned>(slot.log.size()));
    std::fwrite(slot.log.data(), 1, slot.log.size(), con_out());
    return 0;
}

// `logs on|off` (stored); the REPL applies it at the prompt (see run_and_flush).
std::atomic<bool> g_live_logs{false};

int cmd_logs(int argc, char** argv) {
    if (argc >= 2 && (std::strcmp(argv[1], "on") == 0 || std::strcmp(argv[1], "off") == 0)) {
        const bool on = std::strcmp(argv[1], "on") == 0;
        g_live_logs.store(on);
        const bool saved = config::save_console_log(on);
        con_printf("Live log output at the prompt: %s%s.\n",
                    on ? "on" : "off (still shown while a command runs; `logs` shows recent lines)",
                    saved ? "" : ". Not saved (NVS write failed): this boot only");
        return saved ? 0 : 1;
    }
    const long bytes = argc >= 2 ? std::strtol(argv[1], nullptr, 0) : 4096;
    const std::string tail = runlog::idf::log_tail(static_cast<size_t>(bytes > 0 ? bytes : 4096));
    std::fwrite(tail.data(), 1, tail.size(), con_out());
    return 0;
}

int cmd_blreset(int argc, char** argv) {
    ble::Mac mac;
    if (!require_target(mac)) return 1;
    const long wait_s = opt_long(argc, argv, "--wait", 20);
    job::Lease lease("console");
    if (!acquire(lease)) return 1;
    std::string err;
    bool ok = false;
    {
        AbortOnCtrlC watch;
        ok = ble::reset_bootloader(mac, static_cast<uint32_t>(wait_s) * 1000, err);
    }
    if (!ok) {
        con_printf("blreset failed: %s\n", err.c_str());
        return 1;
    }
    con_printf("SYS_RESET sent.\n");
    return 0;
}

int cmd_job(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "abort") == 0) {
        const job::AbortResult r = job::abort();
        if (!r.was_active) {
            con_printf("No job is running.\n");
            return 1;
        }
        con_printf("Abort requested in %s.%s\n", job::to_string(r.state),
                    r.target_erased ? " The transfer had started: the target's app is erased; flash again to recover."
                                    : "");
        return 0;
    }
    const job::Snapshot s = job::snapshot();
    if (s.id == 0) {
        con_printf("No job since boot. Start one with POST /api/v1/targets/{id}/stage or /flash.\n");
        return 0;
    }
    con_printf("  job        #%" PRIu32 " %s (%s) for '%s'\n", s.id, job::to_string(s.kind), job::to_string(s.source),
                s.target.c_str());
    con_printf("  state      %s%s%s\n", job::to_string(s.state), s.phase.empty() ? "" : " / ", s.phase.c_str());
    if (!s.version.empty()) con_printf("  image      \"%s\"\n", s.version.c_str());
    if (s.bytes_total) {
        con_printf("  progress   %" PRIu32 " / %" PRIu32 " B", s.bytes_done, s.bytes_total);
        if (s.rate_bps) con_printf(", %" PRIu32 " B/s", s.rate_bps);
        con_printf("\n");
    }
    if (s.attempt) con_printf("  attempt    %" PRIu32 " of %" PRIu32 "\n", s.attempt, s.max_attempts);
    if (s.target_erased) con_printf("  target     ERASED (START reached)\n");
    if (!s.error.empty()) con_printf("  error      %s\n", s.error.c_str());
    if (s.run_seq) con_printf("  run        #%" PRIu32 " (`run %" PRIu32 "`)\n", s.run_seq, s.run_seq);
    const char* h = job::holder();
    con_printf("  lease      %s\n", h ? h : "free");
    return 0;
}

int cmd_token(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "rotate") == 0) {
        const std::string t = api::rotate_token();
        if (t.empty()) {
            con_printf("Failed to store a new token.\n");
            return 1;
        }
        con_printf("New API token (the old one stops working):\n%s\n", t.c_str());
        return 0;
    }
    if (argc >= 2 && std::strcmp(argv[1], "clear") == 0) {
        const bool ok = api::clear_token();
        con_printf("%s\n", ok ? "Token cleared: the API is open (no token needed). `token rotate` sets one again."
                              : "Failed to clear the token.");
        if (ok) {
            const net::Status st = net::status();
            print_ap_warning("Warning: ", st.ap.enabled, st.ap.open, false, st.ap.active);
        }
        return ok ? 0 : 1;
    }
    std::array<uint8_t, 32> h{};
    con_printf("API %s. `token rotate` sets a new token; `token clear` turns the token off.\n",
                config::load_token_hash(h) ? "token required" : "open: no token set");
    return 0;
}

#if CONFIG_DFU32_SSH
// `ssh` (SPEC.md §10.5.10). Proof of concept: no `ssh port` yet (port 22).
constexpr const char* kSshUsage = "Usage: ssh [on | off | key <type> <base64> [comment] | key clear | hostkey new]";

void print_ssh_status() {
    const sshd::Status st = sshd::status();
    const net::Status ns = net::status();
    if (!st.enabled) {
        con_printf("SSH:         off\n");
    } else if (st.listening) {
        con_printf("SSH:         on, listening on port %u\n", static_cast<unsigned>(st.port));
    } else {
        con_printf("SSH:         on, not listening: %s\n", st.not_listening_why.c_str());
    }
    con_printf("connect:     ssh dfu32@%s.local%s%s\n", ns.hostname.c_str(), ns.ip.empty() ? "" : "  or  ssh dfu32@",
               ns.ip.c_str());
    if (st.key_line.empty()) {
        con_printf("public key:  none\n");
    } else {
        const size_t sp = st.key_line.find(' ');
        const size_t sp2 = st.key_line.find(' ', sp + 1);
        con_printf("public key:  %s %s%s%s\n", st.key_line.substr(0, sp).c_str(), st.key_fingerprint.c_str(),
                   sp2 == std::string::npos ? "" : " ", sp2 == std::string::npos ? "" : st.key_line.substr(sp2 + 1).c_str());
    }
    con_printf("password:    %s\n", st.password_login ? "the API token (a token is set)" : "none (no API token is set)");
    con_printf("host key:    %s\n",
               st.hostkey_fingerprint.empty() ? "(made when SSH first listens)" : st.hostkey_fingerprint.c_str());
    if (st.session) {
        con_printf("session:     from %s%s%s, %" PRIu32 " s%s%s%s\n", st.session_from.c_str(),
                   st.session_user.empty() ? "" : " as ", st.session_user.c_str(), st.session_age_s,
                   st.session_command.empty() ? "" : ", running '", st.session_command.c_str(),
                   st.session_command.empty() ? "" : "'");
    } else if (st.detached_command) {
        con_printf("session:     none; '%s' from a closed session is still running\n", st.session_command.c_str());
    } else {
        con_printf("session:     none\n");
    }
}

int cmd_ssh(int argc, char** argv) {
    if (!sshd::built_in()) {
        con_printf("SSH is not in this build.\n");
        return 1;
    }
    if (argc == 1) {
        print_ssh_status();
        return 0;
    }
    const std::string sub = argv[1];
    std::string err;
    if ((sub == "on" || sub == "off") && argc == 2) {
        err = sshd::set_enabled(sub == "on");
        if (err.empty()) con_printf("SSH %s.\n", sub.c_str());
    } else if (sub == "key" && argc == 3 && std::strcmp(argv[2], "clear") == 0) {
        err = sshd::set_key("");
        if (err.empty()) con_printf("SSH key cleared.\n");
    } else if (sub == "key" && argc >= 4) {
        std::string line;
        for (int i = 2; i < argc; ++i) line += (i > 2 ? " " : "") + std::string(argv[i]);
        err = sshd::set_key(line);
        if (err.empty()) {
            const sshd::Status st = sshd::status();
            con_printf("SSH key set: %s %s\n", st.key_line.substr(0, st.key_line.find(' ')).c_str(),
                       st.key_fingerprint.c_str());
        }
    } else if (sub == "hostkey" && argc == 3 && std::strcmp(argv[2], "new") == 0) {
        std::string fp;
        err = sshd::new_hostkey(fp);
        if (err.empty()) {
            con_printf("SSH host key replaced: %s\n", fp.empty() ? "(made when SSH next listens)" : fp.c_str());
        }
    } else {
        con_printf("%s\n", kSshUsage);
        return 1;
    }
    if (!err.empty()) {
        con_printf("Not saved: %s\n", err.c_str());
        return 1;
    }
    print_ssh_status();
    return 0;
}

#else  // !CONFIG_DFU32_SSH: the 4 MB boards, whose app slot has no room for it

int cmd_ssh(int, char**) {
    con_printf("SSH is not in this build.\n");
    return 1;
}

#endif  // CONFIG_DFU32_SSH

void (*g_on_improv_start)() = nullptr;  // start_console()'s hook

int cmd_improv(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "start") == 0) {
        if (!improv::open(improv::Window::Console)) {
            con_printf("Could not open Improv BLE (disabled in this build, or BLE is busy: see `job`).\n");
            return 1;
        }
        if (g_on_improv_start != nullptr) g_on_improv_start();
        con_printf("Improv BLE open: set WiFi from Home Assistant or https://www.improv-wifi.com/ "
                    "(`improv stop` closes it).\n");
        return 0;
    }
    if (argc >= 2 && std::strcmp(argv[1], "stop") == 0) {
        con_printf("%s\n", improv::close() ? "Improv BLE closing." : "Improv BLE is not open.");
        return 0;
    }
    static const char* const kStates[] = {"stopped", "awaiting authorization", "waiting for WiFi settings",
                                          "connecting", "provisioned"};
    const improv::Snapshot snap = improv::snapshot();
    const auto st = static_cast<unsigned>(snap.state);
    if (snap.active) {
        con_printf("Improv BLE open: %s\n", st < 5 ? kStates[st] : "?");
    } else {
        con_printf("Improv BLE closed (`improv start` opens it)\n");
    }
    con_printf("Improv Serial always on, on this port (the installer page uses it)\n");
    return 0;
}

// ---- access-point fallback (SPEC.md §9.5) -------------------------------------------

/// The `ap` status table. Mode, password, delay and idle limit are the saved settings (a
/// change applies 1.5 s later, or after a transfer); state, clients and the
/// pause are net's live view. Never prints the password.
void print_ap_status(const api::DeviceConfig& dc) {
    const net::Status st = net::status();
    const bool open = dc.ap_password.empty();
    con_printf("  ap mode    %s\n", !dc.ap_enabled ? "off" : open ? "on, open" : "on, WPA2");
    con_printf("  delay      %" PRIu32 " s\n", dc.ap_delay_s);
    // Up unused this long -> down (§9.5): whole minutes as "30 min", 0 as "off".
    con_printf("  idle       ");
    if (dc.ap_idle_s == 0) con_printf("off\n");
    else if (dc.ap_idle_s % 60 == 0) con_printf("%" PRIu32 " min\n", dc.ap_idle_s / 60);
    else con_printf("%" PRIu32 " s\n", dc.ap_idle_s);
    con_printf("  state      ");
    if (st.stopped) {
        con_printf("stopped for a transfer");
    } else if (st.ap.active) {
        con_printf("up: \"%s\", %s, %u of %u clients", st.hostname.c_str(), ap::kUrl, st.ap.clients,
                    ap::kMaxClients);
    } else if (!dc.ap_enabled) {
        con_printf("off");
    } else if (st.ap.up_in_s >= 0) {
        con_printf("standby: comes up in %" PRId64 " s if WiFi stays down", st.ap.up_in_s);
    } else {
        con_printf("standby%s", st.connected ? " (station connected)" : "");
    }
    // "netif": the AP can't run this boot; "start": retried every 10 s.
    if (st.ap.fault != nullptr) con_printf(" [fault: %s]", st.ap.fault);
    con_printf("\n");
    if (st.ap.sta_paused) con_printf("  station    retries paused while a phone is on the access point\n");
    std::array<uint8_t, 32> h{};
    print_ap_warning("  warning    ", dc.ap_enabled, open, config::load_token_hash(h), st.ap.active);
}

int cmd_ap(int argc, char** argv) {
    ap::Command c = ap::parse_command(argc, argv);
    if (c.kind == ap::Command::Kind::Usage) {
        con_printf("%s\n", ap::kUsage);
        return 1;
    }
    if (c.kind == ap::Command::Kind::Invalid) {
        con_printf("Not saved: %s\n", c.error.c_str());
        return 1;
    }
    if (!net::status().ap.supported) {
        improv::wipe(c.password);
        con_printf("AP mode is not in this build.\n");
        return 1;
    }
    api::DeviceConfig dc;
    if (c.kind == ap::Command::Kind::Status) {
        if (!config::load_device(dc)) {
            con_printf("Failed to read settings from NVS\n");
            return 1;
        }
    } else {
        // One read-modify-write under config's lock that changes only this
        // field, so a PUT /config made meanwhile isn't lost.
        const std::string e = config::update_device(
            [&c](api::DeviceConfig& d) {
                switch (c.kind) {
                    case ap::Command::Kind::On: d.ap_enabled = true; break;
                    case ap::Command::Kind::Off: d.ap_enabled = false; break;
                    case ap::Command::Kind::SetPassword: d.ap_password = c.password; break;
                    case ap::Command::Kind::ClearPassword: d.ap_password.clear(); break;
                    case ap::Command::Kind::Delay: d.ap_delay_s = c.delay_s; break;
                    case ap::Command::Kind::Idle: d.ap_idle_s = c.idle_s; break;
                    default: break;
                }
                return std::string();
            },
            &dc);
        improv::wipe(c.password);
        if (!e.empty()) {
            con_printf("Not saved: %s\n", e.c_str());
            return 1;
        }
        // Saved first, applied 1.5 s later by net (no reboot); while stopped,
        // at restore(). Only a password change deauthenticates clients.
        net::ApSettings s{dc.ap_enabled, dc.ap_password, dc.ap_delay_s, dc.ap_idle_s};
        net::set_ap(s);
        improv::wipe(s.password);
        // Fixed first lines: the installer page and scripts match them (§9.5).
        switch (c.kind) {
            case ap::Command::Kind::On: con_printf("AP mode on.\n"); break;
            case ap::Command::Kind::Off: con_printf("AP mode off.\n"); break;
            case ap::Command::Kind::SetPassword: con_printf("AP password set.\n"); break;
            case ap::Command::Kind::ClearPassword:
                con_printf("AP password cleared: the access point is open.\n");
                break;
            case ap::Command::Kind::Idle:
                if (dc.ap_idle_s == 0) con_printf("AP idle limit off.\n");
                else con_printf("AP idle limit %" PRIu32 " s.\n", dc.ap_idle_s);
                break;
            default: con_printf("AP delay %" PRIu32 " s.\n", dc.ap_delay_s); break;
        }
        if (net::status().stopped) con_printf("Applies when WiFi comes back after the transfer.\n");
    }
    print_ap_status(dc);
    improv::wipe(dc.ap_password);
    return 0;
}

// linenoise redraws the prompt with a raw write() that starts with "\r" and
// "erase to end of line". Anything still in the stdio buffer at that point is
// overwritten or appears after the prompt, so flush before returning.
// Log output is on while the command runs (see the top of this file) and back
// to the `logs on|off` setting once it returns to the prompt.
int run_and_flush(void* context, int argc, char** argv) {
    const auto fn = reinterpret_cast<esp_console_cmd_func_t>(context);
    runlog::idf::log_console_output(true);
    const int ret = fn(argc, argv);
    std::fflush(con_out());
    fsync(fileno(con_out()));
    runlog::idf::log_console_output(g_live_logs.load());
    return ret;
}

// The `ap` hint is the argument part of ap::kUsage, so the two can't drift apart.
constexpr std::string_view kApUsagePrefix = "Usage: ap ";
static_assert(std::string_view(ap::kUsage).substr(0, kApUsagePrefix.size()) == kApUsagePrefix);

// DFU32's own table of the commands, filled by reg() once at start and only
// read after. An SSH session dispatches through it (run_remote_line) rather
// than esp_console_run(), which copies every line into one static buffer that
// the serial REPL uses at the same time.
#if CONFIG_DFU32_SSH
struct Cmd {
    const char* name;
    const char* help;
    const char* hint;
    esp_console_cmd_func_t fn;
};
std::vector<Cmd> g_cmds;
#endif

void reg(const char* name, const char* help, const char* hint, esp_console_cmd_func_t fn) {
#if CONFIG_DFU32_SSH
    g_cmds.push_back(Cmd{name, help, hint, fn});
#endif
    esp_console_cmd_t cmd{};
    cmd.command = name;
    cmd.help = help;
    cmd.hint = hint;
    cmd.func_w_context = &run_and_flush;
    cmd.context = reinterpret_cast<void*>(fn);
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

// ---- REPL ----------------------------------------------------------------------
//
// esp_console_new_repl_stdio would let linenoise read stdin itself; here it
// reads from console_io instead, whose reader has already taken out any
// Improv Serial frames (SPEC.md §9.2). The loop is the stock REPL's.

constexpr size_t kMaxLine = 256;
constexpr const char* kPromptPlain = "dfu32> ";
#if CONFIG_LOG_COLORS
constexpr const char* kPromptColor = LOG_COLOR_I "dfu32> " LOG_RESET_COLOR;
#else
constexpr const char* kPromptColor = "dfu32> ";
#endif

/// linenoiseProbe() through console_io: asks the terminal for its status
/// (ESC [5n) and waits up to 500 ms for ESC [0n. No answer means no escape
/// sequences, so line editing is off, as with the stock REPL.
bool terminal_answers() {
    std::fputs("\x1b[5n", con_out());
    std::fflush(con_out());
    fsync(fileno(con_out()));
    const int64_t until_us = esp_timer_get_time() + 500000;
    size_t got = 0;
    while (got < 4) {
        const int64_t left_us = until_us - esp_timer_get_time();
        if (left_us <= 0) return false;
        char c = 0;
        if (console_io::read(&c, 1, pdMS_TO_TICKS(left_us / 1000) + 1) == 0) continue;
        if (got == 0 && c != 0x1b) continue;  // something else first: keep waiting
        ++got;
    }
    return true;
}

void repl_task(void*) {
    const bool smart = terminal_answers();
    if (!smart) linenoiseSetDumbMode(1);
    const char* prompt = smart ? kPromptColor : kPromptPlain;
    con_printf("\nType 'help' to get the list of commands.\n"
                "Use UP/DOWN arrows to navigate through command history.\n"
                "Press TAB when typing command name to auto-complete.\n");
    if (!smart) {
        con_printf("\nYour terminal application does not support escape sequences.\n"
                    "Line editing and history features are disabled.\n");
    }
    // The last boot line on the console (the bench waits for it), then the
    // prompt takes over the console.
    ESP_LOGI(TAG, "console ready; type 'help'");
    g_live_logs.store(config::load_console_log());
    if (!g_live_logs.load()) {
        con_printf("Live log output is off at the prompt: `logs` shows recent lines, `logs on` turns it on.\n");
    }
    std::fflush(con_out());
    runlog::idf::log_console_output(g_live_logs.load());
    for (;;) {
        char* line = linenoise(prompt);
        if (line == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(10));  // input backend gone (USB host lost): don't spin
            continue;
        }
        linenoiseHistoryAdd(line);
        int ret = 0;
        const esp_err_t err = esp_console_run(line, &ret);
        if (err == ESP_ERR_NOT_FOUND) {
            con_printf("Unrecognized command\n");
        } else if (err == ESP_OK && ret != ESP_OK) {
            con_printf("Command returned non-zero error code: 0x%x\n", ret);
        } else if (err != ESP_OK && err != ESP_ERR_INVALID_ARG) {  // INVALID_ARG: empty line
            con_printf("Internal error: 0x%x\n", static_cast<unsigned>(err));
        }
        linenoiseFree(line);
    }
}


#if CONFIG_DFU32_SSH
int run_remote_line(const char* line, FILE* out, const sshd::Input& in, bool& unknown) {
    unknown = false;
    std::vector<char> buf(line, line + std::strlen(line) + 1);
    std::array<char*, 32> argv{};
    const size_t argc = esp_console_split_argv(buf.data(), argv.data(), argv.size());
    if (argc == 0) return 0;
    // This task's console is the session from here until the command returns.
    t_out = out;
    t_in_read = in.read;
    t_in_ctx = in.ctx;
    int ret = 0;
    const std::string_view name = argv[0];
    if (name == "help") {
        for (const Cmd& c : g_cmds) con_printf("%s %s\n  %s\n\n", c.name, c.hint != nullptr ? c.hint : "", c.help);
        con_printf("exit  (or logout, quit, Ctrl+D) ends the session.\n");
    } else if (name == "wifi" && argc >= 2) {
        // SPEC.md §10.5.8: a wrong network would cut the session with no way back.
        con_printf("Not over SSH: a wrong network would cut this session with no way back. Use the web UI's WiFi "
                   "view, which puts the previous network back if the new one fails, or the USB console.\n");
        ret = 1;
    } else if (name == "logs" && argc >= 2 && (std::strcmp(argv[1], "on") == 0 || std::strcmp(argv[1], "off") == 0)) {
        con_printf("Over SSH, log lines are shown while a command runs; `logs [bytes]` shows recent ones. (`logs "
                   "on|off` is the serial console's setting.)\n");
        ret = 1;
    } else {
        const Cmd* found = nullptr;
        for (const Cmd& c : g_cmds) {
            if (name == c.name) found = &c;
        }
        if (found == nullptr) {
            con_printf("Unrecognized command\n");
            unknown = true;
        } else {
            ret = found->fn(static_cast<int>(argc), argv.data());
        }
    }
    std::fflush(out);
    t_out = nullptr;
    t_in_read = nullptr;
    t_in_ctx = nullptr;
    return ret;
}
#endif  // CONFIG_DFU32_SSH

}  // namespace

void start_console(void (*on_improv_start)()) {
    g_on_improv_start = on_improv_start;
    esp_console_config_t cc = ESP_CONSOLE_CONFIG_DEFAULT();
    cc.max_cmdline_length = kMaxLine;
#if CONFIG_LOG_COLORS
    cc.hint_color = std::atoi(LOG_COLOR_CYAN);
#else
    cc.hint_color = -1;
#endif
    ESP_ERROR_CHECK(esp_console_init(&cc));
    ESP_ERROR_CHECK(esp_console_register_help_command());
    linenoiseSetMultiLine(1);
    linenoiseSetCompletionCallback(&esp_console_get_completion);
    linenoiseSetHintsCallback(reinterpret_cast<linenoiseHintsCallback*>(&esp_console_get_hint));
    linenoiseHistorySetMaxLen(32);
    linenoiseSetMaxLineLen(kMaxLine);
    linenoiseSetReadFunction(&console_io::linenoise_read);

    reg("target",
        "Show or set the default target (BLE MAC, board, manifest URL, id, max app size); list, add, pick or delete "
        "targets. check, stage, probe, flash and blreset use the default target.",
        "[list | use <id> | add <id> [<MAC> [random|public]] | <MAC> [random|public] | board <ID> | url <manifest-url>"
        " | id <slug> | maxapp <bytes> | clear | delete <id>]",
        &cmd_target);
    reg("wifi", "Show WiFi status, or join a network (stored for later boots).", "[<ssid> [password] | forget]",
        &cmd_wifi);
    reg("check", "Fetch the target's manifest and compare it with the board and the staged image (writes nothing).",
        "[manifest-url]", &cmd_check);
    reg("stage", "Download, verify and stage the target's image from its manifest.", "[manifest-url] [--force]",
        &cmd_stage);
    reg("scan", "List BLE advertisers (address, type, RSSI, DFU service, name).", "[seconds]", &cmd_scan);
    reg("staged", "Show and verify the image in the staging partition.", nullptr, &cmd_staged);
    reg("probe",
        "Non-destructive link test: enter the bootloader, report MTU / packet size / PHY / bootloader version, "
        "then SYS_RESET back to the app.",
        "[--no-reset] [--interval MS] [--wait S]", &cmd_probe);
    reg("flash", "Flash the staged image to the target (erases its app), retrying up to --attempts times.",
        "--yes [--attempts N] [--prn N] [--force-prn] [--packet N] [--interval MS] [--settle MS] [--wait S] "
        "[--wifi on|off]",
        &cmd_flash);
    reg("runs", "List recorded flash runs (newest first).", "[count]", &cmd_runs);
    reg("run", "Show one run record and its log tail.", "<N>", &cmd_run);
    reg("logs",
        "Show recent captured log output, or turn live log output at the prompt on or off (stored; shown while a "
        "command runs either way).",
        "[bytes | on | off]", &cmd_logs);
    reg("blreset", "Send SYS_RESET to the target's bootloader (recover a stuck session).", "[--wait S]",
        &cmd_blreset);
    reg("job", "Show the current (or last) API job, or abort it.", "[abort]", &cmd_job);
    reg("token", "API token: show whether one is required, set one, or turn it off.", "[rotate | clear]", &cmd_token);
    reg("improv", "Improv WiFi provisioning: show state, open or close Improv BLE.", "[start | stop]", &cmd_improv);
    reg("ap", "WiFi access-point fallback: show it, turn it on or off, set its password, start delay or idle limit.",
        ap::kUsage + kApUsagePrefix.size(), &cmd_ap);
#if CONFIG_DFU32_SSH
    reg("ssh", "SSH console (SPEC.md 10.5): show it, turn it on or off, set the public key, make a new host key.",
        kSshUsage + std::string_view("Usage: ssh ").size(), &cmd_ssh);
#else
    reg("ssh", "SSH console (not in this build).", nullptr, &cmd_ssh);
#endif

    // HTTP client and manifest parsing run on this task.
    if (xTaskCreate(&repl_task, "console_repl", 12288, nullptr, 2, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "console task failed to start");
    }
}

int console_run_remote(const char* line, FILE* out, const sshd::Input& in, bool& unknown) {
#if CONFIG_DFU32_SSH
    return run_remote_line(line, out, in, unknown);
#else
    (void)line;
    (void)out;
    (void)in;
    unknown = true;
    return 1;
#endif
}

}  // namespace dfu32
