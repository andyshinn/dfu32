// SPDX-License-Identifier: MIT
//
// SSH console (SPEC.md §10.5): the serial console's commands over SSH, on
// libssh (david-cermak/libssh). Built only with CONFIG_DFU32_SSH (the 8 MB+
// board profiles); otherwise every function here is a stub that says so.
//
// Proof-of-concept scope (docs/MILESTONES.md, "SSH console", step 1): one
// session, publickey and API-token password login, an Ed25519 host key in
// NVS, shell (simple line input) and exec, the console's commands with their
// output on the session, log lines followed while a command runs, and heap /
// stack figures logged at the end of each session for the bench.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

#include "freertos/FreeRTOS.h"

namespace dfu32::sshd {

/// Where a console command reads Ctrl+C from while it runs (the console's
/// AbortOnCtrlC): a session's input instead of the serial port.
struct Input {
    size_t (*read)(void* ctx, void* buf, size_t n, TickType_t wait) = nullptr;
    void* ctx = nullptr;
};

/// Runs one console command line on the calling task, with its output going
/// to `out` and Ctrl+C read from `in`. Returns the command's return value;
/// sets `unknown` when no such command exists. Supplied by main (console.cpp),
/// which owns the command table.
using RunLine = int (*)(const char* line, FILE* out, const Input& in, bool& unknown);

/// True when this build has SSH (CONFIG_DFU32_SSH).
bool built_in();

/// Starts the SSH task. It listens on port 22 while SSH is on and a key is
/// stored or an API token is set (§10.5.4). Call after the network, the API
/// and the console are up. Returns false only if the task can't start.
bool start(RunLine run_line);

struct Status {
    bool built_in = false;
    bool enabled = false;
    bool listening = false;
    uint16_t port = 22;
    std::string not_listening_why;  // set when enabled but not listening
    std::string key_line;           // the authorized key, "" for none
    std::string key_fingerprint;    // SHA256:...
    bool password_login = false;    // an API token is set
    std::string hostkey_fingerprint;
    bool session = false;
    std::string session_from;       // client IP
    std::string session_user;       // sanitised user name, "" before login
    uint32_t session_age_s = 0;
    std::string session_command;    // running command line, ""
    bool detached_command = false;  // a command from a closed session still runs
};
Status status();

/// Each returns "" or why nothing was saved ("Not saved: ..." text without
/// the prefix). Changes apply within a fraction of a second.
std::string set_enabled(bool on);
std::string set_key(const std::string& line);  // "" clears it
std::string new_hostkey(std::string& fingerprint);

}  // namespace dfu32::sshd
