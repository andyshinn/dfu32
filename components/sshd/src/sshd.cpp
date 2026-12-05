// SPDX-License-Identifier: MIT
//
// SSH console (SPEC.md §10.5), proof of concept: see sshd.hpp for the scope.
//
// Tasks:
//  - `sshd` owns libssh: the listener, the one session, the session's I/O.
//    Nothing else calls libssh.
//  - `ssh_cmd` runs console commands for the session, with its output on
//    /dev/sshd (sshd_vfs.c) through the console's thread-local stream.
//    Output is queued in a stream buffer that `sshd` sends on; a command never
//    waits more than 100 ms on it. A command outlives a closed session
//    (§10.5.8): its output is then dropped.
#include "sshd/sshd.hpp"

#include "sdkconfig.h"

#if !CONFIG_DFU32_SSH

namespace dfu32::sshd {

namespace {
constexpr const char* kNotBuilt = "SSH is not in this build";
}

bool built_in() { return false; }
bool start(RunLine) { return true; }
Status status() { return {}; }
std::string set_enabled(bool) { return kNotBuilt; }
std::string set_key(const std::string&) { return kNotBuilt; }
std::string new_hostkey(std::string&) { return kNotBuilt; }

}  // namespace dfu32::sshd

#else  // CONFIG_DFU32_SSH

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstring>
#include <mutex>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <libssh/callbacks.h>
#include <libssh/libssh.h>
#include <libssh/server.h>

#include "api/api.hpp"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "nvs.h"
#include "runlog/runlog_idf.hpp"

extern "C" esp_err_t sshd_vfs_register(void);
extern "C" ssize_t sshd_out_write(const void* data, size_t size);

namespace dfu32::sshd {
namespace {

constexpr const char* TAG = "ssh";

constexpr uint16_t kPort = 22;
constexpr const char* kPortStr = "22";
constexpr int64_t kLoginLimitUs = 30LL * 1000 * 1000;
constexpr int64_t kIdleLimitUs = 30LL * 60 * 1000 * 1000;
constexpr int kMaxAuthAttempts = 6;
constexpr size_t kMaxLine = 1024;
constexpr size_t kOutBufBytes = 4096;
constexpr size_t kInBufBytes = 256;
constexpr TickType_t kOutWait = pdMS_TO_TICKS(100);
constexpr uint32_t kSshdStack = 12288;  // [bench] high-water mark, logged per session
constexpr uint32_t kCmdStack = 12288;   // as the serial REPL's: HTTP client and manifest parsing

// §10.5.6: nothing older is offered.
constexpr const char* kKex = "curve25519-sha256,curve25519-sha256@libssh.org";
constexpr const char* kHostKeyAlgs = "ssh-ed25519";
constexpr const char* kCiphers =
    "chacha20-poly1305@openssh.com,aes256-gcm@openssh.com,aes128-gcm@openssh.com,aes256-ctr,aes128-ctr";
constexpr const char* kMacs = "hmac-sha2-256-etm@openssh.com,hmac-sha2-512-etm@openssh.com,hmac-sha2-256";
constexpr const char* kUserKeyAlgs =
    "ssh-ed25519,ecdsa-sha2-nistp256,ecdsa-sha2-nistp384,ecdsa-sha2-nistp521,rsa-sha2-512,rsa-sha2-256";

// NVS (namespace dfu32, SPEC.md §10.5.3). Step 2 moves these into components/config.
constexpr const char* kNs = "dfu32";
constexpr const char* kNvsEnabled = "ssh_enabled";
constexpr const char* kNvsKey = "ssh_key";
constexpr const char* kNvsHostKey = "ssh_hostkey";

int64_t now_us() { return esp_timer_get_time(); }

// ---- NVS ------------------------------------------------------------------------

bool nvs_read_str(const char* key, std::string& out) {
    out.clear();
    nvs_handle_t h;
    if (nvs_open(kNs, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = 0;
    bool ok = nvs_get_str(h, key, nullptr, &len) == ESP_OK && len > 0;
    if (ok) {
        out.resize(len);
        ok = nvs_get_str(h, key, out.data(), &len) == ESP_OK;
        out.resize(ok && len > 0 ? len - 1 : 0);
    }
    nvs_close(h);
    return ok;
}

bool nvs_write_str(const char* key, const std::string& v) {
    nvs_handle_t h;
    if (nvs_open(kNs, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e = v.empty() ? nvs_erase_key(h, key) : nvs_set_str(h, key, v.c_str());
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    const bool ok = e == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool nvs_read_enabled() {
    nvs_handle_t h;
    if (nvs_open(kNs, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t v = 0;
    const bool on = nvs_get_u8(h, kNvsEnabled, &v) == ESP_OK && v != 0;
    nvs_close(h);
    return on;
}

bool nvs_write_enabled(bool on) {
    nvs_handle_t h;
    if (nvs_open(kNs, NVS_READWRITE, &h) != ESP_OK) return false;
    const bool ok = nvs_set_u8(h, kNvsEnabled, on ? 1 : 0) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

// ---- keys -------------------------------------------------------------------------

std::string fingerprint(ssh_key key) {
    unsigned char* hash = nullptr;
    size_t hlen = 0;
    if (key == nullptr || ssh_get_publickey_hash(key, SSH_PUBLICKEY_HASH_SHA256, &hash, &hlen) != SSH_OK) return "";
    char* fp = ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256, hash, hlen);
    ssh_clean_pubkey_hash(&hash);
    std::string out = fp != nullptr ? fp : "";
    ssh_string_free_char(fp);
    return out;
}

bool allowed_key_type(std::string_view t) {
    return t == "ssh-ed25519" || t == "ecdsa-sha2-nistp256" || t == "ecdsa-sha2-nistp384" ||
           t == "ecdsa-sha2-nistp521" || t == "ssh-rsa";
}

/// Parses one authorized_keys line into a key and its normalised text. The
/// full pure parser (§10.5.3, host-tested) is step 2; this one leans on
/// libssh. Returns "" or the reason.
std::string parse_key_line(const std::string& line, ssh_key& key, std::string& normalised) {
    key = nullptr;
    std::string_view s(line);
    auto skip_ws = [&] {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    };
    auto token = [&] {
        skip_ws();
        size_t n = 0;
        while (n < s.size() && s[n] != ' ' && s[n] != '\t') ++n;
        std::string_view t = s.substr(0, n);
        s.remove_prefix(n);
        return t;
    };
    if (line.find_first_of("\r\n") != std::string::npos) return "one key on one line only";
    const std::string_view type = token();
    if (type.empty()) return "no key given";
    if (!allowed_key_type(type)) {
        return std::string("key type '") + std::string(type) +
               "' not accepted (ssh-ed25519, ecdsa-sha2-nistp256/384/521 or ssh-rsa; no options in front)";
    }
    const std::string_view b64 = token();
    if (b64.empty()) return "the key's base64 part is missing";
    skip_ws();
    std::string comment(s.substr(0, std::min<size_t>(s.size(), 64)));
    while (!comment.empty() && (comment.back() == ' ' || comment.back() == '\t')) comment.pop_back();
    for (char& c : comment) {
        if (c < 0x20 || c > 0x7e) c = '?';
    }
    const std::string type_s(type);
    const std::string b64_s(b64);
    const enum ssh_keytypes_e kt = ssh_key_type_from_name(type_s.c_str());
    if (kt == SSH_KEYTYPE_UNKNOWN || ssh_pki_import_pubkey_base64(b64_s.c_str(), kt, &key) != SSH_OK || key == nullptr) {
        if (key != nullptr) ssh_key_free(key);
        key = nullptr;
        return "the key doesn't decode, or its type doesn't match the one in front";
    }
    normalised = type_s + " " + b64_s + (comment.empty() ? "" : " " + comment);
    return "";
}

std::string sanitise_user(const char* user) {
    std::string out;
    for (const char* p = user != nullptr ? user : ""; *p != '\0' && out.size() < 32; ++p) {
        out.push_back(*p >= 0x20 && *p <= 0x7e ? *p : '?');
    }
    return out;
}

// ---- shared state --------------------------------------------------------------------

RunLine g_run_line = nullptr;

std::mutex g_mu;  // guards the strings below and the status fields
bool g_enabled = false;
std::string g_key_line;
std::string g_key_fp;
std::string g_hostkey_fp;
bool g_listening = false;
std::string g_not_listening_why;
bool g_session = false;
std::string g_session_from;
std::string g_session_user;
int64_t g_session_start_us = 0;
std::string g_cmd_line;

std::atomic<uint32_t> g_settings_gen{1};  // bumped on every change, read by the sshd task
std::atomic<bool> g_hostkey_reset{false};

// Command task and its streams.
QueueHandle_t g_cmd_q = nullptr;            // char* lines, heap-owned
StreamBufferHandle_t g_out_sb = nullptr;    // command output -> session
StreamBufferHandle_t g_in_sb = nullptr;     // session input -> command (Ctrl+C)
FILE* g_out_file = nullptr;                 // /dev/sshd, the commands' stdout
std::atomic<bool> g_cmd_running{false};
std::atomic<bool> g_out_attached{false};    // false: output is dropped (no session)
std::atomic<bool> g_cmd_detached{false};    // the session that ran it is gone
std::atomic<int> g_cmd_status{0};           // exit status: 0, 1, or 127 (unknown)
std::atomic<uint32_t> g_dropped{0};
int64_t g_cmd_start_us = 0;
TaskHandle_t g_sshd_task = nullptr;
TaskHandle_t g_cmd_task = nullptr;

size_t in_read(void*, void* buf, size_t n, TickType_t wait) {
    return g_in_sb != nullptr ? xStreamBufferReceive(g_in_sb, buf, n, wait) : 0;
}

void cmd_task(void*) {
    for (;;) {
        char* line = nullptr;
        if (xQueueReceive(g_cmd_q, &line, portMAX_DELAY) != pdTRUE || line == nullptr) continue;
        bool unknown = false;
        const Input in{&in_read, nullptr};
        const int ret = g_run_line(line, g_out_file, in, unknown);
        std::fflush(g_out_file);
        g_cmd_status.store(unknown ? 127 : (ret == 0 ? 0 : 1));
        if (g_cmd_detached.load()) {
            ESP_LOGI(TAG, "'%s' from a closed session returned %d", line, ret);
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_cmd_line.clear();
        }
        g_cmd_detached.store(false);
        g_cmd_running.store(false);
        std::free(line);
        if (g_sshd_task != nullptr) xTaskNotifyGive(g_sshd_task);
    }
}

bool listen_wanted(std::string& why) {
    bool enabled = false;
    bool key = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        enabled = g_enabled;
        key = !g_key_line.empty();
    }
    if (!enabled) {
        why = "SSH is off";
        return false;
    }
    if (!key && !api::claimed()) {
        why = "no public key and no API token: nobody could log in";
        return false;
    }
    why.clear();
    return true;
}

void log_resources(const char* when) {
    const unsigned sshd_free = g_sshd_task != nullptr ? uxTaskGetStackHighWaterMark(g_sshd_task) : 0;
    const unsigned cmd_free = g_cmd_task != nullptr ? uxTaskGetStackHighWaterMark(g_cmd_task) : 0;
    ESP_LOGI(TAG,
             "%s: internal heap %u free (min %u, largest %u), PSRAM %u free; stack left: sshd %u of %u, ssh_cmd %u "
             "of %u",
             when, static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)), sshd_free,
             static_cast<unsigned>(kSshdStack), cmd_free, static_cast<unsigned>(kCmdStack));
}

// ---- the session ----------------------------------------------------------------------

/// One connection, from accept to close; all of it runs on the sshd task.
class Session {
public:
    bool active() const { return s_ != nullptr; }

    void begin(ssh_bind bind, int fd, const char* from, ssh_key auth_key) {
        auth_key_ = auth_key;
        from_ = from;
        accepted_us_ = now_us();
        last_input_us_ = accepted_us_;
        s_ = ssh_new();
        if (s_ == nullptr) {
            ::close(fd);
            return;
        }
        long timeout_s = 10;
        ssh_options_set(s_, SSH_OPTIONS_TIMEOUT, &timeout_s);
        if (ssh_bind_accept_fd(bind, s_, fd) != SSH_OK) {
            ESP_LOGW(TAG, "accept from %s failed: %s", from, ssh_get_error(bind));
            ssh_free(s_);
            s_ = nullptr;
            ::close(fd);
            return;
        }
        server_cb_ = {};
        server_cb_.userdata = this;
        server_cb_.auth_none_function = &Session::on_auth_none;
        server_cb_.auth_password_function = &Session::on_auth_password;
        server_cb_.auth_pubkey_function = &Session::on_auth_pubkey;
        server_cb_.channel_open_request_session_function = &Session::on_channel_open;
        ssh_callbacks_init(&server_cb_);
        ssh_set_server_callbacks(s_, &server_cb_);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_session = true;
            g_session_from = from_;
            g_session_user.clear();
            g_session_start_us = accepted_us_;
        }
        if (ssh_handle_key_exchange(s_) != SSH_OK) {
            ESP_LOGW(TAG, "key exchange with %s failed: %s", from, ssh_get_error(s_));
            end("key exchange failed");
            return;
        }
        ssh_set_auth_methods(s_, auth_methods());
        ev_ = ssh_event_new();
        if (ev_ == nullptr || ssh_event_add_session(ev_, s_) != SSH_OK) {
            end("out of memory");
            return;
        }
        log_resources("after key exchange");
    }

    /// One turn of the loop: libssh I/O, then queued output, then timers.
    void step() {
        if (!active()) return;
        if (ssh_event_dopoll(ev_, 50) == SSH_ERROR) {
            end(ssh_is_connected(s_) ? "I/O error" : "client went away");
            return;
        }
        if (!ssh_is_connected(s_) || (ch_ != nullptr && ssh_channel_is_closed(ch_))) {
            end("client closed the session");
            return;
        }
        if (want_banner_) {
            want_banner_ = false;
            banner();
            prompt();
        }
        if (!pending_exec_.empty()) {
            std::string line;
            line.swap(pending_exec_);
            start_command(line);
        }
        pump_output();
        if (closing_) {
            end(close_reason_);
            return;
        }
        const int64_t now = now_us();
        if (!authed_ && now - accepted_us_ > kLoginLimitUs) {
            end("not logged in within 30 s");
        } else if (authed_ && mode_ == Mode::Shell && !cmd_mine_ && now - last_input_us_ > kIdleLimitUs) {
            write_raw("\r\nIdle for 30 minutes; closing.\r\n");
            end("idle for 30 minutes");
        } else if (mode_ == Mode::Shell && peer_eof_ && !cmd_mine_) {
            end("end of input");
        }
    }

    /// Ends the session. A running command carries on (§10.5.8).
    void end(const std::string& why) {
        if (!active()) return;
        if (cmd_mine_ && g_cmd_running.load()) {
            g_out_attached.store(false);
            g_cmd_detached.store(true);
            ESP_LOGW(TAG, "session from %s closed while '%s' runs; it carries on", from_.c_str(), cmd_line_.c_str());
        }
        if (ch_ != nullptr) {
            if (!ssh_channel_is_closed(ch_)) ssh_channel_close(ch_);
            ssh_channel_free(ch_);
            ch_ = nullptr;
        }
        if (ev_ != nullptr) {
            ssh_event_remove_session(ev_, s_);
            ssh_event_free(ev_);
            ev_ = nullptr;
        }
        ssh_disconnect(s_);
        ssh_free(s_);
        s_ = nullptr;
        ESP_LOGI(TAG, "session from %s closed (%s)", from_.c_str(), why.c_str());
        log_resources("session closed");
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_session = false;
            g_session_from.clear();
            g_session_user.clear();
        }
        *this = Session{};
    }

private:
    enum class Mode { None, Shell, Exec };

    int auth_methods() const {
        return (auth_key_ != nullptr ? SSH_AUTH_METHOD_PUBLICKEY : 0) |
               (api::claimed() ? SSH_AUTH_METHOD_PASSWORD : 0);
    }

    void note_user(const char* user) {
        user_ = sanitise_user(user);
    }

    bool too_many_attempts() {
        if (++attempts_ <= kMaxAuthAttempts) return false;
        close_reason_ = "too many login attempts";
        closing_ = true;
        return true;
    }

    void logged_in(const char* how) {
        authed_ = true;
        ESP_LOGI(TAG, "%s logged in from %s with %s", user_.c_str(), from_.c_str(), how);
        std::lock_guard<std::mutex> lk(g_mu);
        g_session_user = user_;
    }

    static int on_auth_none(ssh_session s, const char* user, void* ud) {
        auto* self = static_cast<Session*>(ud);
        self->note_user(user);
        ssh_set_auth_methods(s, self->auth_methods());
        return SSH_AUTH_DENIED;
    }

    static int on_auth_password(ssh_session, const char* user, const char* password, void* ud) {
        auto* self = static_cast<Session*>(ud);
        self->note_user(user);
        if (self->too_many_attempts()) return SSH_AUTH_DENIED;
        switch (api::check_token(password != nullptr ? password : "")) {
            case api::TokenCheck::Ok: self->logged_in("the API token"); return SSH_AUTH_SUCCESS;
            case api::TokenCheck::Throttled:
                ESP_LOGW(TAG, "login from %s not checked: too many recent failures", self->from_.c_str());
                return SSH_AUTH_DENIED;
            default: ESP_LOGW(TAG, "failed login from %s", self->from_.c_str()); return SSH_AUTH_DENIED;
        }
    }

    static int on_auth_pubkey(ssh_session, const char* user, struct ssh_key_struct* pubkey, char state, void* ud) {
        auto* self = static_cast<Session*>(ud);
        self->note_user(user);
        if (self->auth_key_ == nullptr) return SSH_AUTH_DENIED;
        const bool match = ssh_key_cmp(self->auth_key_, pubkey, SSH_KEY_CMP_PUBLIC) == 0;
        if (state == SSH_PUBLICKEY_STATE_NONE) {
            return match ? SSH_AUTH_SUCCESS : SSH_AUTH_DENIED;  // a probe: not counted
        }
        if (self->too_many_attempts()) return SSH_AUTH_DENIED;
        if (state == SSH_PUBLICKEY_STATE_VALID && match) {
            if (!api::auth_attempt_allowed()) {
                ESP_LOGW(TAG, "login from %s not checked: too many recent failures", self->from_.c_str());
                return SSH_AUTH_DENIED;
            }
            self->logged_in(("publickey (" + fingerprint(pubkey) + ")").c_str());
            return SSH_AUTH_SUCCESS;
        }
        api::record_auth_failure();
        ESP_LOGW(TAG, "failed login from %s (bad signature)", self->from_.c_str());
        return SSH_AUTH_DENIED;
    }

    static ssh_channel on_channel_open(ssh_session s, void* ud) {
        auto* self = static_cast<Session*>(ud);
        if (!self->authed_ || self->ch_ != nullptr) return nullptr;
        self->ch_ = ssh_channel_new(s);
        if (self->ch_ == nullptr) return nullptr;
        self->ch_cb_ = {};
        self->ch_cb_.userdata = self;
        self->ch_cb_.channel_data_function = &Session::on_data;
        self->ch_cb_.channel_eof_function = &Session::on_eof;
        self->ch_cb_.channel_close_function = &Session::on_close;
        self->ch_cb_.channel_pty_request_function = &Session::on_pty;
        self->ch_cb_.channel_pty_window_change_function = &Session::on_window;
        self->ch_cb_.channel_shell_request_function = &Session::on_shell;
        self->ch_cb_.channel_exec_request_function = &Session::on_exec;
        self->ch_cb_.channel_subsystem_request_function = &Session::on_subsystem;
        ssh_callbacks_init(&self->ch_cb_);
        ssh_set_channel_callbacks(self->ch_, &self->ch_cb_);
        return self->ch_;
    }

    static int on_pty(ssh_session, ssh_channel, const char* term, int width, int, int, int, void* ud) {
        auto* self = static_cast<Session*>(ud);
        self->pty_ = true;
        self->cols_ = width;
        self->dumb_ = term != nullptr && std::strcmp(term, "dumb") == 0;
        return 0;
    }

    static int on_window(ssh_session, ssh_channel, int width, int, int, int, void* ud) {
        static_cast<Session*>(ud)->cols_ = width;
        return 0;
    }

    static int on_shell(ssh_session, ssh_channel, void* ud) {
        auto* self = static_cast<Session*>(ud);
        if (self->mode_ != Mode::None) return 1;
        self->mode_ = Mode::Shell;
        self->want_banner_ = true;
        return 0;
    }

    static int on_exec(ssh_session, ssh_channel, const char* command, void* ud) {
        auto* self = static_cast<Session*>(ud);
        if (self->mode_ != Mode::None || command == nullptr) return 1;
        self->mode_ = Mode::Exec;
        self->pending_exec_ = command;
        if (self->pending_exec_.empty()) self->pending_exec_ = "help";
        return 0;
    }

    static int on_subsystem(ssh_session, ssh_channel, const char* subsystem, void* ud) {
        auto* self = static_cast<Session*>(ud);
        ESP_LOGI(TAG, "refused subsystem '%s' from %s (no SFTP/SCP in this version)",
                 sanitise_user(subsystem).c_str(), self->from_.c_str());
        return 1;
    }

    static int on_data(ssh_session, ssh_channel, void* data, uint32_t len, int is_stderr, void* ud) {
        auto* self = static_cast<Session*>(ud);
        if (is_stderr) return static_cast<int>(len);
        self->last_input_us_ = now_us();
        const auto* p = static_cast<const char*>(data);
        if (self->cmd_mine_) {
            xStreamBufferSend(g_in_sb, p, len, 0);  // for Ctrl+C; never blocks
        } else if (self->mode_ == Mode::Shell) {
            for (uint32_t i = 0; i < len; ++i) self->key(p[i]);
        }
        return static_cast<int>(len);
    }

    static void on_eof(ssh_session, ssh_channel, void* ud) { static_cast<Session*>(ud)->peer_eof_ = true; }

    static void on_close(ssh_session, ssh_channel, void* ud) {
        auto* self = static_cast<Session*>(ud);
        self->closing_ = true;
        self->close_reason_ = "client closed the channel";
    }

    // ---- output ----

    void write_raw(std::string_view s) {
        if (ch_ == nullptr || s.empty()) return;
        if (ssh_channel_write(ch_, s.data(), static_cast<uint32_t>(s.size())) == SSH_ERROR) {
            closing_ = true;
            close_reason_ = "write failed";
        }
    }

    /// With a pty, '\n' becomes "\r\n" (there is no tty driver to do it).
    void write_text(std::string_view s, bool to_stderr = false) {
        if (ch_ == nullptr || s.empty()) return;
        std::string out;
        if (pty_) {
            out.reserve(s.size() + 16);
            char prev = 0;
            for (char c : s) {
                if (c == '\n' && prev != '\r') out.push_back('\r');
                out.push_back(c);
                prev = c;
            }
            s = out;
        }
        const int rc = to_stderr ? ssh_channel_write_stderr(ch_, s.data(), static_cast<uint32_t>(s.size()))
                                 : ssh_channel_write(ch_, s.data(), static_cast<uint32_t>(s.size()));
        if (rc == SSH_ERROR) {
            closing_ = true;
            close_reason_ = "write failed";
        }
    }

    void banner() {
        const esp_app_desc_t* app = esp_app_get_description();
        std::string b = std::string("DFU32 ") + app->version + " on " + CONFIG_DFU32_BOARD_NAME +
                        " (SSH console, proof of concept). Type 'help' for the commands, 'exit' to leave.\n";
        if (!api::claimed()) {
            b += "No API token is set: anyone on the network can control DFU32 (SPEC.md 9.3).\n";
        }
        if (g_cmd_running.load()) {
            std::lock_guard<std::mutex> lk(g_mu);
            b += "'" + g_cmd_line + "' from an earlier session is still running.\n";
        }
        write_text(b);
    }

    void prompt() {
        if (mode_ != Mode::Shell) return;
        write_raw(pty_ && !dumb_ ? "\x1b[32mdfu32> \x1b[0m" : "dfu32> ");
    }

    void pump_output() {
        if (!cmd_mine_) return;
        char buf[512];
        size_t n = 0;
        while ((n = xStreamBufferReceive(g_out_sb, buf, sizeof(buf), 0)) > 0) write_text(std::string_view(buf, n));
        // Log lines logged since the command started (§10.5.8); stderr for exec.
        uint64_t end = log_pos_;
        const std::string logs = runlog::idf::log_read(log_pos_, 2048, end);
        log_pos_ = end;
        if (!logs.empty()) write_text(logs, mode_ == Mode::Exec);
        if (g_cmd_running.load()) return;
        // Done: whatever it wrote last is in the buffer now (it flushed first).
        while ((n = xStreamBufferReceive(g_out_sb, buf, sizeof(buf), 0)) > 0) write_text(std::string_view(buf, n));
        if (const uint32_t lost = g_dropped.exchange(0); lost > 0) {
            write_text("[" + std::to_string(lost) + " bytes of output dropped]\n");
        }
        cmd_mine_ = false;
        if (mode_ == Mode::Exec) {
            ssh_channel_request_send_exit_status(ch_, g_cmd_status.load());
            ssh_channel_send_eof(ch_);
            closing_ = true;
            close_reason_ = "command finished";
        } else {
            prompt();
        }
    }

    // ---- input ----

    void start_command(const std::string& line) {
        if (g_cmd_running.load()) {
            std::string running;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                running = g_cmd_line;
            }
            const unsigned secs = static_cast<unsigned>((now_us() - g_cmd_start_us) / 1000000);
            write_text("Busy: '" + running + "' from an earlier session is still running (" + std::to_string(secs) +
                           " s)\n",
                       mode_ == Mode::Exec);
            if (mode_ == Mode::Exec) {
                ssh_channel_request_send_exit_status(ch_, 1);
                ssh_channel_send_eof(ch_);
                closing_ = true;
                close_reason_ = "busy";
            } else {
                prompt();
            }
            return;
        }
        char* copy = static_cast<char*>(std::malloc(line.size() + 1));
        if (copy == nullptr) {
            write_text("Out of memory\n");
            prompt();
            return;
        }
        std::memcpy(copy, line.c_str(), line.size() + 1);
        xStreamBufferReset(g_out_sb);
        xStreamBufferReset(g_in_sb);
        g_dropped.store(0);
        g_cmd_detached.store(false);
        g_out_attached.store(true);
        log_pos_ = runlog::idf::log_position();
        cmd_line_ = line;
        g_cmd_start_us = now_us();
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_cmd_line = line;
        }
        cmd_mine_ = true;
        g_cmd_running.store(true);
        if (xQueueSend(g_cmd_q, &copy, 0) != pdTRUE) {
            std::free(copy);
            g_cmd_running.store(false);
            cmd_mine_ = false;
            write_text("Busy\n");
            prompt();
        }
    }

    void submit() {
        std::string line;
        line.swap(line_);
        while (!line.empty() && line.back() == ' ') line.pop_back();
        size_t i = 0;
        while (i < line.size() && line[i] == ' ') ++i;
        line.erase(0, i);
        if (line.empty()) {
            prompt();
        } else if (line == "exit" || line == "logout" || line == "quit") {
            closing_ = true;
            close_reason_ = "logged out";
        } else {
            start_command(line);
        }
    }

    /// The PoC's line input: printable ASCII, Backspace, Ctrl+U, Ctrl+C,
    /// Ctrl+D, Enter; escape sequences are swallowed. The real line editor
    /// (history, Tab, cursor keys; dfu32_core/line_editor.hpp) is step 2.
    void key(char c) {
        const bool echo = pty_;
        if (esc_ == 1) {
            esc_ = (c == '[' || c == 'O') ? 2 : 0;
            return;
        }
        if (esc_ == 2) {
            if (c >= 0x40 && c <= 0x7e) esc_ = 0;
            return;
        }
        if (c == '\n' && last_cr_) {
            last_cr_ = false;
            return;
        }
        last_cr_ = c == '\r';
        switch (c) {
            case 0x1b: esc_ = 1; return;
            case '\r':
            case '\n':
                if (echo) write_raw("\r\n");
                submit();
                return;
            case 0x7f:
            case 0x08:
                if (!line_.empty()) {
                    line_.pop_back();
                    if (echo) write_raw("\b \b");
                }
                return;
            case 0x15:  // Ctrl+U
                line_.clear();
                if (echo) {
                    write_raw("\r\x1b[K");
                    prompt();
                }
                return;
            case 0x03:  // Ctrl+C
                line_.clear();
                if (echo) write_raw("^C\r\n");
                prompt();
                return;
            case 0x04:  // Ctrl+D
                if (line_.empty()) {
                    if (echo) write_raw("logout\r\n");
                    closing_ = true;
                    close_reason_ = "logged out";
                }
                return;
            default:
                if (c >= 0x20 && c <= 0x7e && line_.size() < kMaxLine) {
                    line_.push_back(c);
                    if (echo) write_raw(std::string_view(&c, 1));
                }
                return;
        }
    }

    ssh_session s_ = nullptr;
    ssh_event ev_ = nullptr;
    ssh_channel ch_ = nullptr;
    ssh_key auth_key_ = nullptr;  // owned by the listener
    ssh_server_callbacks_struct server_cb_{};
    ssh_channel_callbacks_struct ch_cb_{};
    std::string from_;
    std::string user_;
    int64_t accepted_us_ = 0;
    int64_t last_input_us_ = 0;
    int attempts_ = 0;
    bool authed_ = false;
    Mode mode_ = Mode::None;
    bool pty_ = false;
    bool dumb_ = false;
    int cols_ = 80;
    bool want_banner_ = false;
    std::string pending_exec_;
    std::string line_;
    int esc_ = 0;
    bool last_cr_ = false;
    bool cmd_mine_ = false;
    std::string cmd_line_;
    uint64_t log_pos_ = 0;
    bool peer_eof_ = false;
    bool closing_ = false;
    std::string close_reason_;
};

// ---- the listener ------------------------------------------------------------------

/// A second connection while a session is open (§10.5.7): our version line,
/// then an unencrypted SSH_MSG_DISCONNECT (RFC 4253 §11.1, reason 12 "too
/// many connections"), so OpenSSH says why instead of "connection closed".
void refuse_busy(int fd, const char* from) {
    static constexpr char kMsg[] = "too many connections: an SSH session is already open";
    std::string payload;
    auto put_u32 = [&](uint32_t v) {
        for (int shift = 24; shift >= 0; shift -= 8) payload.push_back(static_cast<char>((v >> shift) & 0xff));
    };
    payload.push_back(1);  // SSH_MSG_DISCONNECT
    put_u32(12);           // SSH_DISCONNECT_TOO_MANY_CONNECTIONS
    put_u32(sizeof(kMsg) - 1);
    payload.append(kMsg, sizeof(kMsg) - 1);
    put_u32(0);  // language tag ""
    size_t pad = 8 - ((4 + 1 + payload.size()) % 8);
    if (pad < 4) pad += 8;
    std::string pkt;
    const uint32_t packet_len = static_cast<uint32_t>(1 + payload.size() + pad);
    for (int shift = 24; shift >= 0; shift -= 8) pkt.push_back(static_cast<char>((packet_len >> shift) & 0xff));
    pkt.push_back(static_cast<char>(pad));
    pkt += payload;
    pkt.append(pad, '\0');
    const std::string version = "SSH-2.0-DFU32\r\n";
    send(fd, version.data(), version.size(), 0);
    send(fd, pkt.data(), pkt.size(), 0);
    // Read (and drop) what the client sends until it hangs up, up to 1 s, so
    // our close isn't a reset that throws away the message before it's read.
    timeval tv{0, 200000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char sink[128];
    for (int i = 0; i < 5; ++i) {
        const ssize_t n = recv(fd, sink, sizeof(sink), 0);
        if (n == 0) break;
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;
    }
    ::close(fd);
    ESP_LOGI(TAG, "refused a second connection from %s: a session is open", from);
}

class Listener {
public:
    bool open() {
        std::string hk_text;
        ssh_key hk = nullptr;
        if (nvs_read_str(kNvsHostKey, hk_text) &&
            ssh_pki_import_privkey_base64(hk_text.c_str(), nullptr, nullptr, nullptr, &hk) != SSH_OK) {
            ESP_LOGW(TAG, "stored host key doesn't load; making a new one (clients will see a changed host key)");
            hk = nullptr;
            hk_text.clear();
        }
        if (hk == nullptr) {
            const int64_t t0 = now_us();
            char* b64 = nullptr;
            if (ssh_pki_generate_key(SSH_KEYTYPE_ED25519, nullptr, &hk) != SSH_OK ||
                ssh_pki_export_privkey_base64(hk, nullptr, nullptr, nullptr, &b64) != SSH_OK || b64 == nullptr) {
                ESP_LOGE(TAG, "couldn't make a host key");
                if (hk != nullptr) ssh_key_free(hk);
                return false;
            }
            hk_text = b64;
            ssh_string_free_char(b64);
            if (!nvs_write_str(kNvsHostKey, hk_text)) ESP_LOGE(TAG, "couldn't store the host key; it changes at reboot");
            ESP_LOGI(TAG, "made a new Ed25519 host key in %u ms",
                     static_cast<unsigned>((now_us() - t0) / 1000));
        }
        const std::string fp = fingerprint(hk);
        ssh_key_free(hk);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_hostkey_fp = fp;
        }

        bind_ = ssh_bind_new();
        if (bind_ == nullptr) return false;
        bool process_config = false;
        int rsa_min = 2048;
        struct Opt {
            enum ssh_bind_options_e o;
            const void* v;
            const char* name;
        };
        const Opt opts[] = {
            {SSH_BIND_OPTIONS_PROCESS_CONFIG, &process_config, "process config"},
            {SSH_BIND_OPTIONS_BINDADDR, "0.0.0.0", "bind address"},
            {SSH_BIND_OPTIONS_BINDPORT_STR, kPortStr, "port"},
            {SSH_BIND_OPTIONS_IMPORT_KEY_STR, hk_text.c_str(), "host key"},
            {SSH_BIND_OPTIONS_HOSTKEY_ALGORITHMS, kHostKeyAlgs, "host key algorithms"},
            {SSH_BIND_OPTIONS_KEY_EXCHANGE, kKex, "key exchange"},
            {SSH_BIND_OPTIONS_CIPHERS_C_S, kCiphers, "ciphers c->s"},
            {SSH_BIND_OPTIONS_CIPHERS_S_C, kCiphers, "ciphers s->c"},
            {SSH_BIND_OPTIONS_HMAC_C_S, kMacs, "MACs c->s"},
            {SSH_BIND_OPTIONS_HMAC_S_C, kMacs, "MACs s->c"},
            {SSH_BIND_OPTIONS_PUBKEY_ACCEPTED_KEY_TYPES, kUserKeyAlgs, "user key algorithms"},
            {SSH_BIND_OPTIONS_RSA_MIN_SIZE, &rsa_min, "RSA minimum"},
        };
        for (const Opt& o : opts) {
            if (ssh_bind_options_set(bind_, o.o, o.v) != SSH_OK) {
                ESP_LOGE(TAG, "bind option '%s' refused: %s", o.name, ssh_get_error(bind_));
                if (o.o == SSH_BIND_OPTIONS_IMPORT_KEY_STR) {
                    close();
                    return false;
                }
            }
        }
        if (ssh_bind_listen(bind_) != SSH_OK) {
            ESP_LOGE(TAG, "listen on port %u failed: %s", kPort, ssh_get_error(bind_));
            close();
            return false;
        }
        mdns_service_add(nullptr, "_ssh", "_tcp", kPort, nullptr, 0);
        ESP_LOGI(TAG, "listening on port %u; host key %s", kPort, fp.c_str());
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_listening = true;
        }
        log_resources("listening");
        return true;
    }

    void close() {
        if (bind_ == nullptr) return;
        mdns_service_remove("_ssh", "_tcp");
        ssh_bind_free(bind_);
        bind_ = nullptr;
        std::lock_guard<std::mutex> lk(g_mu);
        g_listening = false;
    }

    /// Serves until SSH should stop listening or the host key is replaced.
    void serve() {
        Session sess;
        ssh_key auth_key = nullptr;
        uint32_t seen_gen = 0;
        const int bind_fd = ssh_bind_get_fd(bind_);
        for (;;) {
            std::string why;
            if (!listen_wanted(why) || g_hostkey_reset.load()) {
                sess.end(why.empty() ? "host key replaced" : why);
                break;
            }
            if (const uint32_t gen = g_settings_gen.load(); gen != seen_gen && !sess.active()) {
                // The authorized key is re-read between sessions. (Ending a
                // session whose key changed is step 2, §10.5.4.)
                seen_gen = gen;
                if (auth_key != nullptr) ssh_key_free(auth_key);
                auth_key = nullptr;
                std::string line;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    line = g_key_line;
                }
                std::string norm;
                if (!line.empty() && !parse_key_line(line, auth_key, norm).empty()) {
                    ESP_LOGE(TAG, "stored authorized key doesn't parse; public key login is off");
                    auth_key = nullptr;
                }
            }
            sess.step();
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(bind_fd, &rd);
            timeval tv{0, sess.active() ? 0 : 200000};
            if (select(bind_fd + 1, &rd, nullptr, nullptr, &tv) <= 0 || !FD_ISSET(bind_fd, &rd)) continue;
            sockaddr_in addr{};
            socklen_t alen = sizeof(addr);
            const int fd = accept(bind_fd, reinterpret_cast<sockaddr*>(&addr), &alen);
            if (fd < 0) continue;
            char from[16] = "?";
            inet_ntoa_r(addr.sin_addr, from, sizeof(from));
            if (sess.active()) {
                refuse_busy(fd, from);
            } else {
                ESP_LOGI(TAG, "connection from %s", from);
                sess.begin(bind_, fd, from, auth_key);
            }
        }
        if (auth_key != nullptr) ssh_key_free(auth_key);
    }

private:
    ssh_bind bind_ = nullptr;
};

void sshd_task(void*) {
    if (ssh_init() != SSH_OK) {
        ESP_LOGE(TAG, "libssh init failed; SSH is unavailable");
        vTaskDelete(nullptr);
        return;
    }
    std::string last_why;
    for (;;) {
        std::string why;
        if (g_hostkey_reset.exchange(false)) {
            nvs_write_str(kNvsHostKey, "");  // the next open() makes a new one
        }
        if (!listen_wanted(why)) {
            {
                std::lock_guard<std::mutex> lk(g_mu);
                g_not_listening_why = why;
            }
            if (why != last_why) ESP_LOGI(TAG, "not listening: %s", why.c_str());
            last_why = why;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }
        last_why.clear();
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_not_listening_why.clear();
        }
        Listener l;
        if (!l.open()) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        l.serve();
        l.close();
    }
}

}  // namespace

bool built_in() { return true; }

bool start(RunLine run_line) {
    if (g_sshd_task != nullptr) return true;
    g_run_line = run_line;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_enabled = nvs_read_enabled();
        nvs_read_str(kNvsKey, g_key_line);
        ssh_key k = nullptr;
        std::string norm;
        if (!g_key_line.empty()) {
            if (parse_key_line(g_key_line, k, norm).empty()) {
                g_key_fp = fingerprint(k);
                ssh_key_free(k);
            } else {
                ESP_LOGE(TAG, "stored authorized key doesn't parse; ignoring it");
                g_key_line.clear();
            }
        }
    }
    if (sshd_vfs_register() != ESP_OK) {
        ESP_LOGE(TAG, "couldn't register /dev/sshd");
        return false;
    }
    g_out_file = std::fopen("/dev/sshd/out", "w");
    g_out_sb = xStreamBufferCreateWithCaps(kOutBufBytes, 1, MALLOC_CAP_SPIRAM);
    g_in_sb = xStreamBufferCreateWithCaps(kInBufBytes, 1, MALLOC_CAP_SPIRAM);
    g_cmd_q = xQueueCreate(1, sizeof(char*));
    if (g_out_file == nullptr || g_out_sb == nullptr || g_in_sb == nullptr || g_cmd_q == nullptr) {
        ESP_LOGE(TAG, "out of memory starting SSH");
        return false;
    }
    std::setvbuf(g_out_file, nullptr, _IOLBF, 256);
    if (xTaskCreate(&cmd_task, "ssh_cmd", kCmdStack, nullptr, 2, &g_cmd_task) != pdPASS ||
        xTaskCreate(&sshd_task, "sshd", kSshdStack, nullptr, 3, &g_sshd_task) != pdPASS) {
        ESP_LOGE(TAG, "couldn't start the SSH tasks");
        return false;
    }
    return true;
}

Status status() {
    Status st;
    st.built_in = true;
    st.port = kPort;
    st.password_login = api::claimed();
    std::lock_guard<std::mutex> lk(g_mu);
    st.enabled = g_enabled;
    st.listening = g_listening;
    st.not_listening_why = g_listening ? "" : g_not_listening_why;
    st.key_line = g_key_line;
    st.key_fingerprint = g_key_fp;
    st.hostkey_fingerprint = g_hostkey_fp;
    st.session = g_session;
    st.session_from = g_session_from;
    st.session_user = g_session_user;
    st.session_age_s = g_session ? static_cast<uint32_t>((now_us() - g_session_start_us) / 1000000) : 0;
    st.session_command = g_cmd_line;
    st.detached_command = g_cmd_detached.load();
    return st;
}

std::string set_enabled(bool on) {
    if (on) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_key_line.empty() && !api::claimed()) return "add a public key or require an API token first";
    }
    if (!nvs_write_enabled(on)) return "NVS write failed";
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_enabled = on;
    }
    g_settings_gen.fetch_add(1);
    if (g_sshd_task != nullptr) xTaskNotifyGive(g_sshd_task);
    return "";
}

std::string set_key(const std::string& line) {
    std::string norm;
    std::string fp;
    if (!line.empty()) {
        ssh_key k = nullptr;
        const std::string err = parse_key_line(line, k, norm);
        if (!err.empty()) return err;
        fp = fingerprint(k);
        ssh_key_free(k);
    }
    if (!nvs_write_str(kNvsKey, norm)) return "NVS write failed";
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_key_line = norm;
        g_key_fp = fp;
    }
    g_settings_gen.fetch_add(1);
    if (g_sshd_task != nullptr) xTaskNotifyGive(g_sshd_task);
    return "";
}

std::string new_hostkey(std::string& fingerprint_out) {
    g_hostkey_reset.store(true);
    if (g_sshd_task != nullptr) xTaskNotifyGive(g_sshd_task);
    // The sshd task makes the key when it next opens the listener.
    for (int i = 0; i < 50; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (!g_hostkey_reset.load()) {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_listening) {
                fingerprint_out = g_hostkey_fp;
                return "";
            }
        }
    }
    fingerprint_out.clear();
    return "";  // not listening (SSH off): the new key is made when it next starts
}

}  // namespace dfu32::sshd

extern "C" ssize_t sshd_out_write(const void* data, size_t size) {
    using namespace dfu32::sshd;
    if (!g_out_attached.load() || g_out_sb == nullptr) return static_cast<ssize_t>(size);
    const size_t sent = xStreamBufferSend(g_out_sb, data, size, kOutWait);
    if (sent < size) g_dropped.fetch_add(static_cast<uint32_t>(size - sent));
    return static_cast<ssize_t>(size);
}

#endif  // CONFIG_DFU32_SSH
