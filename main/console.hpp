// SPDX-License-Identifier: MIT
#pragma once

#include <cstdio>

#include "sshd/sshd.hpp"

namespace dfu32 {

/// Starts the USB-serial bench console (REPL task) and returns.
/// `on_improv_start` runs after `improv start` opens Improv BLE: main then
/// keeps a phone joining the access point from closing that window (§9.5).
void start_console(void (*on_improv_start)() = nullptr);

/// Runs one console command line for an SSH session (sshd::RunLine, SPEC.md
/// §10.5.8) on the calling task: output to `out`, Ctrl+C from `in`. Refuses
/// `wifi <ssid>` / `wifi forget` and `logs on|off` over SSH.
int console_run_remote(const char* line, FILE* out, const sshd::Input& in, bool& unknown);

}  // namespace dfu32
