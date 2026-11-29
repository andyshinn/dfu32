// SPDX-License-Identifier: MIT
#include "monitor/monitor.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <string>

#include "config/config.hpp"
#include "dfu_ble/dfu_ble.hpp"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "job/job.hpp"

namespace dfu32::monitor {
namespace {

constexpr const char* TAG = "monitor";
constexpr uint32_t kTaskStack = 6144;  // NVS reads (the default target) and logging
constexpr uint64_t kGraceMs = 10000;        // keeps running this long after the last viewer
constexpr uint64_t kTickMs = 1000;          // snapshot tick
constexpr uint32_t kActiveMs = 2000;        // active window (names from scan responses)
constexpr uint32_t kPassiveMs = 28000;      // passive window
constexpr uint64_t kPassiveShortMs = 8000;  // ... while a new device still has no name
constexpr uint32_t kPollMs = 100;           // window loop wake-up
constexpr uint32_t kBusyPollMs = 250;       // waiting for the radio

enum class RadioState : uint8_t { Off, Scanning, Busy };

// Guards the table and everything below it. Never held across a NimBLE call:
// the report observer takes it on NimBLE's host task.
std::mutex g_mu;
Table* g_table = nullptr;   // allocated on the first session, kept for the boot (its name cache)
uint32_t g_seq = 0;
uint32_t g_viewers = 0;
uint64_t g_grace_until_ms = 0;

TaskHandle_t g_task = nullptr;
std::atomic<bool> g_session{false};       // a session is running (viewers or grace)
std::atomic<bool> g_in_window{false};     // one of our scan windows is running
std::atomic<bool> g_window_active{false}; // ... and it is an active one
std::atomic<bool> g_preempt_req{false};
std::atomic<RadioState> g_radio{RadioState::Off};
uint32_t g_targets_gen = 0;               // monitor task only

uint64_t now_ms() { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }

Addr to_addr(const ble::Mac& m) {
    Addr a = 0;
    for (int i = 5; i >= 0; --i) a = (a << 8) | m.val[static_cast<size_t>(i)];  // val is LSB first
    return a;
}

void wake() {
    if (g_task != nullptr) xTaskNotifyGive(g_task);
}

/// Sleeps up to `ms`, waking early on a viewer change or a preemption.
void nap(uint32_t ms) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms)); }

bool wanted() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_viewers > 0 || now_ms() < g_grace_until_ms;
}

// ---- callbacks from other tasks -----------------------------------------------------

void on_preempt() {
    g_preempt_req.store(true);
    wake();
}

void on_report(const ble::Report& r) {
    if (!g_session.load()) return;
    const bool window = g_in_window.load();
    // Our own windows, or a target search's (the job feed). Not the one-shot
    // scan's: that is a different holder's business.
    if (!window && !ble::target_search_active()) return;
    Sample s;
    s.addr = to_addr(r.mac);
    s.addr_type = r.mac.type;
    s.rssi = r.rssi;
    s.has_rssi = r.has_rssi;
    s.name = r.name;
    s.connectable = r.connectable;
    s.dfu_service = r.dfu_service;
    const bool active = window && g_window_active.load();
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_table != nullptr) g_table->observe(s, now_ms(), active);
}

// ---- the monitor task -------------------------------------------------------------

/// Re-reads the default target when the stored targets changed (or `force`).
void refresh_target(bool force) {
    const uint32_t gen = config::targets_generation();
    if (!force && gen == g_targets_gen) return;
    g_targets_gen = gen;
    TargetConfig t;
    bool found = false;
    std::optional<Addr> app;
    std::string id;
    if (config::load_default_target(t, found) && found) {
        Addr a = 0;
        if (!t.mac.empty() && parse_addr(t.mac, a)) {
            app = a;
            id = t.effective_id();
        }
    }
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_table == nullptr) return;
    if (g_table->target() != app || g_table->target_id() != id) g_table->set_target(app, std::move(id));
}

uint64_t g_next_tick_ms = 0;

void tick_if_due() {
    const uint64_t now = now_ms();
    if (now < g_next_tick_ms) return;
    g_next_tick_ms = now + kTickMs;
    refresh_target(false);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_table != nullptr) g_table->expire(now);
        ++g_seq;
    }
}

bool begin_session() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_table == nullptr) {
            // PSRAM if the board has it: the table and name cache are ~10 KB.
            void* mem = heap_caps_malloc_prefer(sizeof(Table), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                MALLOC_CAP_8BIT);
            if (mem == nullptr) {
                ESP_LOGE(TAG, "no memory for the monitor table");
                return false;
            }
            g_table = new (mem) Table();
        }
        g_table->clear();
    }
    refresh_target(true);
    ble::set_search_reports_all(true);
    g_next_tick_ms = 0;
    g_session.store(true);
    ESP_LOGI(TAG, "monitor started");
    return true;
}

void end_session() {
    g_session.store(false);
    ble::set_search_reports_all(false);
    g_radio.store(RadioState::Off);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_table != nullptr) g_table->clear();  // min/max and history describe one session
    }
    ESP_LOGI(TAG, "monitor stopped");
}

/// Runs one scan window. Returns false if it was preempted or the session
/// ended (the radio is then given back).
bool run_window(bool active) {
    const uint32_t duration = active ? kActiveMs : kPassiveMs;
    g_window_active.store(active);
    if (!ble::monitor_scan_start(active, duration)) {
        nap(1000);  // don't spin on a radio that won't start
        return false;
    }
    g_in_window.store(true);
    const uint64_t start = now_ms();
    const uint64_t hard_stop = start + duration + 2000;  // the window should end by itself
    bool keep = true;
    while (ble::scan_running()) {
        nap(kPollMs);
        tick_if_due();
        const uint64_t now = now_ms();
        if (now >= hard_stop) break;
        // An active window always runs to its end (never stop() during one).
        if (active) continue;
        if (g_preempt_req.load() || !wanted()) {
            keep = false;
            break;
        }
        bool want_name = false;
        if (now - start >= kPassiveShortMs) {
            std::lock_guard<std::mutex> lk(g_mu);
            want_name = g_table->wants_name_window(now);
        }
        if (want_name) break;  // go active early for a nameless newcomer
    }
    g_in_window.store(false);
    ble::monitor_scan_stop();
    if (active) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_table->active_window_done();
    }
    return keep && !g_preempt_req.load() && wanted();
}

void task(void*) {
    bool need_active = true;
    for (;;) {
        if (!wanted()) {
            if (g_session.load()) end_session();
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);  // until a viewer comes
            continue;
        }
        if (!g_session.load()) {
            if (!begin_session()) {
                nap(5000);
                continue;
            }
            need_active = true;  // every session starts with names
        }
        tick_if_due();
        // A request can only be meant for us once monitor_begin() has marked us
        // as scanning, so anything left in the flag now is stale: an acquirer
        // that saw us scanning but called on_preempt() only after our
        // monitor_end(). Left set, it would cut the next window short for nothing.
        g_preempt_req.store(false);
        if (!job::monitor_begin()) {
            g_radio.store(RadioState::Busy);
            need_active = true;  // every resume too
            nap(kBusyPollMs);
            continue;
        }
        g_radio.store(RadioState::Scanning);
        // Windows follow each other while the radio stays ours: active, passive, ...
        for (;;) {
            const bool active = need_active;
            if (!run_window(active)) break;
            need_active = !active;
            tick_if_due();
        }
        job::monitor_end();  // the radio is free for whoever preempted us
        g_radio.store(RadioState::Busy);
        need_active = true;
    }
}

}  // namespace

bool init() {
    if (g_task != nullptr) return true;
    if (xTaskCreate(&task, "monitor", kTaskStack, nullptr, 4, &g_task) != pdPASS) {
        ESP_LOGE(TAG, "monitor task create failed");
        g_task = nullptr;
        return false;
    }
    job::set_monitor_preempt(&on_preempt);
    ble::set_report_observer(&on_report);
    return true;
}

Viewer::Viewer() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ++g_viewers;
    }
    wake();
}

Viewer::~Viewer() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_viewers > 0 && --g_viewers == 0) g_grace_until_ms = now_ms() + kGraceMs;
    }
    wake();
}

Snapshot snapshot(const Filters& f) {
    Snapshot out;
    const char* holder = job::holder();
    const RadioState radio = g_radio.load();
    const bool search = ble::target_search_active();
    const uint64_t now = now_ms();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_table != nullptr && g_session.load()) out.view = g_table->view(f, now);
        out.meta.seq = g_seq;
        if (g_table != nullptr && g_table->target()) {
            out.meta.target_mac = g_table->target();
            out.meta.target_id = g_table->target_id();
        }
    }
    out.meta.uptime_ms = now;
    if (radio == RadioState::Busy) {
        out.meta.state = search ? "job_scan" : "busy";
        out.meta.holder = holder;
    } else {
        out.meta.state = "scanning";  // or about to: the first window is starting
    }
    return out;
}

uint32_t wait_tick(uint32_t seq, uint32_t timeout_ms) {
    // Polled: a condition variable costs about 650 B of flash (SPEC.md §12.1),
    // and 50 ms against a 1 s tick is plenty.
    constexpr uint32_t kStepMs = 50;
    for (uint32_t waited = 0;; waited += kStepMs) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_seq != seq || waited >= timeout_ms) return g_seq;
        }
        vTaskDelay(pdMS_TO_TICKS(kStepMs));
    }
}

}  // namespace dfu32::monitor
