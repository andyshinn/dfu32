// SPDX-License-Identifier: MIT
//
// HTTP API (SPEC.md §10.1) on esp_http_server, port 80. JSON everywhere;
// optional bearer-token auth (§9.3): open until a token is set. Route
// matching, request parsing and auth helpers are pure (dfu32_core/api_core.hpp).
#pragma once

#include <string>
#include <string_view>

namespace dfu32::api {

/// Starts the server and announces it over mDNS. Call after net::init() and
/// job::init(). Returns false if the server can't start.
bool start();

/// Issues a new API token (replacing any old one, and turning token auth on)
/// and returns it; "" on failure. For the console's `token` command.
std::string rotate_token();

/// Turns token auth off (back to an open API); POST /api/v1/claim turns it
/// on again with a new token.
bool clear_token();

/// An API token is set (cached, no NVS read). Feeds the open-AP warning
/// (SPEC.md §9.5, ap::ap_warning).
bool claimed();

/// The SSH console (SPEC.md §10.5.4) logs in with the API token as its
/// password and shares the API's failure throttle (§10.1).
enum class TokenCheck {
    Ok,         // the token matches
    Wrong,      // a token is set and this isn't it (counted as a failure)
    Throttled,  // throttled: not checked this second (not counted)
    NotSet,     // no token is set, so there is no password to log in with
};
TokenCheck check_token(std::string_view token);
/// For other credentials that share the throttle (an SSH public key's
/// signature): whether one may be checked now, and recording one that failed.
bool auth_attempt_allowed();
void record_auth_failure();

}  // namespace dfu32::api
