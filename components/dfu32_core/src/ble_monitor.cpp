// SPDX-License-Identifier: MIT
#include "dfu32_core/ble_monitor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "dfu32_core/api_core.hpp"

namespace dfu32::monitor {
namespace {

int clamp_rssi(int v) { return std::clamp(v, -128, 127); }

int round_avg(float avg) { return static_cast<int>(std::lround(avg)); }

uint64_t age(uint64_t now_ms, uint64_t then_ms) { return now_ms > then_ms ? now_ms - then_ms : 0; }

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool contains_ci(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        size_t k = 0;
        while (k < needle.size() && lower(hay[i + k]) == lower(needle[k])) ++k;
        if (k == needle.size()) return true;
    }
    return false;
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void append_json_string(std::string& out, std::string_view s) {
    out += '"';
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || c == 0x7F) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += ch;
                }
        }
    }
    out += '"';
}

/// Safe to print on a terminal: valid UTF-8, no control characters (a name
/// is whatever an advertiser chose to send, escape sequences included).
std::string printable(std::string_view raw) {
    std::string s = api::sanitize_ssid(raw);
    for (char& c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) c = '?';
    }
    return s;
}

const char* short_dfu(const char* dfu) {
    if (dfu == nullptr) return "-";
    return std::string_view(dfu) == "app_buttonless" ? "app" : "boot";
}

std::string age_text(uint64_t ms) {
    char buf[16];
    if (ms < 10000) {
        std::snprintf(buf, sizeof(buf), "%u.%us", static_cast<unsigned>(ms / 1000),
                      static_cast<unsigned>((ms % 1000) / 100));
    } else if (ms < 120000) {
        std::snprintf(buf, sizeof(buf), "%us", static_cast<unsigned>(ms / 1000));
    } else {
        std::snprintf(buf, sizeof(buf), "%um", static_cast<unsigned>(ms / 60000));
    }
    return buf;
}

std::string bars_text(int b) {
    std::string s(4, '.');
    for (int i = 0; i < b && i < 4; ++i) s[static_cast<size_t>(i)] = '#';
    return s;
}

std::string filters_text(const Filters& f) {
    std::string s;
    auto add = [&](const std::string& part) {
        if (!s.empty()) s += ", ";
        s += part;
    };
    if (f.dfu_only) add("DFU-looking");
    if (f.min_rssi) add(">= " + std::to_string(*f.min_rssi) + " dBm");
    if (!f.match.empty()) add("match \"" + printable(f.match) + "\"");
    return s.empty() ? "none" : s;
}

}  // namespace

std::string addr_str(Addr a) {
    char buf[18];
    std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", static_cast<unsigned>((a >> 40) & 0xFF),
                  static_cast<unsigned>((a >> 32) & 0xFF), static_cast<unsigned>((a >> 24) & 0xFF),
                  static_cast<unsigned>((a >> 16) & 0xFF), static_cast<unsigned>((a >> 8) & 0xFF),
                  static_cast<unsigned>(a & 0xFF));
    return buf;
}

bool parse_addr(std::string_view text, Addr& out) {
    if (text.size() != 17) return false;
    Addr v = 0;
    for (size_t i = 0; i < 6; ++i) {
        const int hi = hex_digit(text[i * 3]);
        const int lo = hex_digit(text[i * 3 + 1]);
        if (hi < 0 || lo < 0) return false;
        if (i < 5 && text[i * 3 + 2] != ':') return false;
        v = (v << 8) | static_cast<Addr>(hi * 16 + lo);
    }
    out = v;
    return true;
}

int bars(int avg) noexcept {
    if (avg >= -60) return 4;
    if (avg >= -70) return 3;
    if (avg >= -80) return 2;
    if (avg >= -90) return 1;
    return 0;
}

const char* to_string(Via v) noexcept { return v == Via::App ? "app" : "mac_plus_one"; }

bool Filters::passes(const Row& r) const {
    if (dfu_only && r.dfu == nullptr) return false;
    if (min_rssi && r.avg < *min_rssi) return false;
    if (!match.empty() && !contains_ci(r.name, match) && !contains_ci(addr_str(r.addr), match)) return false;
    return true;
}

// ---- table ------------------------------------------------------------------------

bool Table::is_target_addr(Addr a) const noexcept { return target_ && (a == *target_ || a == plus_one(*target_)); }

Table::Entry* Table::find(Addr a) noexcept {
    for (Entry& e : slots_) {
        if (e.used && !e.pinned && e.addr == a) return &e;
    }
    return nullptr;
}

Table::Entry* Table::find_pinned() noexcept {
    for (Entry& e : slots_) {
        if (e.used && e.pinned) return &e;
    }
    return nullptr;
}

const Table::Entry* Table::find_pinned() const noexcept {
    for (const Entry& e : slots_) {
        if (e.used && e.pinned) return &e;
    }
    return nullptr;
}

size_t Table::size() const noexcept {
    return static_cast<size_t>(std::count_if(slots_.begin(), slots_.end(), [](const Entry& e) { return e.used; }));
}

std::string_view Table::name_of(Addr a) const noexcept {
    for (const NameEntry& n : names_) {
        if (n.used && n.addr == a) return std::string_view(n.name.data(), n.len);
    }
    return {};
}

void Table::remember_name(Addr a, std::string_view name, uint64_t now_ms) {
    NameEntry* slot = nullptr;
    for (NameEntry& n : names_) {
        if (n.used && n.addr == a) {
            slot = &n;
            break;
        }
    }
    if (slot == nullptr && name.empty()) return;
    if (slot == nullptr) {
        // A free slot, else the least recently heard.
        slot = &names_[0];
        for (NameEntry& n : names_) {
            if (!n.used) {
                slot = &n;
                break;
            }
            if (n.last_ms < slot->last_ms) slot = &n;
        }
        *slot = NameEntry{};
        slot->used = true;
        slot->addr = a;
    }
    slot->last_ms = now_ms;
    if (!name.empty()) {
        const size_t n = std::min(name.size(), kNameMax);
        std::copy_n(name.data(), n, slot->name.data());
        slot->len = static_cast<uint8_t>(n);
    }
}

Table::Entry* Table::take_slot(int rssi, bool force, uint64_t now_ms) {
    Entry* weakest_stale = nullptr;
    Entry* weakest = nullptr;
    for (Entry& e : slots_) {
        if (!e.used) return &e;
        if (e.pinned) continue;
        if (age(now_ms, e.last_ms) >= kStaleMs && (weakest_stale == nullptr || e.avg < weakest_stale->avg)) {
            weakest_stale = &e;
        }
        if (weakest == nullptr || e.avg < weakest->avg) weakest = &e;
    }
    if (weakest_stale != nullptr) return weakest_stale;
    if (weakest != nullptr && (force || static_cast<float>(rssi) > weakest->avg)) return weakest;
    return nullptr;
}

void Table::observe(const Sample& s, uint64_t now_ms, bool active_window) {
    remember_name(s.addr, s.name, now_ms);
    const bool tgt = is_target_addr(s.addr);
    Entry* e = tgt ? find_pinned() : find(s.addr);
    if (!s.has_rssi) {
        if (e != nullptr && e->addr == s.addr) e->dfu_service = e->dfu_service || s.dfu_service;
        return;
    }
    const int rssi = clamp_rssi(s.rssi);
    if (e == nullptr) {
        e = take_slot(rssi, tgt, now_ms);
        if (e == nullptr) return;  // full of stronger devices
        *e = Entry{};
        e->used = true;
        e->pinned = tgt;
        e->avg = static_cast<float>(rssi);
        e->min = e->max = static_cast<int8_t>(rssi);
        e->awaiting_name = !active_window;
    } else {
        const double dt = now_ms > e->last_ms ? static_cast<double>(now_ms - e->last_ms) : 0.0;
        const double alpha = 1.0 - std::exp(-dt / kTauMs);
        e->avg += static_cast<float>(alpha * (static_cast<double>(rssi) - static_cast<double>(e->avg)));
        e->min = static_cast<int8_t>(std::min<int>(e->min, rssi));
        e->max = static_cast<int8_t>(std::max<int>(e->max, rssi));
        if (e->addr != s.addr) e->dfu_service = false;  // the target switched app <-> bootloader
    }
    e->addr = s.addr;
    e->addr_type = s.addr_type;
    e->rssi = static_cast<int8_t>(rssi);
    e->connectable = s.connectable;
    e->dfu_service = e->dfu_service || s.dfu_service;
    e->via = (tgt && s.addr != *target_) ? Via::MacPlusOne : Via::App;
    ++e->adverts;
    e->last_ms = now_ms;
    if (!name_of(s.addr).empty()) e->awaiting_name = false;
}

void Table::set_target(std::optional<Addr> app, std::string id) {
    if (Entry* p = find_pinned()) p->pinned = false;  // stays as an ordinary row
    target_ = app;
    target_id_ = app ? std::move(id) : std::string();
    if (!app) return;
    Entry* a = find(*app);
    Entry* b = find(plus_one(*app));
    if (a != nullptr && b != nullptr) {
        // Both addresses were heard: one row, based on the one heard last.
        Entry* base = a->last_ms >= b->last_ms ? a : b;
        Entry* other = base == a ? b : a;
        base->min = std::min(base->min, other->min);
        base->max = std::max(base->max, other->max);
        base->adverts += other->adverts;
        base->awaiting_name = base->awaiting_name && other->awaiting_name;
        *other = Entry{};
        a = base;
    } else if (a == nullptr) {
        a = b;
    }
    if (a == nullptr) return;
    a->pinned = true;
    a->via = a->addr == *app ? Via::App : Via::MacPlusOne;
}

void Table::expire(uint64_t now_ms) {
    for (Entry& e : slots_) {
        if (e.used && !e.pinned && age(now_ms, e.last_ms) >= kDropMs) e = Entry{};
    }
}

void Table::clear() { slots_.fill(Entry{}); }

void Table::active_window_done() noexcept {
    for (Entry& e : slots_) e.awaiting_name = false;
}

bool Table::wants_name_window(uint64_t now_ms) const {
    for (const Entry& e : slots_) {
        if (e.used && e.awaiting_name && age(now_ms, e.last_ms) < kStaleMs && name_of(e.addr).empty()) return true;
    }
    return false;
}

Row Table::to_row(const Entry& e, uint64_t now_ms) const {
    Row r;
    r.addr = e.addr;
    r.addr_type = e.addr_type;
    std::string_view name = name_of(e.addr);
    if (name.empty() && e.pinned && target_) {
        // The other address of the same device (e.g. the app's name while the
        // bootloader, which may advertise none, is the one heard).
        name = name_of(e.addr == *target_ ? plus_one(*target_) : *target_);
    }
    r.name = std::string(name);
    r.rssi = e.rssi;
    r.avg = round_avg(e.avg);
    r.min = e.min;
    r.max = e.max;
    r.bars = bars(r.avg);
    r.age_ms = age(now_ms, e.last_ms);
    r.adverts = e.adverts;
    r.stale = r.age_ms >= kStaleMs;
    r.connectable = e.connectable;
    r.dfu = api::classify_dfu(r.name, e.dfu_service);
    r.pinned = e.pinned;
    r.via = e.via;
    return r;
}

View Table::view(const Filters& f, uint64_t now_ms) const {
    View v;
    for (const Entry& e : slots_) {
        if (!e.used) continue;
        Row r = to_row(e, now_ms);
        if (r.pinned || f.passes(r)) {
            v.rows.push_back(std::move(r));
        } else {
            ++v.hidden;
        }
    }
    // Insertion sort: at most 64 rows, and much smaller code than std::sort.
    auto before = [](const Row& x, const Row& y) {
        if (x.pinned != y.pinned) return x.pinned;
        if (x.avg != y.avg) return x.avg > y.avg;
        return x.addr < y.addr;
    };
    for (size_t i = 1; i < v.rows.size(); ++i) {
        for (size_t j = i; j > 0 && before(v.rows[j], v.rows[j - 1]); --j) std::swap(v.rows[j], v.rows[j - 1]);
    }
    return v;
}

std::optional<Row> Table::pinned(uint64_t now_ms) const {
    const Entry* e = find_pinned();
    if (e == nullptr) return std::nullopt;
    return to_row(*e, now_ms);
}

// ---- outputs ------------------------------------------------------------------------

namespace {

// Small appenders rather than std::to_string and concatenation in line: this
// file runs on 4 MB boards whose app slot is nearly full (SPEC.md §12.1).
void put_key(std::string& o, const char* key) {
    if (o.back() != '{') o += ',';
    o += '"';
    o += key;
    o += "\":";
}

void put_int(std::string& o, const char* key, long long v) {
    put_key(o, key);
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%lld", v);
    o += buf;
}

void put_str(std::string& o, const char* key, std::string_view v) {
    put_key(o, key);
    append_json_string(o, v);
}

/// A string, or null for nullptr.
void put_opt(std::string& o, const char* key, const char* v) {
    put_key(o, key);
    if (v != nullptr) {
        append_json_string(o, v);
    } else {
        o += "null";
    }
}

void put_bool(std::string& o, const char* key, bool v) {
    put_key(o, key);
    o += v ? "true" : "false";
}

}  // namespace

std::string snapshot_json(const Meta& m, const Filters& f, const View& v) {
    const std::string target_id = api::sanitize_ssid(m.target_id);
    std::string o = "{";
    o.reserve(256 + v.rows.size() * 200);
    put_int(o, "seq", m.seq);
    put_int(o, "uptime_ms", static_cast<long long>(m.uptime_ms));
    put_opt(o, "state", m.state != nullptr ? m.state : "scanning");
    put_opt(o, "holder", m.holder);
    put_opt(o, "reason", m.reason);
    put_key(o, "target");
    if (m.target_mac) {
        o += '{';
        put_str(o, "id", target_id);
        put_str(o, "mac", addr_str(*m.target_mac));
        o += '}';
    } else {
        o += "null";
    }
    put_key(o, "filters");
    o += '{';
    put_bool(o, "dfu_only", f.dfu_only);
    if (f.min_rssi) {
        put_int(o, "min_rssi", *f.min_rssi);
    } else {
        put_opt(o, "min_rssi", nullptr);
    }
    if (f.match.empty()) {
        put_opt(o, "match", nullptr);
    } else {
        put_str(o, "match", api::sanitize_ssid(f.match));
    }
    o += '}';
    put_int(o, "hidden", v.hidden);
    put_key(o, "devices");
    o += '[';
    for (const Row& r : v.rows) {
        if (o.back() != '[') o += ',';
        o += '{';
        put_str(o, "addr", addr_str(r.addr));
        put_opt(o, "addr_type", r.addr_type != 0 ? "random" : "public");
        put_str(o, "name", api::sanitize_ssid(r.name));
        put_int(o, "rssi", r.rssi);
        put_int(o, "avg", r.avg);
        put_int(o, "min", r.min);
        put_int(o, "max", r.max);
        put_int(o, "bars", r.bars);
        put_int(o, "age_ms", static_cast<long long>(r.age_ms));
        put_int(o, "adverts", r.adverts);
        put_bool(o, "stale", r.stale);
        put_bool(o, "connectable", r.connectable);
        put_opt(o, "dfu", r.dfu);
        put_key(o, "target");
        if (r.pinned) {
            o += '{';
            put_str(o, "id", target_id);
            put_opt(o, "via", to_string(r.via));
            o += '}';
        } else {
            o += "null";
        }
        o += '}';
    }
    o += "]}";
    return o;
}

std::string parse_console_args(std::span<const std::string_view> args, Filters& f, bool& plain) {
    Filters out;
    bool all = false;
    bool pl = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--any") {
            out.dfu_only = false;
        } else if (a == "--all") {
            all = true;
        } else if (a == "--plain") {
            pl = true;
        } else if (a == "--min-rssi" || a == "--match") {
            if (i + 1 >= args.size()) return std::string(a) + " needs a value";
            const std::string_view val = args[++i];
            if (a == "--match") {
                if (val.empty()) return "--match needs some text";
                out.match = std::string(val);
                continue;
            }
            if (val == "off") {
                out.min_rssi.reset();
                continue;
            }
            const std::string s(val);
            char* end = nullptr;
            const long n = std::strtol(s.c_str(), &end, 10);
            if (s.empty() || end == nullptr || *end != '\0' || n < kMinRssiFloor || n > kMinRssiCeil) {
                return "--min-rssi takes dBm from -127 to 0, or off";
            }
            out.min_rssi = static_cast<int>(n);
        } else {
            return "unknown option " + std::string(a);
        }
    }
    f = all ? Filters::all() : out;
    plain = pl;
    return {};
}

std::string console_table(const View& v, const Filters& f, std::string_view state_text) {
    std::string o = "  BARS   AVG  RSSI  MIN/MAX    SEEN  TYPE    DFU   ADDRESS            NAME\n";
    char buf[160];
    for (const Row& r : v.rows) {
        std::snprintf(buf, sizeof(buf), "%c %s  %4d  %4d  %4d/%-4d %5s  %-6s  %-4s  %s  ", r.pinned ? '*' : ' ',
                      bars_text(r.bars).c_str(), r.avg, r.rssi, r.min, r.max, age_text(r.age_ms).c_str(),
                      r.addr_type != 0 ? "random" : "public", short_dfu(r.dfu), addr_str(r.addr).c_str());
        o += buf;
        o += r.name.empty() ? std::string("-") : printable(r.name);
        if (r.pinned) {
            o += "  [target";
            if (r.via == Via::MacPlusOne) o += ", MAC+1";
            o += "]";
        }
        if (r.stale) o += "  (stale)";
        o += "\n";
    }
    if (v.rows.empty()) o += "  (nothing heard yet)\n";
    o += "filters: " + filters_text(f);
    if (v.hidden > 0) o += " | " + std::to_string(v.hidden) + " hidden (--all shows everything)";
    o += " | ";
    o += std::string(state_text);
    o += "\n";
    return o;
}

std::string console_plain(const View& v, std::string_view stamp, std::string_view state_text) {
    std::string o = "--- " + std::string(stamp) + " " + std::string(state_text) + ", " +
                    std::to_string(v.rows.size()) + " shown, " + std::to_string(v.hidden) + " hidden\n";
    char buf[200];
    for (const Row& r : v.rows) {
        std::snprintf(buf, sizeof(buf),
                      "%c %s %s avg=%d rssi=%d min=%d max=%d bars=%d age_ms=%llu adverts=%u dfu=%s stale=%d", r.pinned ? '*' : '-',
                      addr_str(r.addr).c_str(), r.addr_type != 0 ? "random" : "public", r.avg, r.rssi, r.min, r.max,
                      r.bars, static_cast<unsigned long long>(r.age_ms), static_cast<unsigned>(r.adverts),
                      r.dfu != nullptr ? r.dfu : "-", r.stale ? 1 : 0);
        o += buf;
        if (r.pinned) o += std::string(" via=") + to_string(r.via);
        o += " name=";
        append_json_string(o, printable(r.name));
        o += "\n";
    }
    return o;
}

}  // namespace dfu32::monitor
