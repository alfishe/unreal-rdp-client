// SPDX-License-Identifier: GPL-3.0-or-later
#include "present/frame_sync.h"

#include <string>

#include "check.h"

using namespace urdpc;

namespace {

constexpr int64_t kMs = 1'000'000;

void test_with_present_in_order()
{
    FrameSync s;
    std::string log;
    s.post("", [&] { log += "a"; }, 0);
    s.post("title", [&] { log += "t"; }, 0);
    s.post("", [&] { log += "b"; }, 0);
    CHECK_EQ(s.waiting(), size_t{3});
    CHECK_EQ(s.run_with_present(), size_t{3});
    CHECK(log == "atb");
    CHECK_EQ(s.run_with_present(), size_t{0});  // each once
    CHECK(log == "atb");
    CHECK(!s.next_due_ns());
}

void test_key_replaces()
{
    FrameSync s;
    std::string log;
    s.post("title", [&] { log += "1"; }, 0);
    s.post("", [&] { log += "x"; }, 0);
    s.post("title", [&] { log += "2"; }, 0);
    s.post("hud", [&] { log += "h"; }, 0);
    CHECK_EQ(s.waiting(), size_t{3});
    s.run_with_present();
    CHECK(log == "x2h");  // the newest title only, at its own place
    // keyless never replace each other
    s.post("", [&] { log += "a"; }, 0);
    s.post("", [&] { log += "a"; }, 0);
    CHECK_EQ(s.run_with_present(), size_t{2});
}

void test_overdue_without_present()
{
    FrameSync s;
    std::string log;
    s.post("a", [&] { log += "a"; }, 0, 500 * kMs);
    s.post("b", [&] { log += "b"; }, 10 * kMs);  // due at 110 ms
    s.post("c", [&] { log += "c"; }, 50 * kMs);  // due at 150 ms
    CHECK_EQ(*s.next_due_ns(), 110 * kMs);
    CHECK_EQ(s.run_overdue(109 * kMs), size_t{0});
    CHECK(log.empty());
    // b is overdue: a, posted before it, goes first (the order kept)
    CHECK_EQ(s.run_overdue(110 * kMs), size_t{2});
    CHECK(log == "ab");
    CHECK_EQ(*s.next_due_ns(), 150 * kMs);
    CHECK_EQ(s.run_overdue(10'000 * kMs), size_t{1});
    CHECK(log == "abc");
    // a replaced change has the newer one's time
    s.post("t", [&] {}, 0);
    s.post("t", [&] {}, 300 * kMs);
    CHECK_EQ(*s.next_due_ns(), 400 * kMs);
}

void test_post_while_running_waits()
{
    FrameSync s;
    int n = 0;
    s.post("", [&] {
        n++;
        s.post("", [&] { n += 10; }, 0);
    }, 0);
    CHECK_EQ(s.run_with_present(), size_t{1});
    CHECK_EQ(n, 1);
    CHECK_EQ(s.waiting(), size_t{1});
    CHECK_EQ(s.run_with_present(), size_t{1});
    CHECK_EQ(n, 11);
    // one posting its own key again while it runs (a HUD that redraws
    // itself): the new one waits, nothing else is lost
    std::string log;
    s.post("hud", [&] {
        log += "h";
        s.post("hud", [&] { log += "H"; }, 0);
    }, 0);
    s.post("", [&] { log += "x"; }, 0);
    CHECK_EQ(s.run_with_present(), size_t{2});
    CHECK(log == "hx");
    CHECK_EQ(s.waiting(), size_t{1});
    s.run_with_present();
    CHECK(log == "hxH");
}

// the title is redrawn after the picture went, a HUD's layer with it
void test_phases()
{
    FrameSync s;
    std::string log;
    s.post("title", [&] { log += "t"; }, 0, 100 * kMs, FrameSync::Phase::AfterPresent);
    s.post("hud", [&] { log += "h"; }, 0);
    s.post("osd", [&] { log += "o"; }, 0, 100 * kMs, FrameSync::Phase::AfterPresent);
    CHECK_EQ(s.run_with_present(), size_t{1});
    CHECK(log == "h");
    CHECK_EQ(s.waiting(), size_t{2});
    CHECK_EQ(s.run_after_present(), size_t{2});
    CHECK(log == "hto");
    CHECK_EQ(s.run_after_present(), size_t{0});
    // no picture: overdue, whatever the phase
    s.post("title", [&] { log += "T"; }, 0, 50 * kMs, FrameSync::Phase::AfterPresent);
    CHECK_EQ(s.run_overdue(60 * kMs), size_t{1});
    CHECK(log == "htoT");
}

}  // namespace

int main()
{
    test_with_present_in_order();
    test_key_replaces();
    test_overdue_without_present();
    test_post_while_running_waits();
    test_phases();
    return test::result();
}
