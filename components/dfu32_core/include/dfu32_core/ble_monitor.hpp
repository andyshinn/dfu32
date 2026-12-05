// SPDX-License-Identifier: MIT
//
// The live BLE signal monitor's table (SPEC.md §10.4.3), pure so it is
// host-tested: devices keyed by address with the latest, smoothed (a
// time-weighted EMA), min and max RSSI; stale and drop ages; eviction when
// full; a name cache that outlives the table; the configured target pinned
// as one row fed by its app MAC and MAC+1; the viewer filters and order;
// signal bars; and the two outputs, the NDJSON snapshot line (§10.4.4) and
// the console table (§10.4.6). The scanning, the lease and the viewers live
// in components/monitor; nothing here locks, so the caller serialises.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dfu32::monitor {

inline constexpr size_t kSlots = 64;         // devices in the table
inline constexpr size_t kNameSlots = 128;    // address -> name cache, least recently heard evicted
inline constexpr size_t kNameMax = 31;       // bytes kept of a name
inline constexpr uint64_t kStaleMs = 10000;  // not heard this long: shown greyed
inline constexpr uint64_t kDropMs = 30000;   // not heard this long: dropped (never the target)
inline constexpr double kTauMs = 5000.0;     // EMA time constant
inline constexpr int kDefaultMinRssi = -90;  // default minimum smoothed RSSI filter
inline constexpr int kMinRssiFloor = -127;   // accepted range of min_rssi
inline constexpr int kMinRssiCeil = 0;

/// A BLE address as a 48-bit integer, MSB first: "C2:4E:11:9A:03:7F" is
/// 0xC24E119A037F, so the last octet is the low byte.
using Addr = uint64_t;

/// "C2:4E:11:9A:03:7F" (upper case).
std::string addr_str(Addr a);
/// Accepts either case, ':' separators; false if malformed.
bool parse_addr(std::string_view text, Addr& out);
/// Bootloader address after a 0xA8 reset: the last octet + 1, wrapping
/// without carry (the same rule as api::mac_plus_one and ble::Mac::plus_one).
constexpr Addr plus_one(Addr a) { return (a & ~Addr{0xFF}) | ((a + 1) & 0xFF); }

/// Signal bars 0-4 from a smoothed RSSI: >= -60 4, >= -70 3, >= -80 2,
/// >= -90 1, else 0 (thresholds to calibrate on the bench, OPEN_QUESTIONS).
int bars(int avg) noexcept;

/// One advertising report. `has_rssi` false is a name-only update (a scan
/// response reported again with its name): it refreshes the name cache and
/// the DFU service flag of a device already in the table, but adds no RSSI
/// sample and creates no row.
struct Sample {
    Addr addr = 0;
    uint8_t addr_type = 1;  // 0 public, else random
    int rssi = 0;
    bool has_rssi = true;
    std::string_view name;  // "" if this report carried none
    bool connectable = false;
    bool dfu_service = false;  // advertises the legacy DFU service UUID
};

enum class Via : uint8_t { App, MacPlusOne };
const char* to_string(Via v) noexcept;  // "app" | "mac_plus_one"

/// One device as a viewer sees it.
struct Row {
    Addr addr = 0;
    uint8_t addr_type = 1;
    std::string name;     // raw bytes, at most kNameMax (sanitised on output)
    int rssi = 0;         // latest
    int avg = 0;          // smoothed, rounded
    int min = 0, max = 0;
    int bars = 0;
    uint64_t age_ms = 0;  // since last heard
    uint32_t adverts = 0;
    bool stale = false;
    bool connectable = false;
    const char* dfu = nullptr;  // api::classify_dfu, or nullptr
    bool pinned = false;        // the configured target
    Via via = Via::App;         // pinned only: which address was heard last
};

/// Viewer filters (§10.4.3). Defaults: DFU-looking only and >= -90 dBm.
/// The pinned target is shown whatever they say.
struct Filters {
    bool dfu_only = true;
    std::optional<int> min_rssi = kDefaultMinRssi;  // nullopt = off
    std::string match;                              // case-insensitive substring of name or address; "" = off
    /// Every filter off (`all=1`, `--all`).
    static Filters all() {
        Filters f;
        f.dfu_only = false;
        f.min_rssi.reset();
        return f;
    }
    bool passes(const Row& r) const;
};

struct View {
    std::vector<Row> rows;  // pinned first, then by smoothed RSSI, strongest first
    uint32_t hidden = 0;    // devices the filters left out
};

class Table {
public:
    /// Pins `app` (and its MAC+1) as the target with id `id`; nullopt unpins.
    /// The old pinned row becomes an ordinary row under the address it was
    /// last heard at; rows already in the table for the new app MAC or MAC+1
    /// merge into the pinned row, keeping their history.
    void set_target(std::optional<Addr> app, std::string id);
    std::optional<Addr> target() const noexcept { return target_; }
    const std::string& target_id() const noexcept { return target_id_; }

    /// Adds one report heard at `now_ms`. `active_window`: heard during an
    /// active scan window (see wants_name_window()).
    void observe(const Sample& s, uint64_t now_ms, bool active_window = false);
    /// Drops rows not heard for kDropMs (never the pinned one).
    void expire(uint64_t now_ms);
    /// Empties the table (a session ended). The name cache and target stay.
    void clear();

    /// An active window ended: every row has had its chance at a scan
    /// response, so none of them asks for another.
    void active_window_done() noexcept;
    /// True while a row that is not stale still has no name and hasn't been
    /// through an active window yet: the scan cycle then shortens its passive
    /// window, so a device that sends its name only in a scan response gets it
    /// within about 10 s.
    bool wants_name_window(uint64_t now_ms) const;

    /// The rows `f` lets through, ordered, with the count it hid.
    View view(const Filters& f, uint64_t now_ms) const;
    /// The pinned row, if the target has been heard this session.
    std::optional<Row> pinned(uint64_t now_ms) const;

    size_t size() const noexcept;
    /// Cached name for `a`, or "".
    std::string_view name_of(Addr a) const noexcept;

private:
    struct Entry {
        bool used = false;
        bool pinned = false;
        bool awaiting_name = false;
        Via via = Via::App;
        Addr addr = 0;
        uint8_t addr_type = 1;
        int8_t rssi = 0, min = 0, max = 0;
        bool connectable = false;
        bool dfu_service = false;
        float avg = 0;
        uint32_t adverts = 0;
        uint64_t last_ms = 0;
    };
    struct NameEntry {
        bool used = false;
        uint8_t len = 0;
        Addr addr = 0;
        uint64_t last_ms = 0;
        std::array<char, kNameMax> name{};
    };

    bool is_target_addr(Addr a) const noexcept;
    Entry* find(Addr a) noexcept;
    Entry* find_pinned() noexcept;
    const Entry* find_pinned() const noexcept;
    Entry* take_slot(int rssi, bool force, uint64_t now_ms);
    void remember_name(Addr a, std::string_view name, uint64_t now_ms);
    Row to_row(const Entry& e, uint64_t now_ms) const;

    std::array<Entry, kSlots> slots_{};
    std::array<NameEntry, kNameSlots> names_{};
    std::optional<Addr> target_;
    std::string target_id_;
};

/// What a snapshot says besides the rows.
struct Meta {
    uint32_t seq = 0;
    uint64_t uptime_ms = 0;
    const char* state = "scanning";  // scanning | job_scan | busy | stopped
    const char* holder = nullptr;    // lease holder while busy
    const char* reason = nullptr;    // with state=stopped: time_limit | auth | shutdown
    std::string target_id;           // configured target ("" = none)
    std::optional<Addr> target_mac;  // its app MAC
};

/// The snapshot line (§10.4.4), one compact JSON object, no newline. Names
/// are sanitised (invalid UTF-8 and NUL become U+FFFD).
std::string snapshot_json(const Meta& m, const Filters& f, const View& v);

/// `monitor` console arguments: [--any] [--min-rssi <dBm>|off] [--match <text>]
/// [--all] [--plain]. "" on success, else the reason; `--all` wins over the
/// others.
std::string parse_console_args(std::span<const std::string_view> args, Filters& f, bool& plain);

/// The console table (§10.4.6): one header, one line per row (the pinned
/// target first, marked '*'), and a footer with the filters, the hidden count
/// and `state_text` (e.g. "scanning", "radio busy: job DFU_RUNNING"). Lines end
/// with "\n"; no escape sequences (the caller adds the clear-and-home).
std::string console_table(const View& v, const Filters& f, std::string_view state_text);
/// The `--plain` form: a block starting with "--- <stamp> <state_text>, N shown,
/// M hidden" and one space-separated line per row, for logs and parsers.
std::string console_plain(const View& v, std::string_view stamp, std::string_view state_text);

}  // namespace dfu32::monitor
