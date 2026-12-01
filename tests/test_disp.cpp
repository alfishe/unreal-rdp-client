// SPDX-License-Identifier: GPL-3.0-or-later
#include "check.h"
#include "proto/disp.h"

using namespace urdpc;

// capabilities (2.2.2.1): 16 monitors, factors 8192 x 8192
static void test_caps_spec_example()
{
    const auto c = parse_disp_caps(test::from_hex("05000000 14000000 10000000 00200000 00200000"));
    CHECK(c && c->max_monitors == 16 && c->max_area_factor_a == 8192 && c->max_area_factor_b == 8192);
}

static void test_caps_malformed()
{
    // wrong type, short length, length beyond the data, truncated body
    CHECK(!parse_disp_caps(test::from_hex("02000000 14000000 10000000 00200000 00200000")));
    CHECK(!parse_disp_caps(test::from_hex("05000000 13000000 10000000 00200000 00200000")));
    CHECK(!parse_disp_caps(test::from_hex("05000000 15000000 10000000 00200000 00200000")));
    CHECK(!parse_disp_caps(test::from_hex("05000000 14000000 10000000 00200000 002000")));
    CHECK(!parse_disp_caps(test::from_hex("05000000 1400")));
    CHECK(!parse_disp_caps({}));
    // a longer message from a later version: the known fields are read
    const auto c = parse_disp_caps(test::from_hex("05000000 18000000 01000000 02000000 03000000 ffffffff"));
    CHECK(c && c->max_monitors == 1 && c->max_area_factor_a == 2 && c->max_area_factor_b == 3);
}

// monitor layout (2.2.2.2): two monitors side by side
static void test_layout_spec_example()
{
    DispMonitor a;
    a.flags = kDispMonitorPrimary;
    a.width = 1920;
    a.height = 1080;
    a.physical_width = 520;
    a.physical_height = 290;
    a.desktop_scale = 100;
    a.device_scale = 100;
    DispMonitor b = a;
    b.flags = 0;
    b.left = 1920;
    b.orientation = 90;
    b.desktop_scale = 150;
    b.device_scale = 140;
    CHECK_BYTES(disp_monitor_layout_pdu({a, b}),
                test::from_hex("02000000 60000000 28000000 02000000"
                               "01000000 00000000 00000000 80070000 38040000 08020000 22010000 00000000 64000000 64000000"
                               "00000000 80070000 00000000 80070000 38040000 08020000 22010000 5a000000 96000000 8c000000"));
    // negative origin: two's complement
    DispMonitor c = a;
    c.left = -1280;
    c.top = -2;
    const Bytes p = disp_monitor_layout_pdu({c});
    CHECK_BYTES(Bytes(p.begin() + 20, p.begin() + 28), test::from_hex("00fbffff feffffff"));
    CHECK_BYTES(disp_monitor_layout_pdu({}), test::from_hex("02000000 10000000 28000000 00000000"));
}

static void test_normalize()
{
    DispMonitor m;
    m.width = 1001;
    m.height = 700;
    m.physical_width = 300;
    m.physical_height = 200;
    m.orientation = 270;
    m.desktop_scale = 125;
    m.device_scale = 100;
    DispMonitor n = disp_normalize(m);
    CHECK(n.width == 1000 && n.height == 700 && n.physical_width == 300 && n.physical_height == 200);
    CHECK(n.orientation == 270 && n.desktop_scale == 125 && n.device_scale == 100);
    // size limits, both ends, odd values
    m.width = 199;
    m.height = 199;
    n = disp_normalize(m);
    CHECK(n.width == 200 && n.height == 200);
    m.width = 8193;
    m.height = 8193;
    n = disp_normalize(m);
    CHECK(n.width == 8192 && n.height == 8192);
    m.width = 201;
    m.height = 201;
    n = disp_normalize(m);
    CHECK(n.width == 200 && n.height == 201);
    m.width = 0;
    m.height = 0;
    n = disp_normalize(m);
    CHECK(n.width == 200 && n.height == 200);
    // physical size: 10..10000 mm, both or none
    for (auto [pw, ph, ok] : std::initializer_list<std::tuple<uint32_t, uint32_t, bool>>{
             {10, 10, true}, {10000, 10000, true}, {9, 100, false}, {100, 9, false},
             {10001, 100, false}, {100, 10001, false}, {0, 0, false}}) {
        m.physical_width = pw;
        m.physical_height = ph;
        n = disp_normalize(m);
        CHECK(ok ? n.physical_width == pw && n.physical_height == ph : n.physical_width == 0 && n.physical_height == 0);
    }
    // orientation
    for (uint32_t o : {0u, 90u, 180u, 270u}) {
        m.orientation = o;
        CHECK_EQ(disp_normalize(m).orientation, o);
    }
    for (uint32_t o : {1u, 45u, 89u, 91u, 360u}) {
        m.orientation = o;
        CHECK_EQ(disp_normalize(m).orientation, 0u);
    }
    // desktop scale 100..500
    for (auto [in, out] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
             {0, 100}, {99, 100}, {100, 100}, {101, 101}, {499, 499}, {500, 500}, {501, 500}}) {
        m.desktop_scale = in;
        CHECK_EQ(disp_normalize(m).desktop_scale, out);
    }
    // device scale: nearest of 100, 140, 180
    for (auto [in, out] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
             {0, 100}, {100, 100}, {119, 100}, {120, 140}, {140, 140}, {159, 140}, {160, 180}, {180, 180},
             {400, 180}}) {
        m.device_scale = in;
        CHECK_EQ(disp_normalize(m).device_scale, out);
    }
    // the rest stays
    m.flags = 7;
    m.left = -5;
    m.top = 9;
    n = disp_normalize(m);
    CHECK(n.flags == 7 && n.left == -5 && n.top == 9);
}

static void test_layout_fits()
{
    DispCaps c;
    c.max_monitors = 2;
    c.max_area_factor_a = 1000;
    c.max_area_factor_b = 500;  // 2 * 500000 pixels in total
    DispMonitor m;
    m.width = 1000;
    m.height = 500;
    CHECK(disp_layout_fits(c, {m}));
    CHECK(disp_layout_fits(c, {m, m}));
    CHECK(!disp_layout_fits(c, {m, m, m}));  // too many monitors
    CHECK(!disp_layout_fits(c, {}));
    DispMonitor big = m;
    big.height = 1000;  // all the area in one monitor
    CHECK(disp_layout_fits(c, {big}));
    big.height = 1001;
    CHECK(!disp_layout_fits(c, {big}));
    CHECK(!disp_layout_fits(c, {big, m}));
    // no overflow with the largest values
    c.max_monitors = 0xFFFFFFFF;
    c.max_area_factor_a = 0xFFFFFFFF;
    c.max_area_factor_b = 0xFFFFFFFF;
    m.width = m.height = 0xFFFFFFFF;
    CHECK(disp_layout_fits(c, {m}));
    c.max_monitors = 1;
    c.max_area_factor_a = 0xFFFF;
    c.max_area_factor_b = 0xFFFF;
    m.width = m.height = 0x10000;
    CHECK(!disp_layout_fits(c, {m}));
    // the sum of areas saturates: the limit is 3 * 2^62, three monitors of
    // 2^63 - 2^31 would wrap to below it
    c.max_monitors = 3;
    c.max_area_factor_a = 0x80000000;
    c.max_area_factor_b = 0x80000000;
    m.width = 0x80000000;
    m.height = 0xFFFFFFFF;
    CHECK(disp_layout_fits(c, {m}));
    CHECK(!disp_layout_fits(c, {m, m, m}));
    c.max_monitors = 0;
    m.width = m.height = 200;
    CHECK(!disp_layout_fits(c, {m}));
}

int main()
{
    test_caps_spec_example();
    test_caps_malformed();
    test_layout_spec_example();
    test_normalize();
    test_layout_fits();
    return test::result();
}
