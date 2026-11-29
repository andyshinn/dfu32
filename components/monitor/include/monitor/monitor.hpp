// SPDX-License-Identifier: MIT
//
// The live BLE signal monitor's runtime (SPEC.md §10.4.1, §10.4.2). There is
// one monitor on the device. It runs while it has at least one viewer (the
// console `monitor` command, an HTTP stream or poll) and for 10 s after the
// last one leaves. It scans in 2 s active / 28 s passive windows without
// holding the device-wide lease: anything that takes the lease for the radio
// stops it (job::try_acquire), and it resumes by itself when the lease is
// free. While a target search runs (a job's, or a console flash/probe), that
// scan's reports feed the table instead.
#pragma once

#include <cstdint>

#include "dfu32_core/ble_monitor.hpp"

namespace dfu32::monitor {

/// Starts the monitor task (idle until the first viewer). Call once, after
/// ble::init() and job::init().
bool init();

/// Counts as a viewer while alive.
class Viewer {
public:
    Viewer();
    ~Viewer();
    Viewer(const Viewer&) = delete;
    Viewer& operator=(const Viewer&) = delete;
};

struct Snapshot {
    Meta meta;
    View view;
};

/// The table as `f` shows it now. `meta.state`: "scanning" (its own scan),
/// "job_scan" (a target search feeds it) or "busy" (another holder has the
/// radio, with `meta.holder`).
Snapshot snapshot(const Filters& f);

/// Waits until the monitor's once-a-second tick moves past `seq`, or
/// `timeout_ms`; returns the current tick number.
uint32_t wait_tick(uint32_t seq, uint32_t timeout_ms);

}  // namespace dfu32::monitor
