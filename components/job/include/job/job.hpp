// SPDX-License-Identifier: MIT
//
// The orchestrator (SPEC.md §7): one job at a time, run on its own task.
//  - stage: fetch + verify into the staging partition;
//  - flash: (fetch or reuse) -> verify -> precheck -> arm and wait for the
//    target -> radio handover -> DFU -> restore WiFi -> run record.
// It also owns the device-wide "BLE / staging busy" lease, so the console and
// the API's scan endpoint can't collide with a job (409 Busy). The live BLE
// monitor (SPEC.md §10.4.2) is the exception: it scans without holding the
// lease, and anything that takes the lease for the radio stops it first.
#pragma once

#include <cstdint>
#include <string>

#include "dfu32_core/job.hpp"
#include "dfu32_core/target_config.hpp"
#include "dfu_ble/dfu_ble.hpp"
#include "runlog/run_record.hpp"
#include "staging/staging.hpp"

namespace dfu32::job {

/// Starts the job task. Call once, after BLE and net are up.
bool init();

// ---- busy lease ----------------------------------------------------------------------

/// What a holder needs the lease for. Config writes (target PUT/DELETE, the
/// default target) don't use the radio, so they leave the live monitor
/// scanning (SPEC.md §10.4.2); everything else stops it.
enum class Uses : uint8_t { Radio, Config };

/// Takes the device-wide lease for work outside a job (console flash/stage/
/// scan/probe, API scan). False if a job or another holder has it. With
/// Uses::Radio, a running monitor scan is stopped before this returns (up to
/// about 2 s, while an active scan window finishes).
bool try_acquire(const char* who, Uses uses = Uses::Radio);
void release();
/// Current holder ("job", "console", "scan"), or nullptr when free. The
/// monitor is never a holder.
const char* holder();

/// RAII form of try_acquire()/release().
class Lease {
public:
    explicit Lease(const char* who, Uses uses = Uses::Radio) : ok_(try_acquire(who, uses)) {}
    ~Lease() {
        if (ok_) release();
    }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    bool ok() const { return ok_; }
    /// Keep holding it past this object (e.g. until a reboot that is about to
    /// happen): the destructor then leaves it alone.
    void keep() { ok_ = false; }

private:
    bool ok_;
};

// ---- the live monitor's hold on the radio (SPEC.md §10.4.2) ----------------------------

/// Asks the monitor to stop scanning; it must not block. The monitor then
/// calls monitor_end() once its scan has stopped.
using PreemptFn = void (*)();
void set_monitor_preempt(PreemptFn fn);
/// Called by the monitor before each scan window: true if the radio is free
/// for it (no holder, or only a config write), and from then on an acquirer
/// that needs the radio preempts it. False while another holder has it.
bool monitor_begin();
/// The monitor's scan has stopped (preempted, or the session ended).
void monitor_end();

// ---- jobs ----------------------------------------------------------------------------

enum class SubmitResult : uint8_t { Ok, Busy, Invalid };

/// Queues a stage job for `target`. Invalid (with `why`) if the target has no
/// board or manifest URL.
SubmitResult submit_stage(const TargetConfig& target, const StageRequest& req, std::string& why,
                          uint32_t& job_id);

/// Queues a flash job (arm, then wait). Invalid if the target has no MAC, or
/// (source=manifest) no board / manifest URL.
SubmitResult submit_flash(const TargetConfig& target, const FlashRequest& req, std::string& why, uint32_t& job_id);

struct AbortResult {
    bool was_active = false;
    State state = State::Idle;   // state when the abort was requested
    bool target_erased = false;  // START was reached: the target's app is gone
};
/// Asks the running job to stop at its next check point.
AbortResult abort();

/// Current or last job (thread-safe copy).
Snapshot snapshot();

/// True while a job is running (not Idle and not finished).
bool busy();

// ---- run records (shared with the console's flash) -----------------------------------

struct RunContext {
    uint32_t seq = 0;
    std::string target_id;
    uint32_t started_uptime_s = 0;
    uint64_t started_unix = 0;
    bool wifi_off = false;
    const char* trigger = "";
    const char* source = "";
};

runlog::RunRecord make_run_record(const RunContext& ctx, const ble::Mac& mac, const StagedImage& img,
                                  const ble::FlashReport& r);

// ---- fault injection (CONFIG_DFU32_DEBUG_ENDPOINTS, SPEC.md §14.2) --------------------

struct Faults {
    bool restore_fail = false;  // the next restore "fails" twice -> restore watchdog reboots
    uint32_t deadline_s = 0;    // the next flash uses this run deadline instead
    uint32_t stall_s = 0;       // the next handover blocks this long without a heartbeat
};
/// Armed for the next flash job only.
void set_faults(const Faults& f);
Faults faults();

}  // namespace dfu32::job
