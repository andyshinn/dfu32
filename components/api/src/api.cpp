// SPDX-License-Identifier: MIT
#include "api/api.hpp"

#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "config/config.hpp"
#include "dfu32_core/ap.hpp"
#include "dfu32_core/api_core.hpp"
#include "dfu32_core/captive.hpp"
#include "dfu32_core/job.hpp"
#include "dfu32_core/json.hpp"
#include "dfu32_core/manifest.hpp"
#include "dfu32_core/ota_image.hpp"
#include "dfu32_core/target_table.hpp"
#include "dfu_ble/dfu_ble.hpp"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "fetch/fetch.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "improv/improv.hpp"
#include "job/job.hpp"
#include "net/net.hpp"
#include "psa/crypto.h"
#include "runlog/run_record.hpp"
#include "runlog/runlog_idf.hpp"
#include "sdkconfig.h"
#include "staging/staging.hpp"
#include "staging/staging_io.hpp"

// DFU32's custom app descriptor (SPEC.md §10.1, firmware upload): the board
// profile this image was built for, right after esp_app_desc_t in the image.
// POST /api/v1/system/ota compares an upload's tag with this one, which also
// keeps the linker from dropping the section.
__attribute__((section(".rodata_custom_desc"), used)) const dfu32::ota::BoardTag dfu32_board_tag = {
    {'D', 'F', '3', '2', 'B', 'R', 'D', '1'}, CONFIG_DFU32_BOARD_NAME};

namespace dfu32::api {
namespace {

/// ESP-IDF error code as hex: release builds drop the error-name table
/// (CONFIG_ESP_ERR_TO_NAME_LOOKUP=n, SPEC.md §12.1), so the name lookup
/// would only say "UNKNOWN ERROR".
std::string err_hex(esp_err_t e) {
    char b[12];
    std::snprintf(b, sizeof(b), "0x%x", static_cast<unsigned>(e));
    return b;
}

constexpr const char* TAG = "api";
constexpr size_t kMaxBody = 4096;
constexpr size_t kLogChunk = 8192;
constexpr int kMaxRecvTimeouts = 2;       // x recv_wait_timeout (5 s)
constexpr uint32_t kSlowTaskStack = 12288;  // check runs the HTTP client + manifest parser
constexpr const char* kDfuUuid = "00001530-1212-efde-1523-785feabcd123";

httpd_handle_t g_server = nullptr;

// Token state, cached from NVS (only the SHA-256 is ever stored). g_cred_mu
// serialises credential changes (claim, rotate, clear) from HTTP, the console
// and the button, so NVS and the cache never disagree; g_auth_mu guards the
// cache itself. Lock order: g_cred_mu, then g_auth_mu.
std::mutex g_cred_mu;
std::mutex g_auth_mu;
bool g_claimed = false;
std::array<uint8_t, 32> g_token_hash{};
AuthThrottle g_throttle;

uint32_t uptime_s() { return static_cast<uint32_t>(esp_timer_get_time() / 1000000); }
uint64_t now_ms() { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }

// ---- responses ---------------------------------------------------------------------

esp_err_t send_json(httpd_req_t* req, const char* status, const std::string& body) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body.data(), static_cast<ssize_t>(body.size()));
}

esp_err_t send_obj(httpd_req_t* req, const char* status, const json::ObjectWriter& w) {
    const std::string body = w.str();
    if (body.empty()) return send_json(req, "500 Internal Server Error", R"({"error":"INTERNAL","detail":"out of memory"})");
    return send_json(req, status, body);
}

esp_err_t send_error(httpd_req_t* req, const char* status, const char* code, const std::string& detail = {}) {
    json::ObjectWriter w;
    w.add("error", code);
    if (!detail.empty()) w.add("detail", detail);
    return send_obj(req, status, w);
}

esp_err_t send_no_content(httpd_req_t* req) {
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, nullptr, 0);
}

/// Maps a dfu32::Status from fetch to an HTTP error.
esp_err_t send_status_error(httpd_req_t* req, const Status& s) {
    const char* http = s.code == Err::HttpError ? "502 Bad Gateway" : "422 Unprocessable Content";
    return send_error(req, http, to_string(s.code), s.detail);
}

std::string header(httpd_req_t* req, const char* name) {
    const size_t len = httpd_req_get_hdr_value_len(req, name);
    if (len == 0) return {};
    std::string v(len + 1, '\0');
    if (httpd_req_get_hdr_value_str(req, name, v.data(), v.size()) != ESP_OK) return {};
    v.resize(len);
    return v;
}

// ---- captive portal (SPEC.md §9.5) ----------------------------------------------------

/// What the captive portal does with this request (captive::decide). "On the AP" is the
/// socket's local address; off the AP only the path matters, so the Host header and the
/// hostname aren't read there.
captive::Action captive_action(httpd_req_t* req) {
    const char* method = http_method_str(static_cast<http_method>(req->method));
    if (!net::is_ap_socket(httpd_req_to_sockfd(req))) return captive::decide(false, method, {}, req->uri, {});
    // Our longest name is a 31-character hostname + ".local.:80" (41), so nothing of ours
    // is cut. No Host (HTTP/1.0) or an empty one (httpd reports both as length 0) is
    // nullopt, which is ours. One too long for the buffer, or unreadable, fails closed
    // as a foreign name (never ours: .invalid, RFC 2606), so the API answers 421 (§9.5).
    char buf[64];
    std::optional<std::string_view> host;
    if (const size_t len = httpd_req_get_hdr_value_len(req, "Host"); len > 0) {
        host = len < sizeof(buf) && httpd_req_get_hdr_value_str(req, "Host", buf, sizeof(buf)) == ESP_OK
                   ? std::string_view(buf, len)
                   : std::string_view("unreadable.invalid");
    }
    return captive::decide(true, method, host, req->uri, net::status().hostname);
}

/// 302 to the UI's one origin. The OS connectivity probes never get their "online"
/// answer, so the phone opens its sign-in sheet; iOS wants a body.
esp_err_t send_captive_redirect(httpd_req_t* req) {
    static constexpr char kBody[] = "<a href=\"http://192.168.4.1/\">DFU32</a>";
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Location", ap::kUrl);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, kBody, sizeof(kBody) - 1);
    return ESP_OK;
}

/// httpd's 404 handler, so the captive portal takes no URI handler slot. On the LAN
/// (and for non-GET/HEAD requests on the AP) it is the plain 404 it always was.
esp_err_t h_not_found(httpd_req_t* req, httpd_err_code_t) {
    if (captive_action(req) == captive::Action::Redirect) return send_captive_redirect(req);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, nullptr);
    return ESP_FAIL;  // httpd's default: close the socket
}

/// Reads the request body (bodies are optional: none means "defaults").
/// Sends the error response itself and returns false when it can't.
bool read_body(httpd_req_t* req, std::string& out, esp_err_t& sent) {
    out.clear();
    // esp_http_server doesn't decode chunked request bodies (content_len
    // stays 0), so refuse them rather than silently using the defaults.
    if (httpd_req_get_hdr_value_len(req, "Transfer-Encoding") != 0) {
        sent = send_error(req, "411 Length Required", "BAD_REQUEST", "send the body with Content-Length, not chunked");
        return false;
    }
    if (req->content_len > kMaxBody) {
        sent = send_error(req, "413 Content Too Large", "BAD_REQUEST", "bodies are limited to 4 KB");
        return false;
    }
    out.resize(req->content_len);
    size_t got = 0;
    int timeouts = 0;
    while (got < out.size()) {
        const int n = httpd_req_recv(req, out.data() + got, out.size() - got);
        // Each timeout is recv_wait_timeout (5 s); a client that stalls longer
        // must not hold the server's only worker thread.
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < kMaxRecvTimeouts) continue;
        if (n <= 0) {
            sent = send_error(req, "408 Request Timeout", "BAD_REQUEST", "incomplete request body");
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

// ---- auth ----------------------------------------------------------------------------

bool sha256(std::string_view text, std::array<uint8_t, 32>& out) {
    size_t len = 0;
    return psa_hash_compute(PSA_ALG_SHA_256, reinterpret_cast<const uint8_t*>(text.data()), text.size(), out.data(),
                            out.size(), &len) == PSA_SUCCESS &&
           len == out.size();
}

void load_token() {
    std::lock_guard<std::mutex> lk(g_auth_mu);
    g_claimed = config::load_token_hash(g_token_hash);
}

enum class Issued { Ok, AlreadySet, Failed };

/// New random token, replacing any old one; stores its hash. With
/// `only_if_open` (POST /claim), refuses when a token is already set; the
/// check and the write are one step, so a racing rotate/clear can't interleave.
Issued issue_token(std::string& out, bool only_if_open = false) {
    out.clear();
    std::lock_guard<std::mutex> cred(g_cred_mu);
    if (only_if_open && claimed()) return Issued::AlreadySet;
    std::array<uint8_t, 32> raw{};
    esp_fill_random(raw.data(), raw.size());
    const std::string token = base64url_encode(raw);
    std::array<uint8_t, 32> hash{};
    if (!sha256(token, hash) || !config::save_token_hash(hash)) return Issued::Failed;
    std::lock_guard<std::mutex> lk(g_auth_mu);
    g_token_hash = hash;
    g_claimed = true;
    g_throttle = AuthThrottle{};  // a new credential starts with a clean slate
    out = token;
    return Issued::Ok;
}

/// Turns token auth off: forgets the stored hash.
bool forget_token() {
    std::lock_guard<std::mutex> cred(g_cred_mu);
    if (!config::clear_token()) return false;
    std::lock_guard<std::mutex> lk(g_auth_mu);
    g_claimed = false;
    g_token_hash = {};
    g_throttle = AuthThrottle{};
    return true;
}

/// Checks the bearer token; sends the error response itself when refusing.
/// Token auth is opt-in (SPEC.md §9.3): with no token set, everything is open.
bool authorize(httpd_req_t* req, esp_err_t& sent) {
    std::array<uint8_t, 32> want{};
    {
        std::lock_guard<std::mutex> lk(g_auth_mu);
        if (!g_claimed) return true;
        // After repeated failures, check at most one token per second and
        // refuse the rest at once (never sleep on the server thread).
        if (!g_throttle.try_attempt(now_ms())) {
            httpd_resp_set_hdr(req, "Retry-After", "1");
            sent = send_error(req, "429 Too Many Requests", "RATE_LIMITED",
                              "too many failed token attempts; retry in a second");
            return false;
        }
        want = g_token_hash;
    }
    const std::string hdr = header(req, "Authorization");
    const std::string_view token = bearer_token(hdr);
    std::array<uint8_t, 32> got{};
    if (!token.empty() && sha256(token, got) && ct_equal(got, want)) return true;
    {
        std::lock_guard<std::mutex> lk(g_auth_mu);
        g_throttle.record_failure(now_ms());
    }
    ESP_LOGW(TAG, "rejected request to %s: %s", req->uri, token.empty() ? "no bearer token" : "wrong token");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
    sent = send_error(req, "401 Unauthorized", "UNAUTHORIZED", "Authorization: Bearer <token> required");
    return false;
}

// ---- shared views --------------------------------------------------------------------

std::string busy_detail() {
    const char* h = job::holder();
    return std::string("busy: ") + (h != nullptr ? h : "another operation") + " is using BLE/staging";
}

/// /status device.wifi.attempt (SPEC.md §10.1): the last PUT /wifi attempt, kept in RAM
/// until the next one, so a phone that rejoined the AP after the channel switch can read it.
void write_web_attempt(json::ObjectWriter& wifi) {
    static constexpr const char* kStates[] = {"none", "pending", "joining", "joined", "failed"};
    const improv::WebAttempt a = improv::web_attempt();
    const auto i = static_cast<size_t>(a.state);
    const char* detail = nullptr;
    if (a.refused) {
        detail = "busy";
    } else if (a.state == improv::WebAttemptState::Failed) {
        // No reason recorded (e.g. the driver refused the credentials): still say it failed.
        detail = ap::describe_sta_reason(a.reason);
        if (detail == nullptr) detail = "could not connect";
    }
    json::ObjectWriter o;
    o.add("state", i < std::size(kStates) ? kStates[i] : "none");
    if (detail != nullptr) {
        o.add("detail", detail);
    } else {
        o.add_null("detail");
    }
    wifi.add("attempt", std::move(o));
}

/// PUT /wifi and POST /wifi/scan (SPEC.md §9.5): refused while a job, a console
/// operation or a scan holds the radio, or while a connection attempt runs. An open
/// Improv BLE window holds the lease too but doesn't stop either.
bool wifi_busy(std::string& why) {
    const char* h = job::holder();
    if (job::busy() || (h != nullptr && std::strcmp(h, "improv") != 0)) {
        why = busy_detail();
        return true;
    }
    if (improv::attempt_running()) {
        why = "a WiFi connection attempt is running";
        return true;
    }
    return false;
}

esp_err_t send_no_target(httpd_req_t* req, const std::string& id) {
    return send_error(req, "404 Not Found", "NOT_FOUND", "no target '" + id + "'");
}

esp_err_t send_settings_unreadable(httpd_req_t* req) {
    return send_error(req, "500 Internal Server Error", "INTERNAL", "cannot read settings");
}

/// Loads target {id}; sends 404 (or 500) itself otherwise.
bool load_target_for(httpd_req_t* req, const std::string& id, TargetConfig& t, esp_err_t& sent) {
    bool found = false;
    if (!config::load_target(id, t, found)) {
        sent = send_settings_unreadable(req);
        return false;
    }
    if (!found) {
        sent = send_no_target(req, id);
        return false;
    }
    return true;
}

/// A stored target as the API shows it: the record (with its effective id)
/// and whether it is the default.
void write_target(json::ObjectWriter& w, const TargetTable& table, const StoredTarget& st) {
    TargetConfig c = st.cfg;
    c.id = st.id();  // an id-less legacy record is the target "target"
    write_json(w, c);
    w.add_bool("default", table.is_default(c.id));
}

void write_staged(json::ObjectWriter& w) {
    StagedImage img;
    if (!img.open() || img.header_status() != dfu::StagingHeaderError::Ok) {
        w.add_null("staged");
        return;
    }
    const auto& h = img.header();
    json::ObjectWriter s;
    s.add("target", h.target_id)
        .add("board", h.board)
        .add("version", h.version)
        .add("bin_size", int64_t{h.bin_size})
        .add("sha256", sha256_hex(h.bin_sha256))
        .add("staged_at", static_cast<int64_t>(h.staged_at))
        .add("manifest_url", h.manifest_url);
    w.add("staged", std::move(s));
}

bool run_matches(const std::string& json, const TargetConfig& t) {
    const std::string id = runlog::json_get_string(json, "target_id");
    if (!id.empty()) return id == t.effective_id();
    return !t.mac.empty() && runlog::json_get_string(json, "target") == t.mac;  // pre-M3b records
}

// ---- handlers ------------------------------------------------------------------------

esp_err_t h_status(httpd_req_t* req) {
    const esp_app_desc_t* app = esp_app_get_description();
    const net::Status ns = net::status();
    const bool is_claimed = claimed();
    json::ObjectWriter dev;
    dev.add("name", "DFU32")
        .add("version", app->version)
        .add("board", CONFIG_DFU32_BOARD_NAME)
        .add("uptime_s", int64_t{uptime_s()})
        .add_bool("claimed", is_claimed)
        .add("hostname", ns.hostname)
        .add("unix_time", static_cast<int64_t>(net::unix_time()));
    // The home network's SSID stays out of this public view (§10.1); the AP's own SSID is
    // broadcast anyway. The AP password is never reported, only whether the AP is open.
    json::ObjectWriter wifi;
    wifi.add_bool("connected", ns.connected)
        .add("rssi", int64_t{ns.rssi})
        .add("ip", ns.ip)
        .add_bool("paused", ns.ap.sta_paused);
    write_web_attempt(wifi);
    dev.add("wifi", std::move(wifi));
    json::ObjectWriter apw;
    apw.add_bool("supported", ns.ap.supported)
        .add_bool("enabled", ns.ap.enabled)
        .add_bool("active", ns.ap.active)
        .add("ssid", ns.hostname)
        .add("ip", ap::kIpText)
        .add("clients", int64_t{ns.ap.clients})
        .add_bool("open", ns.ap.open)
        .add("idle_s", int64_t{ns.ap.idle_s});  // the idle limit, 0 = never (§9.5)
    if (ns.ap.up_in_s >= 0) {
        apw.add("standby_s", ns.ap.up_in_s);
    } else {
        apw.add_null("standby_s");
    }
    apw.add_bool("via_ap", net::is_ap_socket(httpd_req_to_sockfd(req)));
    if (const char* warn = ap::ap_warning(ns.ap.enabled, ns.ap.open, is_claimed, ns.ap.active)) {
        apw.add("warning", warn);
    } else {
        apw.add_null("warning");
    }
    dev.add("ap", std::move(apw));
    if (const char* h = job::holder()) {
        dev.add("busy", h);
    } else {
        dev.add_null("busy");
    }

    json::ObjectWriter w;
    w.add("device", std::move(dev));
    json::ObjectWriter jb;
    write_json(jb, job::snapshot(), uptime_s());
    w.add("job", std::move(jb));

    // Public: never the MACs, only what the status view needs.
    json::ArrayWriter targets;
    TargetTable table;
    const bool loaded = config::load_targets(table);
    if (loaded) {
        for (const StoredTarget& st : table.targets()) {
            json::ObjectWriter o;
            o.add("id", st.id())
                .add("name", st.cfg.name)
                .add("board", st.cfg.board)
                .add("last_ok_version", st.cfg.last_ok_version)
                .add("last_ok_at", static_cast<int64_t>(st.cfg.last_ok_at))
                .add_bool("default", table.is_default(st.id()));
            targets.push(std::move(o));
        }
    }
    w.add("targets", std::move(targets));
    if (loaded && !table.empty()) {
        w.add("default_target", table.default_id());
    } else {
        w.add_null("default_target");
    }
    write_staged(w);
    return send_obj(req, "200 OK", w);
}

esp_err_t h_claim(httpd_req_t* req) {
    std::string token;
    switch (issue_token(token, /*only_if_open=*/true)) {
        case Issued::Ok: break;
        case Issued::AlreadySet:
            return send_error(req, "409 Conflict", "ALREADY_CLAIMED",
                              "a token is already set: use it, or rotate it (POST /api/v1/system/token/rotate)");
        case Issued::Failed:
            return send_error(req, "500 Internal Server Error", "INTERNAL", "could not store the token");
    }
    ESP_LOGI(TAG, "API token set: the API now requires it");
    json::ObjectWriter w;
    w.add("token", token);
    return send_obj(req, "200 OK", w);
}

esp_err_t h_targets(httpd_req_t* req) {
    TargetTable table;
    if (!config::load_targets(table)) return send_settings_unreadable(req);
    json::ArrayWriter arr;
    for (const StoredTarget& st : table.targets()) {
        json::ObjectWriter o;
        write_target(o, table, st);
        arr.push(std::move(o));
    }
    json::ObjectWriter w;
    w.add("targets", std::move(arr));
    if (table.empty()) {
        w.add_null("default");
    } else {
        w.add("default", table.default_id());
    }
    w.add("max_targets", static_cast<int64_t>(table.max_targets()));
    return send_obj(req, "200 OK", w);
}

esp_err_t h_target(httpd_req_t* req, const RouteMatch& m) {
    if (req->method == HTTP_GET) {
        TargetTable table;
        if (!config::load_targets(table)) return send_settings_unreadable(req);
        const StoredTarget* st = table.find(m.id);
        if (st == nullptr) return send_no_target(req, m.id);
        json::ObjectWriter w;
        write_target(w, table, *st);
        runlog::RunLog* rl = runlog::idf::open_run_log();
        bool found = false;
        if (rl != nullptr) {
            for (const auto& slot : rl->list()) {
                if (run_matches(slot.json, st->cfg)) {
                    w.add_json("last_run", slot.json);
                    found = true;
                    break;
                }
            }
        }
        if (!found) w.add_null("last_run");
        return send_obj(req, "200 OK", w);
    }

    // Hold the device-wide lease while editing, so the target can't change
    // under a job, a console flash/probe or a scan (and a flash can't start
    // between this check and the save).
    job::Lease lease("config");
    if (!lease.ok()) return send_error(req, "409 Conflict", "BUSY", busy_detail());
    TargetTable table;
    if (!config::load_targets(table)) return send_settings_unreadable(req);

    if (req->method == HTTP_DELETE) {
        TargetWrites w;
        if (!table.remove(m.id, w)) return send_no_target(req, m.id);
        if (!config::commit_targets(table, w)) {
            return send_error(req, "500 Internal Server Error", "INTERNAL", "NVS write failed");
        }
        ESP_LOGI(TAG, "target '%s' deleted; default target: %s", m.id.c_str(),
                 table.empty() ? "none" : table.default_id().c_str());
        return send_no_content(req);
    }

    // PUT: create (a new id is always a new target) or update.
    std::string body;
    esp_err_t body_err = ESP_OK;
    if (!read_body(req, body, body_err)) return body_err;
    const TargetTable::PutResult r = table.put_json(m.id, body);
    switch (r.status) {
        case TargetTable::PutStatus::Created:
        case TargetTable::PutStatus::Updated: break;
        case TargetTable::PutStatus::Full: return send_error(req, "409 Conflict", "TARGET_LIMIT", r.error);
        case TargetTable::PutStatus::Invalid: return send_error(req, "400 Bad Request", "BAD_REQUEST", r.error);
    }
    if (!config::commit_targets(table, r.writes)) {
        return send_error(req, "500 Internal Server Error", "INTERNAL", "NVS write failed");
    }
    const StoredTarget* st = table.find(m.id);
    if (st == nullptr) return send_error(req, "500 Internal Server Error", "INTERNAL", "target not stored");
    json::ObjectWriter w;
    write_target(w, table, *st);
    return send_obj(req, r.status == TargetTable::PutStatus::Created ? "201 Created" : "200 OK", w);
}

esp_err_t h_target_default(httpd_req_t* req, const RouteMatch& m) {
    // The same lease as PUT: a job or a console command must not see the
    // default change under it.
    job::Lease lease("config");
    if (!lease.ok()) return send_error(req, "409 Conflict", "BUSY", busy_detail());
    TargetTable table;
    if (!config::load_targets(table)) return send_settings_unreadable(req);
    TargetWrites w;
    if (!table.set_default(m.id, w)) return send_no_target(req, m.id);
    if (!config::commit_targets(table, w)) {
        return send_error(req, "500 Internal Server Error", "INTERNAL", "NVS write failed");
    }
    ESP_LOGI(TAG, "default target: '%s'", m.id.c_str());
    json::ObjectWriter o;
    o.add("default", table.default_id());
    return send_obj(req, "200 OK", o);
}

esp_err_t h_check(httpd_req_t* req, const RouteMatch& m) {
    esp_err_t sent = ESP_OK;
    TargetConfig t;
    if (!load_target_for(req, m.id, t, sent)) return sent;
    if (t.manifest_url.empty()) return send_error(req, "400 Bad Request", "BAD_REQUEST", "target has no manifest_url");
    if (!net::status().connected) return send_error(req, "503 Service Unavailable", "HTTP_ERROR", "WiFi is not connected");
    fetch::CheckReport r;
    Status s;
    {
        // The lease keeps a stage job from rewriting the staging header while
        // check compares against it.
        job::Lease lease("check");
        if (!lease.ok()) return send_error(req, "409 Conflict", "BUSY", busy_detail());
        s = fetch::check(t.manifest_url, t.board, r);
    }
    if (!s.ok()) return send_status_error(req, s);
    const Manifest& mf = r.manifest;
    json::ObjectWriter w;
    w.add("version", mf.version).add("name", mf.name).add("created", mf.created).add("notes", mf.notes);
    json::ArrayWriter boards;
    for (const auto& b : mf.boards) boards.push(b);
    w.add("boards", std::move(boards)).add("target_board", t.board).add_bool("board_ok", r.board_ok);
    json::ObjectWriter bin;
    bin.add("url", mf.bin.url).add("size", int64_t{mf.bin.size}).add("sha256", sha256_hex(mf.bin.sha256));
    w.add("bin", std::move(bin));
    json::ObjectWriter dat;
    dat.add("url", mf.dat.url).add("size", int64_t{mf.dat.size});
    w.add("dat", std::move(dat));
    w.add("manifest_sha256", sha256_hex(r.manifest_sha256))
        .add_bool("staged_same", r.staged_same)
        .add("staged_version", r.staged_valid ? r.staged.version : std::string())
        .add("last_ok_version", t.last_ok_version)
        .add_bool("update_available", !mf.version.empty() && mf.version != t.last_ok_version);
    return send_obj(req, "200 OK", w);
}

esp_err_t send_submit(httpd_req_t* req, job::SubmitResult res, const std::string& why, uint32_t id) {
    if (res == job::SubmitResult::Busy) return send_error(req, "409 Conflict", "BUSY", why);
    if (res == job::SubmitResult::Invalid) return send_error(req, "400 Bad Request", "BAD_REQUEST", why);
    json::ObjectWriter w;
    w.add("job", int64_t{id}).add("state", to_string(job::snapshot().state)).add("poll", "/api/v1/status");
    return send_obj(req, "202 Accepted", w);
}

esp_err_t h_stage(httpd_req_t* req, const RouteMatch& m) {
    esp_err_t sent = ESP_OK;
    TargetConfig t;
    if (!load_target_for(req, m.id, t, sent)) return sent;
    std::string body;
    esp_err_t body_err = ESP_OK;
    if (!read_body(req, body, body_err)) return body_err;
    job::StageRequest sr;
    if (auto e = job::parse_stage_request(body, sr); !e.empty()) {
        return send_error(req, "400 Bad Request", "BAD_REQUEST", e);
    }
    std::string why;
    uint32_t id = 0;
    const auto res = job::submit_stage(t, sr, why, id);
    return send_submit(req, res, why, id);
}

esp_err_t h_flash(httpd_req_t* req, const RouteMatch& m) {
    esp_err_t sent = ESP_OK;
    TargetConfig t;
    if (!load_target_for(req, m.id, t, sent)) return sent;
    std::string body;
    esp_err_t body_err = ESP_OK;
    if (!read_body(req, body, body_err)) return body_err;
    DeviceConfig dev;
    config::load_device(dev);
    job::FlashRequest def;
    def.arm_timeout_s = t.arm_timeout_s;
    def.wifi_off = dev.wifi_off_dfu;
    job::FlashRequest fr;
    if (auto e = job::parse_flash_request(body, def, fr); !e.empty()) {
        return send_error(req, "400 Bad Request", "BAD_REQUEST", e);
    }
    std::string why;
    uint32_t id = 0;
    const auto res = job::submit_flash(t, fr, why, id);
    return send_submit(req, res, why, id);
}

esp_err_t h_abort(httpd_req_t* req) {
    const job::AbortResult r = job::abort();
    if (!r.was_active) return send_error(req, "409 Conflict", "NO_JOB", "no job is running");
    json::ObjectWriter w;
    w.add_bool("aborting", true).add("state", to_string(r.state)).add_bool("target_erased", r.target_erased);
    if (r.target_erased) {
        w.add("warning",
              "The transfer had started, so the target's app is erased. It waits in its bootloader (usually at "
              "MAC+1): flash again with {\"source\":\"staged\"} to recover.");
    }
    return send_obj(req, "202 Accepted", w);
}

esp_err_t h_target_runs(httpd_req_t* req, const RouteMatch& m) {
    esp_err_t sent = ESP_OK;
    TargetConfig t;
    if (!load_target_for(req, m.id, t, sent)) return sent;
    runlog::RunLog* rl = runlog::idf::open_run_log();
    json::ArrayWriter arr;
    if (rl != nullptr) {
        for (const auto& slot : rl->list()) {
            if (run_matches(slot.json, t)) arr.push_json(slot.json);
        }
    }
    json::ObjectWriter w;
    w.add("runs", std::move(arr));
    return send_obj(req, "200 OK", w);
}

esp_err_t h_run(httpd_req_t* req, const RouteMatch& m) {
    runlog::RunLog* rl = runlog::idf::open_run_log();
    runlog::RunSlot slot;
    if (rl == nullptr || !rl->get(m.seq, slot)) {
        return send_error(req, "404 Not Found", "NOT_FOUND", "run not found (rotated out, or never recorded)");
    }
    json::ObjectWriter w;
    w.add_json("run", slot.json).add("log", slot.log);
    return send_obj(req, "200 OK", w);
}

esp_err_t h_staging(httpd_req_t* req) {
    if (req->method == HTTP_DELETE) {
        job::Lease lease("staging");
        if (!lease.ok()) return send_error(req, "409 Conflict", "BUSY", busy_detail());
        if (!invalidate_staging()) return send_error(req, "500 Internal Server Error", "STAGING_IO");
        return send_no_content(req);
    }
    StagedImage img;
    if (!img.open()) return send_error(req, "500 Internal Server Error", "STAGING_IO", "no staging partition");
    json::ObjectWriter w;
    const bool valid = img.header_status() == dfu::StagingHeaderError::Ok;
    w.add_bool("valid", valid).add("header", dfu::to_string(img.header_status()));
    if (valid) {
        const auto& h = img.header();
        w.add("target", h.target_id)
            .add("board", h.board)
            .add("version", h.version)
            .add("bin_size", int64_t{h.bin_size})
            .add("sha256", sha256_hex(h.bin_sha256))
            .add("dat_size", int64_t{h.dat_size})
            .add("staged_at", static_cast<int64_t>(h.staged_at))
            .add("manifest_url", h.manifest_url)
            .add("manifest_sha256", sha256_hex(h.manifest_sha256));
        if (query_param(req->uri, "verify") == "1") {
            job::Lease lease("verify");  // don't re-read while a job rewrites it
            if (!lease.ok()) return send_error(req, "409 Conflict", "BUSY", busy_detail());
            const StagingVerify v = img.verify();
            w.add_bool("verified", v.ok).add("verify_error", v.error);
        }
    }
    return send_obj(req, "200 OK", w);
}

esp_err_t h_scan(httpd_req_t* req, const ScanRequest& sr) {
    TargetTable table;
    config::load_targets(table);  // unreadable: nothing matches
    std::vector<ble::Advert> list;
    {
        job::Lease lease("scan");
        if (!lease.ok()) return send_error(req, "409 Conflict", "BUSY", busy_detail());
        list = ble::scan(sr.duration_s * 1000);
    }
    json::ArrayWriter arr;
    for (const auto& a : list) {
        const char* dfu = classify_dfu(a.name, a.dfu_service);
        if (sr.dfu_only && dfu == nullptr) continue;
        json::ObjectWriter o;
        const std::string addr = a.mac.str();
        o.add("addr", addr).add("addr_type", a.mac.type ? "random" : "public").add("name", a.name).add("rssi",
                                                                                                       int64_t{a.rssi});
        json::ArrayWriter svcs;
        if (a.dfu_service) svcs.push(kDfuUuid);
        o.add("services", std::move(svcs));
        if (dfu != nullptr) {
            o.add("dfu", dfu);
        } else {
            o.add_null("dfu");
        }
        if (const std::string tid = matching_target_id(table, addr); !tid.empty()) {
            o.add("matches_target", tid);
        } else {
            o.add_null("matches_target");
        }
        o.add_bool("connectable", a.connectable);
        arr.push(std::move(o));
    }
    json::ObjectWriter w;
    w.add("devices", std::move(arr))
        .add("hint", "Run `start ota` on the repeater first. MeshCore repeaters don't advertise otherwise.");
    return send_obj(req, "200 OK", w);
}

/// POST /api/v1/wifi/scan (SPEC.md §9.5), on the slow-request task: net::scan blocks
/// for about 2 s. It says why it refused rather than answering an empty list.
esp_err_t h_wifi_scan(httpd_req_t* req) {
    std::vector<net::ScanResult> found;
    net::ScanRefused why = net::ScanRefused::None;
    if (!net::scan(found, 20, &why)) {
        const char* detail = why == net::ScanRefused::Stopped   ? "WiFi is stopped for a transfer"
                             : why == net::ScanRefused::Joining ? "DFU32 is joining a network; try again in a few seconds"
                                                                : "the WiFi scan failed";
        return send_error(req, "409 Conflict", "BUSY", detail);
    }
    std::vector<WifiNet> nets;
    nets.reserve(found.size());
    for (net::ScanResult& f : found) nets.push_back({std::move(f.ssid), f.rssi, f.secured});
    json::ObjectWriter w;
    write_wifi_scan(w, nets);
    return send_obj(req, "200 OK", w);
}

esp_err_t h_logs(httpd_req_t* req) {
    uint64_t end = 0;
    std::string text;
    const std::string_view since = query_param(req->uri, "since");
    if (!since.empty()) {
        uint64_t from = 0;
        for (const char c : since) {
            if (c < '0' || c > '9' || from > (UINT64_MAX - 9) / 10) {
                return send_error(req, "400 Bad Request", "BAD_REQUEST", "since must be a number");
            }
            from = from * 10 + static_cast<uint64_t>(c - '0');
        }
        text = runlog::idf::log_read(from, kLogChunk, end);
    } else {
        text = runlog::idf::log_read(0, 4096, end);  // no cursor yet: the recent tail
    }
    json::ObjectWriter w;
    w.add("next", static_cast<int64_t>(end)).add("text", text);
    return send_obj(req, "200 OK", w);
}

esp_err_t h_config(httpd_req_t* req) {
    DeviceConfig c;
    bool reboot = false;
    if (req->method == HTTP_PUT) {
        std::string body;
        esp_err_t body_err = ESP_OK;
        if (!read_body(req, body, body_err)) return body_err;
        // One read-modify-write under config's lock, so a console `ap` change made
        // meanwhile isn't lost (SPEC.md §9.5).
        DeviceConfig before;
        std::string bad;
        const std::string e = config::update_device(
            [&](DeviceConfig& d) {
                before = d;
                bad = apply_json(body, d);
                return bad;
            },
            &c);
        improv::wipe(body);  // may carry ap_password
        if (!e.empty()) {
            improv::wipe(before.ap_password);
            // Only an NVS failure is ours. A refused edit (apply_json, or turning AP mode on
            // while the stored AP password is invalid, §9.5) is the request's: 400.
            const bool nvs = e == "NVS write failed" || e == "cannot read settings";
            return nvs ? send_error(req, "500 Internal Server Error", "INTERNAL", e)
                       : send_error(req, "400 Bad Request", "BAD_REQUEST", e);
        }
        reboot = c.hostname != before.hostname || c.ntp_server != before.ntp_server;
        // net applies AP settings kApplyGraceMs (1.5 s) later, so this 200 reaches a phone
        // on the AP being changed first. Only on an AP change (a new password re-applies the
        // AP config and deauthenticates its clients, §9.5).
        if (c.ap_enabled != before.ap_enabled || c.ap_password != before.ap_password ||
            c.ap_delay_s != before.ap_delay_s || c.ap_idle_s != before.ap_idle_s) {
            net::ApSettings s{c.ap_enabled, c.ap_password, c.ap_delay_s, c.ap_idle_s};
            net::set_ap(s);
            improv::wipe(s.password);
        }
        improv::wipe(before.ap_password);
    } else if (!config::load_device(c)) {
        return send_error(req, "500 Internal Server Error", "INTERNAL");
    }
    json::ObjectWriter w;
    write_json(w, c);  // ap_password_set only, never the password (§9.5)
    improv::wipe(c.ap_password);
    // Read-only details that /status (unauthenticated) leaves out.
    const net::Status ns = net::status();
    // The stored SSID may be any bytes (PUT /wifi ssid_hex); sanitised like the scan so the JSON stays valid.
    w.add("hostname_active", ns.hostname).add_bool("reboot_required", reboot).add("wifi_ssid", sanitize_ssid(ns.ssid));
    w.add_bool("ap_active", ns.ap.active).add("ap_clients", int64_t{ns.ap.clients});
    if (const esp_partition_t* running = esp_ota_get_running_partition()) w.add("partition", running->label);
    return send_obj(req, "200 OK", w);
}

/// PUT /api/v1/wifi (SPEC.md §9.5): station setup from a phone on the AP. Answers 202
/// first; the attempt (an Improv-style one: lease "wifi-setup", 30 s, the previous
/// network put back on failure) starts kApplyGraceMs later on the Improv Serial task,
/// so the reply leaves before the AP follows the station to the router's channel.
esp_err_t h_wifi(httpd_req_t* req) {
    std::string body;
    esp_err_t body_err = ESP_OK;
    if (!read_body(req, body, body_err)) return body_err;
    std::string ssid, pw;
    const std::string e = parse_wifi_request(body, ssid, pw);
    improv::wipe(body);
    if (!e.empty()) return send_error(req, "400 Bad Request", "BAD_REQUEST", e);
    std::string why;
    bool ok = !wifi_busy(why);
    if (ok && !improv::web_connect(ssid, pw, ap::kApplyGraceMs)) {
        ok = false;
        why = "a WiFi connection attempt is running";
    }
    improv::wipe(pw);
    if (!ok) return send_error(req, "409 Conflict", "BUSY", why);
    ESP_LOGI(TAG, "WiFi setup over HTTP: joining a network in %u ms", static_cast<unsigned>(ap::kApplyGraceMs));
    json::ObjectWriter w;
    w.add("poll", "/api/v1/status");
    return send_obj(req, "202 Accepted", w);
}

void reboot_cb(void*) { esp_restart(); }

/// Reboots shortly, so the response that announces it goes out first.
void schedule_reboot(uint64_t delay_us) {
    static esp_timer_handle_t t = nullptr;
    if (t == nullptr) {
        esp_timer_create_args_t a{};
        a.callback = &reboot_cb;
        a.name = "reboot";
        esp_timer_create(&a, &t);
    }
    esp_timer_stop(t);
    esp_timer_start_once(t, delay_us);
}

esp_err_t h_reboot(httpd_req_t* req) {
    if (job::busy() && query_param(req->uri, "force") != "1") {
        return send_error(req, "409 Conflict", "BUSY", "a job is running (add ?force=1 to reboot anyway)");
    }
    ESP_LOGW(TAG, "reboot requested over HTTP");
    schedule_reboot(500 * 1000);
    json::ObjectWriter w;
    w.add_bool("rebooting", true);
    return send_obj(req, "202 Accepted", w);
}

esp_err_t h_token_clear(httpd_req_t* req) {
    if (!forget_token()) return send_error(req, "500 Internal Server Error", "INTERNAL", "could not clear the token");
    ESP_LOGW(TAG, "API token cleared over HTTP: the API is open until a token is set again");
    json::ObjectWriter w;
    w.add_bool("claimed", false);
    return send_obj(req, "200 OK", w);
}

esp_err_t h_rotate(httpd_req_t* req) {
    std::string token;
    if (issue_token(token) != Issued::Ok) return send_error(req, "500 Internal Server Error", "INTERNAL", "could not store the token");
    ESP_LOGI(TAG, "API token rotated");
    json::ObjectWriter w;
    w.add("token", token);
    return send_obj(req, "200 OK", w);
}

esp_err_t h_fault(httpd_req_t* req) {
#if CONFIG_DFU32_DEBUG_ENDPOINTS
    std::string body;
    esp_err_t body_err = ESP_OK;
    if (!read_body(req, body, body_err)) return body_err;
    FaultRequest fr;
    if (auto e = parse_fault_request(body, fr); !e.empty()) return send_error(req, "400 Bad Request", "BAD_REQUEST", e);
    job::Faults f;
    f.restore_fail = fr.restore_fail;
    f.deadline_s = fr.deadline_s;
    f.stall_s = fr.stall_s;
    job::set_faults(f);
    ESP_LOGW(TAG, "fault injection armed for the next flash: restore_fail=%d deadline_s=%" PRIu32 " stall_s=%" PRIu32,
             f.restore_fail, f.deadline_s, f.stall_s);
    json::ObjectWriter w;
    w.add_bool("restore_fail", f.restore_fail).add("deadline_s", int64_t{f.deadline_s}).add("stall_s",
                                                                                             int64_t{f.stall_s});
    return send_obj(req, "200 OK", w);
#else
    return send_error(req, "404 Not Found", "NOT_FOUND", "debug endpoints are not built in (CONFIG_DFU32_DEBUG_ENDPOINTS)");
#endif
}

// ---- firmware upload (POST /api/v1/system/ota) ----------------------------------------

constexpr size_t kOtaChunk = 4096;
constexpr int kOtaMaxTimeouts = 3;  // x recv_wait_timeout (5 s)
constexpr size_t kOtaDrainMax = 4u * 1024 * 1024;  // never read more than this to discard a refused upload

/// Fills `buf` with up to `want` body bytes; false (and `err` set) on a dead client.
bool recv_exact(httpd_req_t* req, uint8_t* buf, size_t want, std::string& err) {
    size_t got = 0;
    int timeouts = 0;
    while (got < want) {
        const int n = httpd_req_recv(req, reinterpret_cast<char*>(buf) + got, want - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < kOtaMaxTimeouts) continue;
        if (n <= 0) {
            err = "upload stalled or the connection closed";
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

/// Reads and discards up to `n` more body bytes (capped), so an early error
/// response isn't answered with a connection reset: browsers that are still
/// sending the upload then see the JSON error instead.
void drain(httpd_req_t* req, size_t n) {
    char buf[512];
    if (n > kOtaDrainMax) n = kOtaDrainMax;
    int timeouts = 0;
    while (n > 0) {
        const int got = httpd_req_recv(req, buf, n < sizeof(buf) ? n : sizeof(buf));
        if (got == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < kOtaMaxTimeouts) continue;
        if (got <= 0) break;
        n -= static_cast<size_t>(got);
    }
}

/// Streams the body into the other OTA slot. The image is checked (chip,
/// project, board tag) before anything is written, verified by esp_ota_end(),
/// and only then made the boot partition. Rollback: the new image must come
/// up with WiFi and HTTP, or the bootloader returns to this one (main.cpp).
esp_err_t h_ota(httpd_req_t* req, bool force) {
    if (req->content_len == 0) {
        return send_error(req, "411 Length Required", "BAD_REQUEST", "send dfu32.bin as the raw body, with Content-Length");
    }
    size_t remaining = req->content_len;
    const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
    if (next == nullptr) {
        drain(req, remaining);
        return send_error(req, "500 Internal Server Error", "INTERNAL", "no OTA partition to update");
    }
    if (req->content_len > next->size) {
        drain(req, remaining);
        return send_error(req, "413 Content Too Large", "BAD_REQUEST",
                          "image is " + std::to_string(req->content_len) + " B, the OTA slot holds " +
                              std::to_string(next->size) + " B");
    }
    job::Lease lease("ota");
    if (!lease.ok()) {
        drain(req, remaining);
        return send_error(req, "409 Conflict", "BUSY", busy_detail());
    }

    std::vector<uint8_t> buf(kOtaChunk);
    std::string err;
    ota::ImageInfo info;
    esp_ota_handle_t h = 0;
    bool begun = false;
    // `remaining` is what the client has yet to send; read it (bounded) before
    // answering, except when the client itself stopped sending.
    bool client_gone = false;
    const auto fail = [&](const char* status, const char* code, const std::string& detail) {
        if (begun) esp_ota_abort(h);
        ESP_LOGE(TAG, "firmware upload refused: %s", detail.c_str());
        if (!client_gone) drain(req, remaining);
        return send_error(req, status, code, detail);
    };
    const int64_t t0 = esp_timer_get_time();
    unsigned last_decile = 0;
    while (remaining > 0) {
        const size_t want = remaining < buf.size() ? remaining : buf.size();
        if (!recv_exact(req, buf.data(), want, err)) {
            client_gone = true;
            return fail("408 Request Timeout", "BAD_REQUEST", err);
        }
        remaining -= want;  // consumed from the socket, whatever happens next
        if (!begun) {
            ota::Expect expect;
            expect.chip_id = static_cast<uint16_t>(CONFIG_IDF_FIRMWARE_CHIP_ID);
            expect.project = esp_app_get_description()->project_name;
            expect.board = std::string_view(dfu32_board_tag.board, strnlen(dfu32_board_tag.board, sizeof(dfu32_board_tag.board)));
            expect.allow_other_board = force;
            if (auto why = ota::check_image_start({buf.data(), want}, expect, info); !why.empty()) {
                // Not an app at all: the usual mistake is the release's merged
                // image. The body would be drained anyway, so read on to the
                // partition table at 0x8000 to say so, on every chip.
                if (!info.is_app) {
                    ota::MergedProbe probe;
                    size_t off = 0;
                    probe.feed(off, {buf.data(), want});
                    off += want;
                    while (off < ota::kMergedProbeBytes && remaining > 0) {
                        const size_t n = remaining < buf.size() ? remaining : buf.size();
                        if (!recv_exact(req, buf.data(), n, err)) {
                            client_gone = true;
                            break;
                        }
                        remaining -= n;
                        probe.feed(off, {buf.data(), n});
                        off += n;
                    }
                    if (probe.merged()) why = ota::merged_image_refusal(expect.board);
                }
                return fail("422 Unprocessable Content", "IMAGE_REJECTED", why);
            }
            const esp_err_t e = esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &h);
            if (e != ESP_OK) return fail("500 Internal Server Error", "STAGING_IO", std::string("esp_ota_begin: ") + err_hex(e));
            begun = true;
            ESP_LOGI(TAG, "firmware upload: \"%s\" (%s) into %s, %u B", info.version.c_str(),
                     info.board.empty() ? "untagged" : info.board.c_str(), next->label,
                     static_cast<unsigned>(req->content_len));
        }
        if (const esp_err_t e = esp_ota_write(h, buf.data(), want); e != ESP_OK) {
            return fail("500 Internal Server Error", "STAGING_IO", std::string("esp_ota_write: ") + err_hex(e));
        }
        const unsigned decile = static_cast<unsigned>((req->content_len - remaining) * 10 / req->content_len);
        if (decile > last_decile && decile < 10) {
            last_decile = decile;
            ESP_LOGI(TAG, "firmware upload %u%%", decile * 10);
        }
    }
    begun = false;  // esp_ota_end frees the handle whatever it returns
    if (const esp_err_t e = esp_ota_end(h); e != ESP_OK) {
        const bool invalid = e == ESP_ERR_OTA_VALIDATE_FAILED || e == ESP_ERR_INVALID_SIZE;
        return fail(invalid ? "422 Unprocessable Content" : "500 Internal Server Error",
                    invalid ? "IMAGE_REJECTED" : "STAGING_IO",
                    std::string("image failed verification: ") + err_hex(e));
    }
    if (const esp_err_t e = esp_ota_set_boot_partition(next); e != ESP_OK) {
        return fail("500 Internal Server Error", "STAGING_IO", std::string("esp_ota_set_boot_partition: ") + err_hex(e));
    }
    const auto ms = static_cast<uint32_t>((esp_timer_get_time() - t0) / 1000);
    ESP_LOGW(TAG, "firmware \"%s\" written to %s in %u ms; rebooting into it", info.version.c_str(), next->label,
             static_cast<unsigned>(ms));
    json::ObjectWriter w;
    w.add("version", info.version).add("partition", next->label).add_bool("rebooting", true).add(
        "note", "If the new firmware can't bring up WiFi and the API, it rolls back to the current one on its next reboot.");
    // Keep the BLE lease until the reboot, so no job starts in the last second
    // and gets cut off by the restart.
    lease.keep();
    const esp_err_t sent = send_obj(req, "200 OK", w);
    schedule_reboot(1000 * 1000);
    return sent;
}

// ---- image upload into staging (POST /api/v1/staging) ------------------------------

/// The staged header as GET /staging reports it (without verify).
void write_staged_header(json::ObjectWriter& w, const dfu::StagingHeader& h) {
    w.add("target", h.target_id)
        .add("board", h.board)
        .add("version", h.version)
        .add("bin_size", int64_t{h.bin_size})
        .add("sha256", sha256_hex(h.bin_sha256))
        .add("dat_size", int64_t{h.dat_size})
        .add("staged_at", static_cast<int64_t>(h.staged_at))
        .add("manifest_url", h.manifest_url)
        .add("manifest_sha256", sha256_hex(h.manifest_sha256));
}

/// Streams the body (the application .bin) into the staging partition, with
/// the .dat, version and optional board from the query (SPEC.md §8, §10.1).
/// Nothing is erased until the query, the .dat and the size pass their
/// checks; from then on a failure leaves nothing staged. The .dat's CRC16
/// over what arrived is the end-to-end check, as when staging over USB.
esp_err_t h_stage_upload(httpd_req_t* req) {
    size_t remaining = req->content_len;
    StagingUpload q;
    if (auto e = parse_staging_upload(req->uri, q); !e.empty()) {
        drain(req, remaining);
        return send_error(req, "400 Bad Request", "BAD_REQUEST", e);
    }
    if (req->content_len == 0) {
        return send_error(req, "411 Length Required", "BAD_REQUEST",
                          "send the application .bin as the raw body, with Content-Length");
    }
    const esp_partition_t* part = PartitionRegion::find_staging();
    if (part == nullptr) {
        drain(req, remaining);
        return send_error(req, "500 Internal Server Error", "STAGING_IO", "no staging partition");
    }
    job::Lease lease("upload");
    if (!lease.ok()) {
        drain(req, remaining);
        return send_error(req, "409 Conflict", "BUSY", busy_detail());
    }

    // The image isn't bound to a target (any target may flash it), but the
    // flash will re-check its size against the target's limit and its board
    // against the target's board (when both are set), so check both now,
    // before anything is erased, rather than fail later at the repeater:
    // against target= when given, else the default target or the first one
    // whose board accepts the image. With no targets there is nothing to check.
    TargetTable table;
    if (!config::load_targets(table)) {
        drain(req, remaining);
        return send_settings_unreadable(req);
    }
    const StoredTarget* against = nullptr;
    if (!q.target.empty()) {
        against = table.find(q.target);
        if (against == nullptr) {
            drain(req, remaining);
            return send_no_target(req, q.target);
        }
        if (!staged_board_ok(q.board, against->cfg.board)) {
            drain(req, remaining);
            return send_error(req, "422 Unprocessable Content", "BOARD_MISMATCH",
                              "the image is for ID \"" + q.board + "\", target '" + against->id() + "' is \"" +
                                  against->cfg.board + "\"");
        }
    } else if (!table.empty()) {
        against = staging_target_for(table, q.board);
        if (against == nullptr) {
            drain(req, remaining);
            return send_error(req, "422 Unprocessable Content", "BOARD_MISMATCH",
                              "the image is for ID \"" + q.board + "\", and no stored target has that ID");
        }
    }
    StageMeta meta;
    if (against != nullptr) meta.max_app_size = against->cfg.max_app_size;
    meta.board = q.board;
    meta.manifest_url = q.source;
    meta.staged_at = net::unix_time();
    UploadInfo up;
    up.bin_size = static_cast<uint32_t>(req->content_len);
    up.version = q.version;
    up.has_sha256 = q.has_sha256;
    up.bin_sha256 = q.sha256;

    PartitionRegion region(part);
    PsaSha256 sha;
    StagingWriter w(region, sha);
    bool client_gone = false;
    const auto fail = [&](const Status& st) {
        ESP_LOGE(TAG, "image upload refused: %s", st.str().c_str());
        if (!client_gone) drain(req, remaining);
        std::string detail = st.detail;
        if (w.invalidated_previous()) detail += " (the previously staged image was invalidated)";
        const char* http = st.code == Err::StagingIo ? "500 Internal Server Error" : "422 Unprocessable Content";
        return send_error(req, http, to_string(st.code), detail);
    };
    if (Status st = w.begin_upload(q.dat, up, meta); !st.ok()) return fail(st);
    ESP_LOGI(TAG, "image upload: \"%s\" (%s), %u B, checked against %s", q.version.c_str(), q.source.c_str(),
             static_cast<unsigned>(req->content_len), against != nullptr ? against->id().c_str() : "no target");

    std::vector<uint8_t> buf(kOtaChunk);
    std::string err;
    const int64_t t0 = esp_timer_get_time();
    unsigned last_decile = 0;
    while (remaining > 0) {
        const size_t want = remaining < buf.size() ? remaining : buf.size();
        if (!recv_exact(req, buf.data(), want, err)) {
            client_gone = true;
            ESP_LOGE(TAG, "image upload: %s", err.c_str());
            std::string detail = err;
            if (w.invalidated_previous()) detail += " (the previously staged image was invalidated)";
            return send_error(req, "408 Request Timeout", "BAD_REQUEST", detail);
        }
        remaining -= want;
        if (Status st = w.write({buf.data(), want}); !st.ok()) return fail(st);
        const auto decile = static_cast<unsigned>(uint64_t{req->content_len - remaining} * 10 / req->content_len);
        if (decile > last_decile && decile < 10) {
            last_decile = decile;
            ESP_LOGI(TAG, "image upload %u%%", decile * 10);
        }
    }
    if (Status st = w.finish(); !st.ok()) return fail(st);
    ESP_LOGI(TAG, "staged \"%s\" from %s: %u B in %u ms", q.version.c_str(), q.source.c_str(),
             static_cast<unsigned>(req->content_len), static_cast<unsigned>((esp_timer_get_time() - t0) / 1000));
    json::ObjectWriter o;
    o.add_bool("valid", true);
    write_staged_header(o, w.header());
    return send_obj(req, "200 OK", o);
}

// ---- slow requests (check, BLE and WiFi scans, uploads) on their own task ----------
// esp_http_server has one worker thread. A manifest fetch or a BLE scan can
// take many seconds, so those requests are handed to this task through
// httpd's async-request API and the server keeps answering /status and
// /jobs/current/abort meanwhile. One slow request at a time.

struct SlowRequest {
    httpd_req_t* req = nullptr;  // async copy; must be completed
    Route route = Route::NotFound;
    RouteMatch match;
    ScanRequest scan;
    bool force = false;  // SystemOta: ?force=1
};

QueueHandle_t g_slow_q = nullptr;
std::atomic<bool> g_slow_busy{false};

void slow_task(void*) {
    for (;;) {
        SlowRequest* raw = nullptr;
        if (xQueueReceive(g_slow_q, &raw, portMAX_DELAY) != pdTRUE || raw == nullptr) continue;
        std::unique_ptr<SlowRequest> r(raw);
        if (r->route == Route::TargetCheck) {
            h_check(r->req, r->match);
        } else if (r->route == Route::SystemOta) {
            h_ota(r->req, r->force);
        } else if (r->route == Route::Staging) {
            h_stage_upload(r->req);
        } else if (r->route == Route::BleScan) {
            h_scan(r->req, r->scan);
        } else if (r->route == Route::WifiScan) {
            h_wifi_scan(r->req);
        } else {
            // Never a BLE scan by default: a new slow route must be routed explicitly.
            send_error(r->req, "500 Internal Server Error", "INTERNAL", "unhandled slow request");
        }
        httpd_req_async_handler_complete(r->req);
        g_slow_busy = false;
    }
}

esp_err_t start_slow(httpd_req_t* req, std::unique_ptr<SlowRequest> r) {
    if (g_slow_q == nullptr) return send_error(req, "500 Internal Server Error", "INTERNAL", "worker not running");
    if (g_slow_busy.exchange(true)) {
        return send_error(req, "409 Conflict", "BUSY", "another check, BLE or WiFi scan, or upload is still running");
    }
    if (httpd_req_async_handler_begin(req, &r->req) != ESP_OK) {
        g_slow_busy = false;
        return send_error(req, "500 Internal Server Error", "INTERNAL", "cannot start async request");
    }
    SlowRequest* raw = r.release();
    if (xQueueSend(g_slow_q, &raw, 0) != pdTRUE) {  // can't happen: one at a time
        httpd_req_t* copy = raw->req;
        delete raw;
        send_error(copy, "500 Internal Server Error", "INTERNAL", "worker queue full");
        httpd_req_async_handler_complete(copy);
        g_slow_busy = false;
    }
    return ESP_OK;
}

esp_err_t queue_check(httpd_req_t* req, const RouteMatch& m) {
    auto r = std::make_unique<SlowRequest>();
    r->route = Route::TargetCheck;
    r->match = m;
    return start_slow(req, std::move(r));
}

esp_err_t queue_ota(httpd_req_t* req) {
    if (httpd_req_get_hdr_value_len(req, "Transfer-Encoding") != 0) {
        return send_error(req, "411 Length Required", "BAD_REQUEST", "send the image with Content-Length, not chunked");
    }
    auto r = std::make_unique<SlowRequest>();
    r->route = Route::SystemOta;
    r->force = query_param(req->uri, "force") == "1";
    return start_slow(req, std::move(r));  // the body is read on the worker
}

esp_err_t queue_stage_upload(httpd_req_t* req) {
    if (httpd_req_get_hdr_value_len(req, "Transfer-Encoding") != 0) {
        return send_error(req, "411 Length Required", "BAD_REQUEST", "send the .bin with Content-Length, not chunked");
    }
    auto r = std::make_unique<SlowRequest>();
    r->route = Route::Staging;
    return start_slow(req, std::move(r));  // the body is read on the worker
}

esp_err_t queue_scan(httpd_req_t* req) {
    std::string body;
    esp_err_t body_err = ESP_OK;
    if (!read_body(req, body, body_err)) return body_err;
    auto r = std::make_unique<SlowRequest>();
    r->route = Route::BleScan;
    if (auto e = parse_scan_request(body, r->scan); !e.empty()) {
        return send_error(req, "400 Bad Request", "BAD_REQUEST", e);
    }
    return start_slow(req, std::move(r));
}

esp_err_t queue_wifi_scan(httpd_req_t* req) {
    std::string why;
    if (wifi_busy(why)) return send_error(req, "409 Conflict", "BUSY", why);
    auto r = std::make_unique<SlowRequest>();
    r->route = Route::WifiScan;
    return start_slow(req, std::move(r));
}

Method method_of(httpd_req_t* req) {
    switch (req->method) {
        case HTTP_GET: return Method::Get;
        case HTTP_PUT: return Method::Put;
        case HTTP_POST: return Method::Post;
        case HTTP_DELETE: return Method::Delete;
        default: return Method::Other;
    }
}

esp_err_t dispatch(httpd_req_t* req) {
    // DNS-rebinding guard (SPEC.md §9.5): the captive DNS resolves every name to us, so on
    // the AP the API answers only to our own Host names. Before auth: no token is checked
    // for a request that isn't meant for us.
    if (captive_action(req) == captive::Action::Misdirected) {
        return send_error(req, "421 Misdirected Request", "MISDIRECTED", "use http://192.168.4.1/");
    }
    const RouteMatch m = match_route(req->uri);
    if (m.route == Route::NotFound) return send_error(req, "404 Not Found", "NOT_FOUND", "no such endpoint");
    if (!method_allowed(m.route, method_of(req))) {
        return send_error(req, "405 Method Not Allowed", "METHOD_NOT_ALLOWED");
    }
    if (!is_public(m.route)) {
        esp_err_t sent = ESP_OK;
        if (!authorize(req, sent)) return sent;
    }
    switch (m.route) {
        case Route::Status: return h_status(req);
        case Route::Claim: return h_claim(req);
        case Route::Targets: return h_targets(req);
        case Route::Target: return h_target(req, m);
        case Route::TargetCheck: return queue_check(req, m);
        case Route::TargetStage: return h_stage(req, m);
        case Route::TargetFlash: return h_flash(req, m);
        case Route::TargetRuns: return h_target_runs(req, m);
        case Route::TargetDefault: return h_target_default(req, m);
        case Route::JobAbort: return h_abort(req);
        case Route::Run: return h_run(req, m);
        case Route::Staging: return req->method == HTTP_POST ? queue_stage_upload(req) : h_staging(req);
        case Route::BleScan: return queue_scan(req);
        case Route::SystemOta: return queue_ota(req);
        case Route::Logs: return h_logs(req);
        case Route::Config: return h_config(req);
        case Route::Reboot: return h_reboot(req);
        case Route::TokenRotate: return h_rotate(req);
        case Route::TokenClear: return h_token_clear(req);
        case Route::Wifi: return h_wifi(req);
        case Route::WifiScan: return queue_wifi_scan(req);
        case Route::DebugFault: return h_fault(req);
        case Route::NotFound: break;
    }
    return send_error(req, "404 Not Found", "NOT_FOUND");
}

// The web UI (SPEC.md §10.2): components/api/ui/index.html, gzipped at build
// time (tools/dfu32_ui.py) and embedded. It is always served, token or not;
// an Improv redirect lands here.
extern "C" const uint8_t ui_gz_start[] asm("_binary_index_html_gz_start");
extern "C" const uint8_t ui_gz_end[] asm("_binary_index_html_gz_end");

esp_err_t h_root(httpd_req_t* req) {
    // A foreign Host on the AP gets the captive 302, so the UI loads from one origin (§9.5).
    if (captive_action(req) == captive::Action::Redirect) return send_captive_redirect(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    return httpd_resp_send(req, reinterpret_cast<const char*>(ui_gz_start), ui_gz_end - ui_gz_start);
}

// Browsers ask for /favicon.ico on every page. There is no icon, but answering
// it here keeps httpd from logging a 404 warning pair for each one.
esp_err_t h_favicon(httpd_req_t* req) {
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    return httpd_resp_send(req, nullptr, 0);
}

}  // namespace

bool claimed() {
    std::lock_guard<std::mutex> lk(g_auth_mu);
    return g_claimed;
}

TokenCheck check_token(std::string_view token) {
    std::array<uint8_t, 32> want{};
    {
        std::lock_guard<std::mutex> lk(g_auth_mu);
        if (!g_claimed) return TokenCheck::NotSet;
        if (!g_throttle.try_attempt(now_ms())) return TokenCheck::Throttled;
        want = g_token_hash;
    }
    std::array<uint8_t, 32> got{};
    if (!token.empty() && sha256(token, got) && ct_equal(got, want)) return TokenCheck::Ok;
    std::lock_guard<std::mutex> lk(g_auth_mu);
    g_throttle.record_failure(now_ms());
    return TokenCheck::Wrong;
}

bool auth_attempt_allowed() {
    std::lock_guard<std::mutex> lk(g_auth_mu);
    return g_throttle.try_attempt(now_ms());
}

void record_auth_failure() {
    std::lock_guard<std::mutex> lk(g_auth_mu);
    g_throttle.record_failure(now_ms());
}

std::string rotate_token() {
    std::string token;
    issue_token(token);
    return token;
}

bool clear_token() { return forget_token(); }

bool start() {
    if (g_server != nullptr) return true;
    load_token();
    g_slow_q = xQueueCreate(1, sizeof(SlowRequest*));
    if (g_slow_q == nullptr || xTaskCreate(&slow_task, "api_slow", kSlowTaskStack, nullptr, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "api worker task create failed");
        return false;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;  // JSON building; the slow requests run on api_slow
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 8;
    if (httpd_start(&g_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        g_server = nullptr;
        return false;
    }
    const httpd_method_t methods[] = {HTTP_GET, HTTP_PUT, HTTP_POST, HTTP_DELETE};
    for (const httpd_method_t m : methods) {
        httpd_uri_t u{};
        u.uri = "/api/v1/*";
        u.method = m;
        u.handler = &dispatch;
        httpd_register_uri_handler(g_server, &u);
    }
    httpd_uri_t root{};
    root.uri = "/";
    root.method = HTTP_GET;
    root.handler = &h_root;
    httpd_register_uri_handler(g_server, &root);
    httpd_uri_t favicon{};
    favicon.uri = "/favicon.ico";
    favicon.method = HTTP_GET;
    favicon.handler = &h_favicon;
    httpd_register_uri_handler(g_server, &favicon);
    // Captive portal (SPEC.md §9.5): unknown paths on the AP redirect to the UI. An error
    // handler rather than a "/*" URI, so it takes no handler slot.
    httpd_register_err_handler(g_server, HTTPD_404_NOT_FOUND, &h_not_found);
    net::advertise_http(static_cast<uint16_t>(cfg.server_port));
    ESP_LOGI(TAG, "HTTP API on port %u (%s)", cfg.server_port, claimed() ? "token required" : "open: no token set");
    return true;
}

}  // namespace dfu32::api
