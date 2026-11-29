// SPDX-License-Identifier: MIT
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include "dfu32_core/ble_monitor.hpp"
#include "dfu32_core/json.hpp"

using namespace dfu32::monitor;

namespace {

constexpr Addr kApp = 0xC24E119A037F;    // C2:4E:11:9A:03:7F
constexpr Addr kOther = 0xD1000000AA01;

Sample adv(Addr a, int rssi, std::string_view name = "", bool dfu_service = false) {
    Sample s;
    s.addr = a;
    s.rssi = rssi;
    s.name = name;
    s.dfu_service = dfu_service;
    s.connectable = true;
    return s;
}

Sample name_only(Addr a, std::string_view name) {
    Sample s = adv(a, 0, name);
    s.has_rssi = false;
    return s;
}

const Row* find_row(const View& v, Addr a) {
    for (const Row& r : v.rows) {
        if (r.addr == a) return &r;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("Monitor: addresses and MAC+1", "[ble_monitor]") {
    CHECK(addr_str(kApp) == "C2:4E:11:9A:03:7F");
    Addr a = 0;
    REQUIRE(parse_addr("c2:4e:11:9a:03:7f", a));
    CHECK(a == kApp);
    CHECK_FALSE(parse_addr("C2:4E:11:9A:03", a));
    CHECK_FALSE(parse_addr("C2-4E-11-9A-03-7F", a));
    CHECK_FALSE(parse_addr("G2:4E:11:9A:03:7F", a));
    CHECK(addr_str(plus_one(kApp)) == "C2:4E:11:9A:03:80");
    CHECK(addr_str(plus_one(0xF41C36A733FF)) == "F4:1C:36:A7:33:00");  // wraps, no carry
}

TEST_CASE("Monitor: bars thresholds", "[ble_monitor]") {
    CHECK(bars(-40) == 4);
    CHECK(bars(-60) == 4);
    CHECK(bars(-61) == 3);
    CHECK(bars(-70) == 3);
    CHECK(bars(-71) == 2);
    CHECK(bars(-80) == 2);
    CHECK(bars(-90) == 1);
    CHECK(bars(-91) == 0);
}

TEST_CASE("Monitor: latest, smoothed, min/max and advert count", "[ble_monitor]") {
    Table t;
    t.observe(adv(kOther, -70, "Foo_OTA"), 1000);
    auto v = t.view(Filters::all(), 1000);
    REQUIRE(v.rows.size() == 1);
    CHECK(v.rows[0].avg == -70);  // the first sample seeds the average
    CHECK(v.rows[0].rssi == -70);
    CHECK(v.rows[0].adverts == 1);

    // 5 s later (one time constant) a -50 sample moves the average 63 % of the way.
    t.observe(adv(kOther, -50), 6000);
    v = t.view(Filters::all(), 6000);
    const double expect = -70 + (1 - std::exp(-1.0)) * 20;  // -57.36
    CHECK(v.rows[0].avg == static_cast<int>(std::lround(expect)));
    CHECK(v.rows[0].rssi == -50);
    CHECK(v.rows[0].min == -70);
    CHECK(v.rows[0].max == -50);
    CHECK(v.rows[0].adverts == 2);
    CHECK(v.rows[0].name == "Foo_OTA");  // the name stays from the cache

    // A burst at the same instant doesn't move the average (time-weighted).
    t.observe(adv(kOther, -100), 6000);
    v = t.view(Filters::all(), 6000);
    CHECK(v.rows[0].avg == static_cast<int>(std::lround(expect)));
    CHECK(v.rows[0].min == -100);
}

TEST_CASE("Monitor: irregular advert rates don't skew the average", "[ble_monitor]") {
    // Many quick samples and one slow sample over the same span end up close.
    Table fast;
    Table slow;
    fast.observe(adv(kOther, -80), 0);
    slow.observe(adv(kOther, -80), 0);
    for (uint64_t ms = 100; ms <= 2000; ms += 100) fast.observe(adv(kOther, -60), ms);
    slow.observe(adv(kOther, -60), 2000);
    const int a = fast.view(Filters::all(), 2000).rows[0].avg;
    const int b = slow.view(Filters::all(), 2000).rows[0].avg;
    CHECK(std::abs(a - b) <= 1);
}

TEST_CASE("Monitor: stale at 10 s, dropped at 30 s", "[ble_monitor]") {
    Table t;
    t.observe(adv(kOther, -60, "X_OTA"), 0);
    CHECK_FALSE(t.view(Filters::all(), 9999).rows[0].stale);
    CHECK(t.view(Filters::all(), 10000).rows[0].stale);
    CHECK(t.view(Filters::all(), 10000).rows[0].age_ms == 10000);
    t.expire(29999);
    CHECK(t.size() == 1);
    t.expire(30000);
    CHECK(t.size() == 0);
    // The name cache outlives the row: it shows at once when the device returns.
    t.observe(adv(kOther, -60), 40000);
    CHECK(t.view(Filters::all(), 40000).rows[0].name == "X_OTA");
}

TEST_CASE("Monitor: eviction when full", "[ble_monitor]") {
    Table t;
    for (Addr i = 0; i < kSlots; ++i) t.observe(adv(0x100 + i, -50 - static_cast<int>(i % 40)), 1000);
    REQUIRE(t.size() == kSlots);

    SECTION("a weaker newcomer is ignored") {
        t.observe(adv(0xBEEF, -95), 1000);
        CHECK(t.size() == kSlots);
        CHECK(find_row(t.view(Filters::all(), 1000), 0xBEEF) == nullptr);
    }
    SECTION("a stronger newcomer replaces the weakest") {
        t.observe(adv(0xBEEF, -40), 1000);
        const View v = t.view(Filters::all(), 1000);
        CHECK(v.rows.size() == kSlots);
        CHECK(find_row(v, 0xBEEF) != nullptr);
        CHECK(find_row(v, 0x100 + 39) == nullptr);  // -89: the first of the weakest
    }
    SECTION("a stale row goes first, even if stronger") {
        // Everyone but 0x100 (-50, the strongest) is heard again later.
        for (Addr i = 1; i < kSlots; ++i) t.observe(adv(0x100 + i, -50 - static_cast<int>(i % 40)), 12000);
        t.observe(adv(0xBEEF, -95), 12000);
        const View v = t.view(Filters::all(), 12000);
        CHECK(find_row(v, 0xBEEF) != nullptr);
        CHECK(find_row(v, 0x100) == nullptr);
    }
    SECTION("the target is always accepted and never evicted") {
        t.set_target(kApp, "attic");
        t.observe(adv(kApp, -99), 1000);
        CHECK(t.pinned(1000).has_value());
        for (Addr i = 0; i < 200; ++i) t.observe(adv(0x9000 + i, -30), 50000);
        CHECK(t.pinned(50000).has_value());
        t.expire(100000);
        CHECK(t.pinned(100000).has_value());  // and not dropped either
    }
}

TEST_CASE("Monitor: the target is one row fed by its app MAC and MAC+1", "[ble_monitor]") {
    Table t;
    t.set_target(kApp, "attic");
    t.observe(adv(kApp, -60, "RAK_OTA"), 1000);
    t.observe(adv(kOther, -40, "Other_OTA"), 1000);
    auto v = t.view(Filters::all(), 1000);
    REQUIRE(v.rows.size() == 2);
    CHECK(v.rows[0].pinned);  // first, though weaker
    CHECK(v.rows[0].via == Via::App);
    CHECK(v.rows[0].dfu != nullptr);

    // The buttonless jump: the bootloader at MAC+1, with no name of its own.
    t.observe(adv(plus_one(kApp), -64, "", true), 3000);
    v = t.view(Filters::all(), 3000);
    REQUIRE(v.rows.size() == 2);
    const Row& p = v.rows[0];
    CHECK(p.pinned);
    CHECK(p.addr == plus_one(kApp));
    CHECK(p.via == Via::MacPlusOne);
    CHECK(p.adverts == 2);  // history carried across the switch
    CHECK(p.min == -64);
    CHECK(p.max == -60);
    CHECK(p.name == "RAK_OTA");  // borrowed from the app address
    CHECK(std::string_view(p.dfu) == "app_buttonless");
}

TEST_CASE("Monitor: re-pinning merges existing rows and frees the old target", "[ble_monitor]") {
    Table t;
    t.observe(adv(kApp, -70, "RAK_OTA"), 1000);
    t.observe(adv(plus_one(kApp), -50, "AdaDFU"), 2000);
    REQUIRE(t.size() == 2);

    t.set_target(kApp, "attic");
    CHECK(t.size() == 1);
    auto p = t.pinned(2000);
    REQUIRE(p);
    CHECK(p->addr == plus_one(kApp));  // the one heard last
    CHECK(p->via == Via::MacPlusOne);
    CHECK(p->adverts == 2);
    CHECK(p->min == -70);
    CHECK(p->max == -50);

    // A new target: the old pinned row becomes an ordinary one.
    t.set_target(kOther, "garage");
    CHECK_FALSE(t.pinned(2000).has_value());
    const View v = t.view(Filters::all(), 2000);
    REQUIRE(v.rows.size() == 1);
    CHECK_FALSE(v.rows[0].pinned);
    CHECK(v.rows[0].addr == plus_one(kApp));

    t.set_target(std::nullopt, "ignored");
    CHECK(t.target_id().empty());
    CHECK_FALSE(t.target().has_value());
}

TEST_CASE("Monitor: filters, order and the hidden count", "[ble_monitor]") {
    Table t;
    t.set_target(kApp, "attic");
    t.observe(adv(kApp, -95, "RAK_OTA"), 0);         // pinned: shown whatever the filters
    t.observe(adv(0x01, -50, "Phone"), 0);           // not DFU-looking
    t.observe(adv(0x02, -60, "AdaDFU"), 0);          // DFU by name
    t.observe(adv(0x03, -70, "", true), 0);          // DFU by service
    t.observe(adv(0x04, -92, "Weak_ota"), 0);        // DFU, but below -90
    t.observe(adv(0x05, -55, "dfutarg"), 0);         // Nordic's default, any case

    View v = t.view(Filters{}, 0);
    REQUIRE(v.rows.size() == 4);
    CHECK(v.rows[0].addr == kApp);
    CHECK(v.rows[1].addr == 0x05);  // then strongest first
    CHECK(v.rows[2].addr == 0x02);
    CHECK(v.rows[3].addr == 0x03);
    CHECK(v.hidden == 2);

    Filters f;
    f.min_rssi.reset();
    CHECK(t.view(f, 0).rows.size() == 5);

    f = Filters{};
    f.dfu_only = false;
    CHECK(t.view(f, 0).rows.size() == 5);  // Phone in, Weak_ota still out

    f = Filters::all();
    f.match = "ada";
    v = t.view(f, 0);
    REQUIRE(v.rows.size() == 2);  // pinned + AdaDFU
    CHECK(v.rows[1].addr == 0x02);

    f.match = "00:00:00:00:00:0";  // address substring
    CHECK(t.view(f, 0).rows.size() == 6);

    CHECK(t.view(Filters::all(), 0).rows.size() == 6);
    CHECK(t.view(Filters::all(), 0).hidden == 0);
}

TEST_CASE("Monitor: name cache and name-only updates", "[ble_monitor]") {
    Table t;
    t.observe(adv(kOther, -60), 0);
    CHECK(t.view(Filters::all(), 0).rows[0].name.empty());
    // A scan response reports the name; no RSSI sample is added.
    t.observe(name_only(kOther, "Late_OTA"), 10);
    auto v = t.view(Filters::all(), 10);
    CHECK(v.rows[0].name == "Late_OTA");
    CHECK(v.rows[0].adverts == 1);
    // A name-only update doesn't create a row.
    t.observe(name_only(0x77, "Ghost"), 10);
    CHECK(t.size() == 1);
    CHECK(t.name_of(0x77) == "Ghost");

    // Names are capped at 31 bytes.
    const std::string longname(40, 'n');
    t.observe(adv(0x78, -60, longname), 20);
    CHECK(t.name_of(0x78).size() == kNameMax);

    // 128 entries, least recently heard evicted first.
    Table c;
    c.observe(adv(0x1, -60, "keep"), 0);
    c.observe(adv(0x2, -60, "drop"), 1);
    for (Addr i = 0; i < kNameSlots - 2; ++i) c.observe(adv(0x1000 + i, -60, "n"), 2 + i);
    c.observe(adv(0x1, -60), 500);  // heard again (no name): still recent
    c.observe(adv(0x5000, -60, "new"), 600);
    CHECK(c.name_of(0x1) == "keep");
    CHECK(c.name_of(0x2).empty());
    CHECK(c.name_of(0x5000) == "new");

    // clear() empties the table but keeps names.
    c.clear();
    CHECK(c.size() == 0);
    CHECK(c.name_of(0x1) == "keep");
}

TEST_CASE("Monitor: nameless rows ask for an active window once", "[ble_monitor]") {
    Table t;
    t.observe(adv(0x1, -60, "Named"), 0);
    CHECK_FALSE(t.wants_name_window(0));
    t.observe(adv(0x2, -60), 0);  // passive, no name
    CHECK(t.wants_name_window(0));
    t.active_window_done();
    CHECK_FALSE(t.wants_name_window(0));  // had its chance

    t.observe(adv(0x3, -60), 100, /*active_window=*/true);  // first heard in an active window
    CHECK_FALSE(t.wants_name_window(100));

    t.observe(adv(0x4, -60), 200);
    CHECK(t.wants_name_window(200));
    CHECK_FALSE(t.wants_name_window(200 + kStaleMs));  // stale ones don't count
    t.observe(name_only(0x4, "Got_it"), 300);
    CHECK_FALSE(t.wants_name_window(300));
}

TEST_CASE("Monitor: snapshot line", "[ble_monitor]") {
    Table t;
    t.set_target(kApp, "attic");
    t.observe(adv(kApp, -61, "RAK4631_OTA"), 1000);
    t.observe(adv(kOther, -50, std::string_view("Bad\xff\"name\x01", 10)), 1000);
    Meta m;
    m.seq = 42;
    m.uptime_ms = 8123456;
    m.target_id = "attic";
    m.target_mac = kApp;
    const Filters f = Filters::all();
    const std::string line = snapshot_json(m, f, t.view(f, 1420));
    CHECK(line.find('\n') == std::string::npos);

    dfu32::json::Doc d;
    REQUIRE(d.parse(line));
    const auto r = d.root();
    int64_t n = 0;
    REQUIRE(r.get("seq").integer(n));
    CHECK(n == 42);
    REQUIRE(r.get("uptime_ms").integer(n));
    CHECK(n == 8123456);
    CHECK(r.get("state").str() == "scanning");
    CHECK(r.get("holder").is_null());
    CHECK(r.get("reason").is_null());
    CHECK(r.get("target").get("id").str() == "attic");
    CHECK(r.get("target").get("mac").str() == "C2:4E:11:9A:03:7F");
    CHECK(r.get("filters").get("dfu_only").boolean(true) == false);
    CHECK(r.get("filters").get("min_rssi").is_null());
    CHECK(r.get("filters").get("match").is_null());
    REQUIRE(r.get("hidden").integer(n));
    CHECK(n == 0);

    const auto devs = r.get("devices").items();
    REQUIRE(devs.size() == 2);
    const auto& p = devs[0];
    CHECK(p.get("addr").str() == "C2:4E:11:9A:03:7F");
    CHECK(p.get("addr_type").str() == "random");
    CHECK(p.get("name").str() == "RAK4631_OTA");
    REQUIRE(p.get("rssi").integer(n));
    CHECK(n == -61);
    REQUIRE(p.get("avg").integer(n));
    CHECK(n == -61);
    REQUIRE(p.get("bars").integer(n));
    CHECK(n == 3);
    REQUIRE(p.get("age_ms").integer(n));
    CHECK(n == 420);
    REQUIRE(p.get("adverts").integer(n));
    CHECK(n == 1);
    CHECK(p.get("stale").is_bool());
    CHECK(p.get("connectable").boolean());
    CHECK(p.get("dfu").str() == "app_buttonless");
    CHECK(p.get("target").get("id").str() == "attic");
    CHECK(p.get("target").get("via").str() == "app");

    const auto& o = devs[1];
    CHECK(o.get("name").str() == "Bad\xEF\xBF\xBD\"name\x01");  // invalid byte replaced, rest escaped
    CHECK(o.get("dfu").is_null());
    CHECK(o.get("target").is_null());

    // Busy, with the default filters and no target.
    Meta b;
    b.state = "busy";
    b.holder = "job";
    Filters def;
    def.match = "rak";
    Table empty;
    REQUIRE(d.parse(snapshot_json(b, def, empty.view(def, 0))));
    CHECK(d.root().get("state").str() == "busy");
    CHECK(d.root().get("holder").str() == "job");
    CHECK(d.root().get("target").is_null());
    REQUIRE(d.root().get("filters").get("min_rssi").integer(n));
    CHECK(n == -90);
    CHECK(d.root().get("filters").get("match").str() == "rak");
    CHECK(d.root().get("devices").size() == 0);
}

TEST_CASE("Monitor: console arguments", "[ble_monitor]") {
    auto parse = [](std::vector<std::string_view> a, Filters& f, bool& plain) {
        return parse_console_args(std::span<const std::string_view>(a.data(), a.size()), f, plain);
    };
    Filters f;
    bool plain = true;
    REQUIRE(parse({}, f, plain).empty());
    CHECK(f.dfu_only);
    CHECK(f.min_rssi == kDefaultMinRssi);
    CHECK_FALSE(plain);

    REQUIRE(parse({"--any", "--min-rssi", "-75", "--match", "rak", "--plain"}, f, plain).empty());
    CHECK_FALSE(f.dfu_only);
    CHECK(f.min_rssi == -75);
    CHECK(f.match == "rak");
    CHECK(plain);

    REQUIRE(parse({"--min-rssi", "off"}, f, plain).empty());
    CHECK_FALSE(f.min_rssi.has_value());

    REQUIRE(parse({"--match", "x", "--all"}, f, plain).empty());
    CHECK_FALSE(f.dfu_only);
    CHECK_FALSE(f.min_rssi.has_value());
    CHECK(f.match.empty());

    const Filters before = f;
    CHECK_FALSE(parse({"--min-rssi"}, f, plain).empty());
    CHECK_FALSE(parse({"--min-rssi", "5"}, f, plain).empty());
    CHECK_FALSE(parse({"--min-rssi", "-128"}, f, plain).empty());
    CHECK_FALSE(parse({"--min-rssi", "-7x"}, f, plain).empty());
    CHECK_FALSE(parse({"--match", ""}, f, plain).empty());
    CHECK_FALSE(parse({"--bogus"}, f, plain).empty());
    CHECK(f.match == before.match);  // untouched on error
}

TEST_CASE("Monitor: console table and plain output", "[ble_monitor]") {
    Table t;
    t.set_target(kApp, "attic");
    t.observe(adv(plus_one(kApp), -63, "AdaDFU"), 1000);
    t.observe(adv(kOther, -80, "Evil\x1b[2J_OTA"), 1000);
    t.observe(adv(0x01, -50, "Phone"), 1000);
    const View v = t.view(Filters{}, 1400);

    const std::string tab = console_table(v, Filters{}, "scanning");
    CHECK(tab.find("BARS") != std::string::npos);
    CHECK(tab.find("* ###.   -63   -63   -63/-63   0.4s  random  boot  C2:4E:11:9A:03:80  AdaDFU  [target, MAC+1]") !=
          std::string::npos);
    CHECK(tab.find('\x1b') == std::string::npos);  // control characters from names are neutralised
    CHECK(tab.find("Evil?[2J_OTA") != std::string::npos);
    CHECK(tab.find("filters: DFU-looking, >= -90 dBm | 1 hidden (--all shows everything) | scanning") !=
          std::string::npos);

    Table empty;
    const std::string none = console_table(empty.view(Filters::all(), 0), Filters::all(), "radio busy: job DFU_RUNNING");
    CHECK(none.find("(nothing heard yet)") != std::string::npos);
    CHECK(none.find("filters: none | radio busy: job DFU_RUNNING") != std::string::npos);

    const std::string plain = console_plain(v, "12:00:01", "scanning");
    CHECK(plain.rfind("--- 12:00:01 scanning, 2 shown, 1 hidden\n", 0) == 0);
    CHECK(plain.find("* C2:4E:11:9A:03:80 random avg=-63 rssi=-63 min=-63 max=-63 bars=3 age_ms=400 adverts=1 "
                     "dfu=bootloader stale=0 via=mac_plus_one name=\"AdaDFU\"\n") != std::string::npos);
    CHECK(plain.find("name=\"Evil?[2J_OTA\"") != std::string::npos);
}
