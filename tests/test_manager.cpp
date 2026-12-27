// SPDX-License-Identifier: GPL-3.0-or-later
// The connection manager without its window: JSON, profiles and their file,
// the command line of a connection, the page's messages with a fake
// launcher, and the POSIX launcher with /bin/sh.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "app/utf8_env.h"
#include "app/credentials.h"
#include "app/json.h"
#include "app/launcher.h"
#include "app/manager.h"
#include "app/session_phase.h"
#include "app/options.h"
#include "app/private_file.h"
#include "app/quit_signals.h"
#include "app/session_registry.h"
#include "app/profiles.h"
#include "check.h"
#include "proto/audio_codec.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace urdpc;
namespace fs = std::filesystem;

namespace {

std::string tmpdir(const char* name)
{
    const fs::path d = fs::temp_directory_path() / ("urdpc-test-manager-" + std::to_string(::getpid())) / name;
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d);
    return d.string();
}

void write_text(const std::string& path, const std::string& text)
{
    std::ofstream(path, std::ios::binary) << text;
}

void test_json()
{
    const auto v = parse_json(R"( {"a": [1, -2, true, false, null, "x\u00e9\"", {"b": {}}], "c": "</script>"} )");
    CHECK(v && v->type == Json::Type::Object);
    const Json* a = v->get("a");
    CHECK(a && a->type == Json::Type::Array && a->items.size() == 7);
    CHECK(a->items[0].i == 1 && a->items[1].i == -2 && a->items[2].b && !a->items[3].b);
    CHECK(a->items[4].type == Json::Type::Null && a->items[5].s == "x\xc3\xa9\"");
    CHECK(v->str("c") == "</script>" && v->str("missing", "d") == "d" && v->flag("c", true));
    // round trip, and nothing that closes a script element
    const std::string t = to_json(*v);
    CHECK(t.find('<') == std::string::npos);
    const auto back = parse_json(t);
    CHECK(back && *back == *v);
    // integer limits
    CHECK(parse_json("9223372036854775807")->i == INT64_MAX);
    CHECK(parse_json("-9223372036854775808")->i == INT64_MIN);
    CHECK(to_json(*parse_json("-9223372036854775808")) == "-9223372036854775808");
    for (const char* bad : {"9223372036854775808", "-9223372036854775809", "1.5", "1e3", "01", "-", "+1", "", " ",
                            "[1,]", "{\"a\":1,}", "{\"a\" 1}", "[", "{", "nul", "truex", "\"a", "{\"a\":1}x",
                            "{\"a\":1,\"a\":2}", "{\"a\":1,\"\\u0061\":2}", "{\"\xc3\xa9\":1,\"\\u00e9\":2}", "\"\\ud800\"", "{1:2}", "\"\x01\""})
        CHECK(!parse_json(bad));
    // raw UTF-8: good and bad sequences
    CHECK(parse_json("\"\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80\""));
    for (const char* bad : {"\"\xc3\"", "\"\xc0\xaf\"", "\"\xe0\x80\xaf\"", "\"\xed\xa0\x80\"", "\"\xf4\x90\x80\x80\"",
                            "\"\xff\"", "\"\x80\"", "\"\xe2\x82\""})
        CHECK(!parse_json(bad));
    // depth
    std::string deep(kMaxJsonDepth, '[');
    deep += std::string(kMaxJsonDepth, ']');
    CHECK(parse_json(deep));
    CHECK(!parse_json("[" + deep + "]"));
    CHECK(!parse_json(std::string(kMaxJsonBytes + 1, ' ')));
    // U+2028 and U+2029 are escaped on the way out
    CHECK(to_json(Json::string("a\xe2\x80\xa8" "b\xe2\x80\xa9")) == "\"a\\u2028b\\u2029\"");
    // set replaces, keeps order
    Json o;
    o.set("x", Json::integer(1));
    o.set("y", Json::integer(2));
    o.set("x", Json::integer(3));
    CHECK(to_json(o) == "{\"x\":3,\"y\":2}");
    CHECK(!o.num("y").has_value() == false && *o.num("x") == 3 && !o.num("z"));
}

// The parser reads nothing past its input: the same answer from an exact heap
// copy (ASan sees any read past it) and from views with any byte after them.
std::optional<Json> parse_strict(std::string_view t)
{
    auto exact = std::make_unique<char[]>(t.size() + 1);  // +1: never a zero-sized new
    std::memcpy(exact.get() + 1, t.data(), t.size());
    // the copy ends where the allocation does
    const auto r = parse_json(std::string_view(exact.get() + 1, t.size()));
    for (const char after : std::string_view(" \t\"\\]},:1.e0u-")) {
        std::string padded(t);
        padded += after;
        CHECK(parse_json(std::string_view(padded).substr(0, t.size())) == r);
    }
    return r;
}

void test_json_strings()
{
    struct Good {
        std::string_view in;
        std::string out;
    };
    const std::vector<Good> good = {
        {R"("\u0000")", std::string("\0", 1)},
        {R"("\u007f")", "\x7f"},
        {R"("\u0080")", "\xc2\x80"},
        {R"("߿")", "\xdf\xbf"},
        {R"("ࠀ")", "\xe0\xa0\x80"},
        {R"("퟿")", "\xed\x9f\xbf"},
        {R"("")", "\xee\x80\x80"},
        {R"("￿")", "\xef\xbf\xbf"},
        {R"("꾯")", "\xea\xbe\xaf"},  // hex digits of both cases, ends included
        {R"("𐀀")", "\xf0\x90\x80\x80"},
        {R"("😀")", "\xf0\x9f\x98\x80"},
        {R"("􏿿")", "\xf4\x8f\xbf\xbf"},
        {R"("\"\\\/\b\f\n\r\t")", "\"\\/\b\f\n\r\t"},
        // raw UTF-8 at the ends of each length
        {"\"\xc2\x80\"", "\xc2\x80"},
        {"\"\xdf\xbf\"", "\xdf\xbf"},
        {"\"\xe0\xa0\x80\"", "\xe0\xa0\x80"},
        {"\"\xed\x9f\xbf\"", "\xed\x9f\xbf"},
        {"\"\xee\x80\x80\"", "\xee\x80\x80"},
        {"\"\xef\xbf\xbf\"", "\xef\xbf\xbf"},
        {"\"\xf0\x90\x80\x80\"", "\xf0\x90\x80\x80"},
        {"\"\xf4\x8f\xbf\xbf\"", "\xf4\x8f\xbf\xbf"},
        {"\"\x7f\"", "\x7f"},
    };
    for (const auto& g : good) {
        const auto v = parse_strict(g.in);
        CHECK(v && v->type == Json::Type::String && v->s == g.out);
    }
    // bad ones; where the rest after the fault would parse, it follows the fault
    for (const std::string_view bad : {
             // raw: overlong, surrogates, past U+10FFFF, not a lead byte
             "\"\xc1\xbf\"", "\"\xc0\x80\"", "\"\xe0\x9f\xbf\"", "\"\xed\xa0\x80\"", "\"\xed\xbf\xbf\"",
             "\"\xf0\x8f\xbf\xbf\"", "\"\xf4\x90\x80\x80\"", "\"\xf5\x80\x80\x80\"", "\"\x80\x90\x80\x80\"",
             "\"\xc1\x80\x80\x80\"", "\"\xf8\x90\x80\x80\"",
             "[\"\xff,1]", "[\"\x80,1]", "[\"\x01,1]", "[\"\x1f,1]", "[\"\xe2]", "[\"\xc3,1]",
             // escapes
             "\"\\", R"("\u12")", R"("\u")", R"("\ug000")", R"(["\x,1])", R"("\udc00\udc00")",
             R"("\ud800xudc00")", R"("\ud800\xdc00")", R"(["\ud800,1])", R"("\ud800")",
             R"("\ud800\udbff")", R"(["\ud800A,1])", R"(["\udc00,1])", R"("\udfff")",
             // cut short at the end of the input
             "\"", "\"abc", "\"\xe2", "\"\xe2\x82", "\"\xf0\x9f\x98", "\"\xc3", R"("\ud800)", R"("\ud800\u)",
             R"("\ud800\ud)", R"("\u00)",
             // keys
             R"({1":2})", R"({:2})", "{", R"({")", R"({"a")", R"({"a":)",
         }) {
        CHECK(!parse_strict(bad));
    }
}

void test_json_numbers_and_structure()
{
    struct Good {
        std::string_view in;
        Json out;
    };
    Json arr = Json::array();
    arr.items = {Json::integer(0), Json::integer(-1), Json::integer(10)};
    Json obj = Json::object();
    obj.set("a", arr);
    obj.set("b", Json::object());
    obj.set("c", Json::array());
    const std::vector<Good> good = {
        {"0", Json::integer(0)},
        {"-0", Json::integer(0)},
        {"7", Json::integer(7)},
        {" \t\r\n7 \t\r\n", Json::integer(7)},
        {"1234567890", Json::integer(1234567890)},
        {"true", Json::boolean(true)},
        {"false", Json::boolean(false)},
        {"null", Json{}},
        {"[0,-1,10]", arr},
        {" [ 0 , -1 , 10 ] ", arr},
        {R"({"a":[0,-1,10],"b":{},"c":[]})", obj},
        {R"( { "a" : [ 0 , -1 , 10 ] , "b" : { } , "c" : [ ] } )", obj},
    };
    for (const auto& g : good) {
        const auto v = parse_strict(g.in);
        CHECK(v && *v == g.out);
    }
    for (const std::string_view bad : {"", " ", "-", "[-,1]", "[-]", "--1", "00", "01", "09", "-01", "1.5", "1e3", "1E3",
                                       "[1.5]", "[1e3]", "[1,", "[1", "[", "[1 2]", "[,1]", R"({"a":[1})",
                                       R"({"a":1])", "[}", "{]", "t", "tru", "nul", "fals", "truex", "nullx"}) {
        CHECK(!parse_strict(bad));
    }
    // exactly the size limit is fine
    std::string big(kMaxJsonBytes, 'a');
    big.front() = big.back() = '"';
    CHECK(parse_json(big));
    big += ' ';
    CHECK(!parse_json(big));
    // equality is by type, then by value
    CHECK(!(Json::integer(0) == Json::boolean(false)));
    CHECK(!(Json{} == Json::boolean(false)));
    CHECK(!(Json::string("1") == Json::integer(1)));
    CHECK(!(Json::array() == Json::object()));
    CHECK(!(Json::integer(1) == Json::integer(2)));
    CHECK(!(Json::boolean(true) == Json::boolean(false)));
    CHECK(!(Json::string("a") == Json::string("b")));
    CHECK(Json{} == Json{});
}

Profile sample()
{
    Profile p;
    p.id = "p1";
    p.name = "Office";
    p.host = "desk.example";
    p.port = 3390;
    p.user = "ann";
    p.domain = "CORP";
    p.width = 1280;
    p.height = 800;
    p.fullscreen = true;
    p.audio = false;
    p.clipboard = false;
    p.remote_resize = false;
    p.trust_any_cert = true;
    return p;
}

void test_profiles()
{
    const Profile p = sample();
    std::string why;
    auto back = profile_from_json(profile_to_json(p), &why);
    CHECK(back && *back == p);
    // defaults for missing fields
    auto d = profile_from_json(*parse_json(R"({"id":"a","host":"h"})"), &why);
    CHECK(d && d->port == 3389 && d->audio && d->clipboard && d->remote_resize && !d->fullscreen &&
          !d->trust_any_cert && d->width == 0 && d->title() == "h");
    // each bad field
    for (const char* bad : {
             R"({"host":"h"})",                                  // no id
             R"({"id":"../x","host":"h"})",                      // id that is a path
             R"({"id":"a/b","host":"h"})",
             R"({"id":"a"})",                                    // no host
             R"({"id":"a","host":"-p"})",                        // an option
             R"({"id":"a","host":"h h"})",
             R"({"id":"a","host":"h:1"})",
             R"({"id":"a","host":"u@h"})",
             R"({"id":"a","host":"h","port":0})",
             R"({"id":"a","host":"h","port":65536})",
             R"({"id":"a","host":"h","port":"3389"})",
             R"({"id":"a","host":"h","width":99,"height":200})",
             R"({"id":"a","host":"h","width":200,"height":0})",
             R"({"id":"a","host":"h","width":16385,"height":200})",
             R"({"id":"a","host":"h","audio":1})",
             R"({"id":"a","host":"h","trust_any_cert":"yes"})",
             R"({"id":"a","host":"h","user":"a\nb"})",
             R"({"id":"a","host":"h","name":5})",
             R"([])",
         }) {
        why.clear();
        CHECK(!profile_from_json(*parse_json(bad), &why));
        CHECK(!why.empty());
    }
    CHECK(!profile_from_json(*parse_json(R"({"id":"a","host":")" + std::string(254, 'h') + "\"}"), &why));
    CHECK(profile_from_json(*parse_json(R"({"id":"a","host":")" + std::string(253, 'h') + "\"}"), &why));

    // the list: bad and duplicate entries skipped with warnings
    std::vector<std::string> w;
    auto l = profiles_from_json(
        *parse_json(R"({"view":"list","profiles":[{"id":"a","host":"h"},{"id":"a","host":"g"},{"id":"b"},5]})"), &w);
    CHECK(l && l->view == "list" && l->profiles.size() == 1 && w.size() == 3);
    CHECK(profiles_from_json(*parse_json(R"({"view":"x"})"), nullptr)->view == "icons");
    CHECK(!profiles_from_json(*parse_json(R"({"profiles":{}})"), nullptr));
    CHECK(!profiles_from_json(*parse_json(R"([])"), nullptr));
    // new ids are unused
    ProfileList ids;
    ids.profiles.push_back(p);  // p1
    Profile q = p;
    q.id = "p2";
    ids.profiles.push_back(q);
    CHECK(ids.new_id() == "p3");
    ids.profiles.erase(ids.profiles.begin());  // only p2 left
    CHECK(ids.new_id() == "p3");
    CHECK(ids.find("p2") && !ids.find("p1"));

    // the file: missing, round trip, broken, too big
    const std::string dir = tmpdir("profiles");
    const std::string path = dir + "/sub/profiles.json";
    CHECK(load_profiles(path, nullptr) && load_profiles(path, nullptr)->profiles.empty());
    ProfileList two;
    two.view = "list";
    two.profiles = {p, q};
    CHECK(save_profiles(path, two));
    auto loaded = load_profiles(path, nullptr);
    CHECK(loaded && loaded->view == "list" && loaded->profiles == two.profiles);
#if !defined(_WIN32)
    struct stat st{};
    CHECK(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#endif
    write_text(path, "{broken");
    CHECK(!load_profiles(path, nullptr));
    write_text(path, std::string(kMaxProfilesFileBytes + 1, ' '));
    CHECK(!load_profiles(path, nullptr));
    CHECK(!read_file(dir + "/none", 10));
    write_text(dir + "/ten", "0123456789");
    CHECK(read_file(dir + "/ten", 10) == "0123456789" && !read_file(dir + "/ten", 9));
}

void test_profile_args()
{
    // what urdpc makes of the command line is the profile
    const Profile p = sample();
    const auto args = profile_args(p);
    std::vector<const char*> argv{"urdpc"};
    for (const auto& a : args)
        argv.push_back(a.c_str());
    Options o;
    CHECK(parse_options(static_cast<int>(argv.size()), argv.data(), &o));
    CHECK(o.host == "desk.example" && o.port == 3390 && o.user == "ann" && o.domain == "CORP");
    CHECK(o.width == 1280 && o.height == 800 && o.fullscreen && !o.audio && !o.clipboard && !o.remote_resize);
    CHECK(o.trust_any_cert == true);
    // the defaults give the shortest line
    Profile d;
    d.id = "x";
    d.host = "h";
    CHECK(profile_args(d) == std::vector<std::string>{"h"});
    d.trust_any_cert = false;
    d.user = "-p";  // a value, not an option
    const auto a2 = profile_args(d);
    CHECK((a2 == std::vector<std::string>{"-u", "-p", "--verify-cert", "h"}));
    std::vector<const char*> argv2{"urdpc"};
    for (const auto& a : a2)
        argv2.push_back(a.c_str());
    Options o2;
    CHECK(parse_options(static_cast<int>(argv2.size()), argv2.data(), &o2) && o2.user == "-p" && o2.password.empty() &&
          o2.trust_any_cert == false);
}

void test_advanced_settings()
{
    // every setting in the table: a good value gives arguments urdpc takes
    for (const auto& st : advanced_settings()) {
        std::string good;
        switch (st.kind) {
        case AdvancedSetting::Kind::Choice: good = st.choices.back().first; break;
        case AdvancedSetting::Kind::Number: good = std::to_string(st.max); break;
        case AdvancedSetting::Kind::Switch: good = st.on_flag ? "on" : "off"; break;
        case AdvancedSetting::Kind::Codecs: good = "opus,pcm"; break;
        }
        CHECK(!advanced_args(st.key, good).empty());
        CHECK(advanced_args(st.key, "nonsense").empty());
        CHECK(advanced_args(st.key, "").empty());
    }
    CHECK(advanced_args("unknown", "on").empty());
    // numbers: the limits, auto only where allowed, no spaces or signs
    CHECK((advanced_args("refresh", "144") == std::vector<std::string>{"--refresh", "144"}));
    CHECK((advanced_args("refresh", "auto") == std::vector<std::string>{"--refresh", "auto"}));
    for (const char* bad : {"0", "1000", " 60", "60 ", "+60", "060", "-0", "6e1", "99999999999"})
        CHECK(advanced_args("refresh", bad).empty());
    CHECK(advanced_args("audio_latency", "auto").empty());
    CHECK((advanced_args("audio_latency", "-500") == std::vector<std::string>{"--audio-latency", "-500"}));
    CHECK(advanced_args("audio_latency", "-501").empty());
    // urdpc's own rule: no device buffer of 1..15 frames
    CHECK(!advanced_args("audio_device_frames", "0").empty());
    CHECK(advanced_args("audio_device_frames", "8").empty());
    // a switch offers only its sides
    CHECK((advanced_args("vsync", "off") == std::vector<std::string>{"--no-vsync"}));
    CHECK(advanced_args("present_pace", "on").empty());
    CHECK(advanced_args("stretch", "off").empty());
    CHECK((advanced_args("integer_scale", "on") == std::vector<std::string>{"--integer-scale"}));
    CHECK((advanced_args("scale_filter", "sharp") == std::vector<std::string>{"--scale-filter", "sharp"}));
    CHECK((advanced_args("window_filter", "nearest") == std::vector<std::string>{"--window-filter", "nearest"}));
    CHECK(advanced_args("scale_filter", "cubic").empty());
    CHECK((advanced_args("stats", "on") == std::vector<std::string>{"--stats"}));
    CHECK(advanced_args("stats", "off").empty());
    CHECK(advanced_args("audio_codecs", "pcm,flac").empty());

    // in a profile: kept through JSON, on the command line in the table's order
    Json j = profile_to_json(sample());
    Json adv = Json::object();
    adv.set("audio_codecs", Json::string("opus"));
    adv.set("quality", Json::string("high"));
    adv.set("vsync", Json::string("off"));
    adv.set("refresh", Json::string(""));  // the default: dropped
    j.set("advanced", adv);
    std::string why;
    const auto p = profile_from_json(j, &why);
    CHECK(p && p->advanced.size() == 3 && p->advanced.at("quality") == "high");
    if (p) {
        CHECK(profile_from_json(profile_to_json(*p), nullptr) == p);
        const auto args = profile_args(*p);
        const std::vector<std::string> tail{"--quality", "high", "--no-vsync", "--audio-codecs", "opus",
                                            "desk.example:3390"};
        CHECK(args.size() > tail.size() && std::equal(tail.begin(), tail.end(), args.end() - 6));
        std::vector<const char*> argv{"urdpc"};
        for (const auto& a : args)
            argv.push_back(a.c_str());
        Options o;
        CHECK(parse_options(static_cast<int>(argv.size()), argv.data(), &o));
        CHECK(o.quality == "high" && !o.vsync && o.audio_codecs_given &&
              o.audio_codecs == std::vector<AudioCodec>{AudioCodec::Opus});
    }
    // bad ones: the profile is refused, saying which
    for (const char* bad : {R"({"quality":"best"})", R"({"nope":"1"})", R"({"refresh":60})", R"(["x"])",
                            R"({"audio_device_frames":"8"})"}) {
        Json b = profile_to_json(sample());
        b.set("advanced", *parse_json(bad));
        CHECK(!profile_from_json(b, &why));
    }
    Json b = profile_to_json(sample());
    b.set("advanced", *parse_json(R"({"audio_prebuffer":"5"})"));
    CHECK(!profile_from_json(b, &why) && why.find("Prebuffer") != std::string::npos);

    // the table for the page
    const Json t = advanced_settings_json();
    CHECK(t.items.size() == advanced_settings().size());
    const Json* q = &t.items[0];
    CHECK(q->str("key") == "quality" && q->str("kind") == "choice" && q->get("choices")->items.size() == 2);
}

// Starts nothing: records what it was asked
class FakeLauncher : public SessionLauncher
{
public:
    struct Start
    {
        std::vector<std::string> args;
        std::string log;
    };
    std::vector<Start> starts;
    std::vector<int64_t> stops;
    std::vector<Ended> ending;
    bool fail = false;
    int64_t next = 100;

    std::optional<int64_t> start(const std::vector<std::string>& args, const std::string& log,
                                 std::string* error) override
    {
        if (fail) {
            *error = "no such program";
            return std::nullopt;
        }
        starts.push_back({args, log});
        return next++;
    }
    void stop(int64_t h) override { stops.push_back(h); }
    std::vector<int64_t> focused;
    void focus(int64_t h) override { focused.push_back(h); }
    std::vector<int64_t> focused_other, stopped_other;
    void focus_other(int64_t pid) override { focused_other.push_back(pid); }
    void stop_other(int64_t pid) override { stopped_other.push_back(pid); }
    std::vector<Ended> reap() override { return std::exchange(ending, {}); }
};

// the last "state" message of out, parsed
Json last_state(const std::vector<std::string>& out)
{
    for (auto it = out.rbegin(); it != out.rend(); ++it) {
        auto j = parse_json(*it);
        if (j && j->str("type") == "state")
            return *j;
    }
    return {};
}

const Json* profile_in(const Json& state, const std::string& id)
{
    const Json* arr = state.get("profiles");
    if (!arr)
        return nullptr;
    for (const auto& p : arr->items)
        if (p.str("id") == id)
            return &p;
    return nullptr;
}

std::string save_msg(const std::string& profile, const std::string& extra = "")
{
    return R"({"cmd":"save","profile":)" + profile + extra + "}";
}

// Running sessions are in the registry while their records are held; one
// nobody holds is removed once old enough (with its own phase file)
void test_session_registry()
{
    const fs::path d = fs::path(tmpdir("registry")) / "sessions";
    auto a = std::make_unique<SessionRecord>();
    SessionRecord b;
    CHECK(a->open(d.string(), {1001, "a.example", 3390, "u", "/x/p1.log.phase"}));
    CHECK(b.open(d.string(), {1002, "b.example", 3389, "", ""}));
    auto live = live_sessions(d.string());
    CHECK_EQ(live.size(), size_t{2});
    CHECK(live.size() == 2 && (live[0] == SessionInfo{1001, "a.example", 3390, "u", "/x/p1.log.phase"}));
    CHECK(live.size() == 2 && live[1].pid == 1002 && live[1].host == "b.example");
    // ended: gone (its record removed by it)
    a.reset();
    live = live_sessions(d.string());
    CHECK(live.size() == 1 && live[0].pid == 1002);
    CHECK(!fs::exists(d / "1001.json"));
    // crashed: a record nobody holds, kept while young, removed when old
    std::ofstream(d / "1003.json") << R"({"pid":1003,"host":"c","port":3389,"user":"","phase_file":""})";
    std::ofstream(d / "1003.phase") << "connected\n";
    live = live_sessions(d.string());
    CHECK(live.size() == 1 && fs::exists(d / "1003.json"));
    live = live_sessions(d.string(), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    live = live_sessions(d.string(), 1);
    CHECK(live.size() == 1 && !fs::exists(d / "1003.json") && !fs::exists(d / "1003.phase"));
    // a broken record held: not listed, not removed
    CHECK(fs::exists(d / "1002.json"));
}

// A manager finds the sessions it did not start: to a profile (by its phase
// file, else by its server) or temporary, shown, focused and ended by pid
void test_manager_adopts()
{
    const std::string dir = tmpdir("adopt");
    const Manager::Paths paths{dir + "/profiles.json", dir + "/logins", dir + "/logs", dir + "/sessions"};
    {
        FakeLauncher fl;
        Manager m(paths, fl);
        std::vector<std::string> out;
        m.on_message(save_msg(R"({"id":"","host":"a.example","port":3390,"user":"u"})"), &out);
        m.on_message(save_msg(R"({"id":"","host":"a.example","port":3390,"user":"u"})"), &out);  // p2, same server
        m.on_message(save_msg(R"({"id":"","host":"b.example"})"), &out);                         // p3
    }
    // p2's (by its phase file, though p1 has the server too), b's from the
    // command line (any user), c's without a profile
    auto r1 = std::make_unique<SessionRecord>();
    SessionRecord r2, r3;
    CHECK(r1->open(paths.sessions, {501, "A.example", 3390, "u", phase_file_for_log(paths.logs + "/p2.log")}));
    CHECK(r2.open(paths.sessions, {502, "b.example", 3389, "x", ""}));
    CHECK(r3.open(paths.sessions, {503, "c.example", 3389, "y", ""}));
    FakeLauncher fl;
    Manager m(paths, fl);
    CHECK(m.running("p2") && !m.running("p1") && m.running("p3") && m.running("session:503"));
    std::vector<std::string> out;
    m.on_message(R"({"cmd":"ready"})", &out);
    Json st = last_state(out);
    const Json* t = profile_in(st, "session:503");
    CHECK(t && t->flag("temporary", false) && t->flag("running", false) && t->str("host") == "c.example" &&
          t->str("user") == "y");
    CHECK(profile_in(st, "p2") && !profile_in(st, "p2")->flag("temporary", false));
    // their phases as they write them
    fs::create_directories(paths.logs);
    std::ofstream(phase_file_for_log(paths.logs + "/p2.log")) << "connected\n";
    out.clear();
    m.tick(&out);
    st = last_state(out);
    CHECK(profile_in(st, "p2") && profile_in(st, "p2")->str("phase") == "connected");

    // shown and ended by process id, nothing started
    m.on_message(R"({"cmd":"connect","id":"p2"})", &out);
    m.on_message(R"({"cmd":"connect","id":"session:503"})", &out);
    CHECK(fl.focused_other == (std::vector<int64_t>{501, 503}) && fl.starts.empty() && fl.focused.empty());
    m.on_message(R"({"cmd":"disconnect","id":"p3"})", &out);
    CHECK(fl.stopped_other == std::vector<int64_t>{502} && fl.stops.empty());

    // a temporary one kept: a profile of its server, the session its connection
    out.clear();
    m.on_message(R"({"cmd":"keep","id":"session:503"})", &out);
    st = last_state(out);
    CHECK(!profile_in(st, "session:503"));
    const Json* p4 = profile_in(st, "p4");
    CHECK(p4 && p4->str("host") == "c.example" && p4->str("user") == "y" && p4->flag("running", false));
    CHECK(load_profiles(paths.profiles, nullptr)->profiles.size() == 4);

    // ended: not running any more, nothing reported as an error
    r1.reset();
    out.clear();
    m.tick(&out);
    st = last_state(out);
    CHECK(profile_in(st, "p2") && !profile_in(st, "p2")->flag("running", true) &&
          profile_in(st, "p2")->str("error").empty());
    // our own started session (its record too) is not taken twice
    m.on_message(R"({"cmd":"connect","id":"p1"})", &out);
    CHECK(fl.starts.size() == 1);
    SessionRecord own;
    CHECK(own.open(paths.sessions, {100, "a.example", 3390, "u", phase_file_for_log(paths.logs + "/p1.log")}));
    out.clear();
    m.tick(&out);
    CHECK(m.running("p1") && !m.running("session:100") && !m.running("p2"));
}

void test_manager()
{
    const std::string dir = tmpdir("manager");
    const Manager::Paths paths{dir + "/profiles.json", dir + "/logins", dir + "/logs", ""};
    FakeLauncher fl;
    Manager m(paths, fl);
    std::vector<std::string> out;

    // ready: an empty state, writable
    m.on_message(R"({"cmd":"ready"})", &out);
    Json st = last_state(out);
    CHECK(st.flag("writable", false) && st.get("profiles") && st.get("profiles")->items.empty());
    CHECK(st.str("view") == "icons");

    // add one with a password: saved, remembered, "saved" then the state
    out.clear();
    m.on_message(save_msg(R"({"id":"","name":"A","host":"a.example","port":3390,"user":"u"})", R"(,"password":"pw")"),
                 &out);
    CHECK(out.size() == 2 && parse_json(out[0])->str("type") == "saved" && parse_json(out[0])->str("id") == "p1");
    st = last_state(out);
    const Json* p1 = profile_in(st, "p1");
    CHECK(p1 && p1->str("host") == "a.example" && p1->flag("has_password", false) && !p1->flag("running", true));
    CredentialStore store(paths.logins);
    CHECK(store.find("a.example", 3390) && store.find("a.example", 3390)->password == "pw");
    CHECK(load_profiles(paths.profiles, nullptr)->profiles.size() == 1);

    // a bad profile: form_error, nothing saved
    out.clear();
    m.on_message(save_msg(R"({"id":"","host":"-x"})"), &out);
    CHECK(!out.empty() && parse_json(out[0])->str("type") == "form_error" && !parse_json(out[0])->str("text").empty());
    out.clear();
    m.on_message(save_msg(R"({"id":"nope","host":"h"})"), &out);
    CHECK(!out.empty() && parse_json(out[0])->str("type") == "form_error");
    out.clear();
    m.on_message(R"({"cmd":"save"})", &out);
    CHECK(!out.empty() && parse_json(out[0])->str("type") == "form_error");
    out.clear();
    m.on_message(save_msg(R"({"id":"","host":"h"})", R"(,"password":")" + std::string(1025, 'x') + "\""), &out);
    CHECK(!out.empty() && parse_json(out[0])->str("type") == "form_error" && m.profiles().profiles.size() == 1);

    // connect: the profile's command line and its log
    out.clear();
    m.on_message(R"({"cmd":"connect","id":"p1"})", &out);
    CHECK(fl.starts.size() == 1 && fl.starts[0].log == dir + "/logs/p1.log");
    CHECK((fl.starts[0].args == std::vector<std::string>{"-u", "u", "a.example:3390"}));
    CHECK(m.running("p1") && profile_in(last_state(out), "p1")->flag("running", false));
    // its phase: connecting until the session writes one (app/session_phase.h)
    CHECK(profile_in(last_state(out), "p1")->str("phase") == "connecting");
    fs::create_directories(dir + "/logs");
    const std::string phase_file = phase_file_for_log(dir + "/logs/p1.log");
    for (const char* ph : {"certificate", "login", "connected"}) {
        write_text(phase_file, std::string(ph) + "\n");
        out.clear();
        m.tick(&out);
        CHECK(profile_in(last_state(out), "p1")->str("phase") == ph);
    }
    out.clear();
    m.tick(&out);
    CHECK(out.empty());  // unchanged: no message
    // twice: no second process, the running one to the front
    m.on_message(R"({"cmd":"connect","id":"p1"})", &out);
    CHECK(fl.starts.size() == 1 && fl.focused == std::vector<int64_t>{100});
    // unknown ids and junk change nothing
    for (const char* junk : {R"({"cmd":"connect","id":"zz"})", R"({"cmd":"disconnect","id":"zz"})",
                             R"({"cmd":"delete","id":"zz"})", R"({"cmd":"what"})", "[]", "{", "",
                             R"({"cmd":"view","mode":"grid"})", R"({"cmd":5})"})
        m.on_message(junk, &out);
    CHECK(fl.starts.size() == 1 && fl.stops.empty() && m.profiles().profiles.size() == 1);
    CHECK(m.profiles().view == "icons");

    // it fails by itself: the last line of its log is the error
    fs::create_directories(dir + "/logs");
    write_text(dir + "/logs/p1.log", "connecting\nurdpc: connect: Connection refused\n\n");
    fl.ending.push_back({100, 1});
    out.clear();
    m.tick(&out);
    st = last_state(out);
    CHECK(!m.running("p1") && profile_in(st, "p1")->str("error") == "connect: Connection refused");
    // ended: no phase, its file gone (the next start writes its own)
    CHECK(profile_in(st, "p1")->str("phase").empty() && !fs::exists(phase_file));
    // nothing ended: no message
    out.clear();
    m.tick(&out);
    CHECK(out.empty());
    // connecting again clears the error
    m.on_message(R"({"cmd":"connect","id":"p1"})", &out);
    CHECK(profile_in(last_state(out), "p1")->str("error").empty() && m.running("p1"));

    // disconnect: stopped once; ending with a signal is then no error
    m.on_message(R"({"cmd":"disconnect","id":"p1"})", &out);
    m.on_message(R"({"cmd":"disconnect","id":"p1"})", &out);
    CHECK(fl.stops == std::vector<int64_t>{101});
    // ending: neither started again nor brought to the front
    m.on_message(R"({"cmd":"connect","id":"p1"})", &out);
    CHECK(fl.starts.size() == 2 && fl.focused.size() == 1);
    fl.ending.push_back({101, -1});
    out.clear();
    m.tick(&out);
    CHECK(!m.running("p1") && profile_in(last_state(out), "p1")->str("error").empty());
    // ending with a signal by itself, an empty log: a general reason
    m.on_message(R"({"cmd":"connect","id":"p1"})", &out);
    write_text(dir + "/logs/p1.log", "");
    fl.ending.push_back({102, -1});
    out.clear();
    m.tick(&out);
    CHECK(profile_in(last_state(out), "p1")->str("error") == "The connection ended unexpectedly.");
    // exit 0 by itself (closed, or the server ended it): no error
    m.on_message(R"({"cmd":"connect","id":"p1"})", &out);
    fl.ending.push_back({103, 0});
    out.clear();
    m.tick(&out);
    CHECK(profile_in(last_state(out), "p1")->str("error").empty());

    // the launcher fails: its reason
    fl.fail = true;
    out.clear();
    m.on_message(R"({"cmd":"connect","id":"p1"})", &out);
    CHECK(profile_in(last_state(out), "p1")->str("error") == "no such program" && !m.running("p1"));
    fl.fail = false;

    // edit: the same id, the password kept unless asked
    out.clear();
    m.on_message(save_msg(R"({"id":"p1","name":"B","host":"a.example","port":3390,"user":"u"})"), &out);
    CHECK(parse_json(out[0])->str("type") == "saved" && m.profiles().profiles[0].name == "B");
    CHECK(store.find("a.example", 3390)->password == "pw");
    m.on_message(save_msg(R"({"id":"p1","name":"B","host":"a.example","port":3390,"user":"u"})",
                          R"(,"forget_password":true)"),
                 &out);
    CHECK(!store.find("a.example", 3390));
    CHECK(!profile_in(last_state(out), "p1")->flag("has_password", true));

    // view
    m.on_message(R"({"cmd":"view","mode":"list"})", &out);
    CHECK(last_state(out).str("view") == "list" && load_profiles(paths.profiles, nullptr)->view == "list");

    // delete: a password shared with another profile of the server stays
    m.on_message(save_msg(R"({"id":"","host":"A.EXAMPLE","port":3390})", R"(,"password":"pw2")"), &out);  // p2
    m.on_message(save_msg(R"({"id":"","host":"b.example"})", R"(,"password":"pw3")"), &out);              // p3
    CHECK(m.profiles().profiles.size() == 3);
    m.on_message(R"({"cmd":"connect","id":"p3"})", &out);
    const int64_t h3 = fl.next - 1;
    m.on_message(R"({"cmd":"delete","id":"p1"})", &out);
    CHECK(store.find("a.example", 3390) && store.find("a.example", 3390)->password == "pw2");
    // deleting a running one stops it; its end is then ignored
    m.on_message(R"({"cmd":"delete","id":"p3"})", &out);
    CHECK(fl.stops.back() == h3 && !m.running("p3") && !store.find("b.example", 3389));
    fl.ending.push_back({h3, -1});
    out.clear();
    m.tick(&out);
    CHECK(out.empty());
    m.on_message(R"({"cmd":"delete","id":"p2"})", &out);
    CHECK(!store.find("a.example", 3390) && m.profiles().profiles.empty());
    CHECK(load_profiles(paths.profiles, nullptr)->profiles.empty());

    // a manager on the saved file sees what was saved
    m.on_message(save_msg(R"({"id":"","host":"c.example"})"), &out);
    Manager m2(paths, fl);
    CHECK(m2.profiles().profiles.size() == 1 && m2.profiles().profiles[0].host == "c.example");
}

void test_copy_name()
{
    CHECK(copy_name("Lab", {"Lab"}) == "Lab - copy");
    CHECK(copy_name("Lab", {"Lab", "Lab - copy"}) == "Lab - copy 2");
    CHECK(copy_name("Lab", {"Lab", "Lab - copy", "Lab - copy 2"}) == "Lab - copy 3");
    // a gap is filled
    CHECK(copy_name("Lab", {"Lab", "Lab - copy", "Lab - copy 3"}) == "Lab - copy 2");
    // a copy of a copy: after the original
    CHECK(copy_name("Lab - copy", {"Lab", "Lab - copy"}) == "Lab - copy 2");
    CHECK(copy_name("Lab - copy 2", {"Lab", "Lab - copy", "Lab - copy 2"}) == "Lab - copy 3");
    // not a copy's suffix: kept
    CHECK(copy_name("Lab - copy x", {}) == "Lab - copy x - copy");
    CHECK(copy_name("Lab - copy 02", {}) == "Lab - copy 02 - copy");
    CHECK(copy_name(" - copy", {}) == " - copy - copy");
}

void test_manager_duplicate()
{
    const std::string dir = tmpdir("duplicate");
    const Manager::Paths paths{dir + "/profiles.json", dir + "/logins", dir + "/logs", ""};
    FakeLauncher fl;
    Manager m(paths, fl);
    CredentialStore store(paths.logins);
    std::vector<std::string> out;
    m.on_message(save_msg(R"({"id":"","name":"Lab","host":"a.example","port":3390,"user":"u","domain":"d",)"
                          R"("width":1600,"height":900,"fullscreen":true,"audio":false,"clipboard":false,)"
                          R"("remote_resize":false,"trust_any_cert":true,"advanced":{"quality":"high","refresh":"120"}})",
                          R"(,"password":"pw")"),
                 &out);                                                          // p1
    m.on_message(save_msg(R"({"id":"","host":"b.example"})"), &out);              // p2
    m.on_message(R"({"cmd":"connect","id":"p1"})", &out);
    m.on_message(R"({"cmd":"duplicate","id":"p1"})", &out);
    const auto& ps = m.profiles().profiles;
    CHECK(ps.size() == 3);
    if (ps.size() == 3) {
        // right after the original, every setting but the id and the name
        CHECK(ps[0].id == "p1" && ps[2].id == "p2");
        Profile c = ps[1];
        CHECK(c.id != "p1" && c.id != "p2" && c.name == "Lab - copy" && c.advanced.size() == 2);
        c.id = "p1";
        c.name = "Lab";
        CHECK(c == ps[0]);
        // the password with it; not running
        const Json st = last_state(out);
        CHECK(profile_in(st, ps[1].id) && profile_in(st, ps[1].id)->flag("has_password", false));
        CHECK(!m.running(ps[1].id));
        // saved
        CHECK(load_profiles(paths.profiles, nullptr)->profiles.size() == 3);
    }
    // again, and a copy of the copy; one without a name is named after its host
    m.on_message(R"({"cmd":"duplicate","id":"p1"})", &out);
    CHECK(ps.size() == 4 && ps[1].name == "Lab - copy 2" && ps[2].name == "Lab - copy");
    m.on_message(std::string(R"({"cmd":"duplicate","id":")") + ps[2].id + "\"}", &out);
    CHECK(ps.size() == 5 && ps[3].name == "Lab - copy 3");
    m.on_message(R"({"cmd":"duplicate","id":"p2"})", &out);
    CHECK(ps.size() == 6 && ps[5].name == "b.example - copy" && ps[5].host == "b.example");
    // deleting the original keeps the password the copies share
    m.on_message(R"({"cmd":"delete","id":"p1"})", &out);
    CHECK(store.find("a.example", 3390) && store.find("a.example", 3390)->password == "pw");
    // unknown id: nothing
    m.on_message(R"({"cmd":"duplicate","id":"zz"})", &out);
    CHECK(ps.size() == 5);
}

void test_manager_broken_file()
{
    const std::string dir = tmpdir("broken");
    const Manager::Paths paths{dir + "/profiles.json", dir + "/logins", dir + "/logs", ""};
    write_text(paths.profiles, "{\"profiles\": [ oops");
    FakeLauncher fl;
    Manager m(paths, fl);
    std::vector<std::string> out;
    m.on_message(R"({"cmd":"ready"})", &out);
    Json st = last_state(out);
    CHECK(!st.flag("writable", true) && !st.str("notice").empty());
    // nothing written over it
    out.clear();
    m.on_message(save_msg(R"({"id":"","host":"h"})"), &out);
    CHECK(parse_json(out[0])->str("type") == "form_error");
    m.on_message(R"({"cmd":"view","mode":"list"})", &out);
    m.on_message(R"({"cmd":"duplicate","id":"p1"})", &out);
    CHECK(*read_file(paths.profiles, 1000) == "{\"profiles\": [ oops");

    // skipped profiles: a notice, the rest usable
    write_text(paths.profiles, R"({"profiles":[{"id":"a","host":"h"},{"id":"b"}]})");
    Manager m2(paths, fl);
    out.clear();
    m2.on_message(R"({"cmd":"ready"})", &out);
    st = last_state(out);
    CHECK(st.flag("writable", false) && st.str("notice").find("profile 2 skipped") != std::string::npos);
    CHECK(m2.profiles().profiles.size() == 1);
}

void test_clean_utf8()
{
    struct Case {
        std::string in, out;
    };
    const std::vector<Case> cases = {
        {"", ""},
        {"plain", "plain"},
        {std::string("\x00\x01\t\x1f\x20\x7f", 6), "  \t  \x7f"},
        // two bytes: U+0080..U+07FF; C0 and C1 would be overlong
        {"\xc2\x80", "\xc2\x80"},
        {"\xdf\xbf", "\xdf\xbf"},
        {"\xc1\xbf", "??"},
        {"\xc0\x80", "??"},
        // three bytes: U+0800..U+FFFF without surrogates
        {"\xe0\xa0\x80", "\xe0\xa0\x80"},
        {"\xe0\x9f\xbf", "???"},
        {"\xed\x9f\xbf", "\xed\x9f\xbf"},
        {"\xed\xa0\x80", "???"},
        {"\xed\xbf\xbf", "???"},
        {"\xee\x80\x80", "\xee\x80\x80"},
        {"\xef\xbf\xbf", "\xef\xbf\xbf"},
        // four bytes: U+10000..U+10FFFF
        {"\xf0\x90\x80\x80", "\xf0\x90\x80\x80"},
        {"\xf0\x8f\xbf\xbf", "????"},
        {"\xf4\x8f\xbf\xbf", "\xf4\x8f\xbf\xbf"},
        {"\xf4\x90\x80\x80", "????"},
        {"\xf5\x80\x80\x80", "????"},
        {"\xff\xfe", "??"},
        // a lone continuation byte; cut short, also at the end
        {"\x80" "a", "?a"},
        {"\xe2\x82" "a", "??a"},
        {"\xe2\x82", "??"},
        {"\xf0\x90\x80", "???"},
        {"\xc3", "?"},
    };
    for (const auto& c : cases) {
        const std::string got = clean_utf8(c.in);
        CHECK(got == c.out);
        CHECK(parse_json(to_json(Json::string(got))));
    }
}

void test_last_log_line()
{
    const std::string dir = tmpdir("log");
    const std::string p = dir + "/l.log";
    CHECK(last_log_line(dir + "/none").empty());
    write_text(p, "");
    CHECK(last_log_line(p).empty());
    write_text(p, "\n\n  \n");
    CHECK(last_log_line(p).empty());
    write_text(p, "one");
    CHECK(last_log_line(p) == "one");
    write_text(p, "x\n");  // one character, at the very start
    CHECK(last_log_line(p) == "x");
    write_text(p, "x");
    CHECK(last_log_line(p) == "x");
    write_text(p, "urdpc: \nreal\nurdpc: \n");  // only the prefix: the line before
    CHECK(last_log_line(p) == "real");
    write_text(p, "one\r\ntwo\r\n\r\n");
    CHECK(last_log_line(p) == "two");
    write_text(p, "urdpc: TLS: bad certificate\n");
    CHECK(last_log_line(p) == "TLS: bad certificate");
    // long lines cut, control characters and bad UTF-8 made harmless
    write_text(p, std::string(10000, 'x') + "\n" + std::string(500, 'y') + "\n");
    CHECK(last_log_line(p) == std::string(300, 'y') + "...");
    write_text(p, "a\x01" "b\xff\xc3\xa9\xe2\x82\n");
    CHECK(last_log_line(p) == "a b?\xc3\xa9??");
    const std::string l = last_log_line(p);
    CHECK(parse_json(to_json(Json::string(l))));
}

#if !defined(_WIN32)
void test_posix_launcher()
{
    const std::string dir = tmpdir("launch");
    PosixLauncher sh("/bin/sh");
    std::string error;
    auto wait_end = [&](int64_t h) -> std::optional<int> {
        for (int i = 0; i < 500; i++) {
            for (const auto& e : sh.reap())
                if (e.handle == h)
                    return e.code;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::nullopt;
    };
    // exit code, output and error to the log, no password passed on
    ::setenv("URDPC_PASSWORD", "secret", 1);
    auto h = sh.start({"-c", "echo out; echo \"err ${URDPC_PASSWORD:-none}\" >&2; read x; echo \"in[$x]\"; exit 3"},
                      dir + "/logs/a.log", &error);
    ::unsetenv("URDPC_PASSWORD");
    CHECK(h.has_value());
    CHECK(wait_end(*h) == 3);
    CHECK(read_file(dir + "/logs/a.log", 1000) == "out\nerr none\nin[]\n");
    // the session learns where to write its phase: next to its log
    h = sh.start({"-c", "echo \"$URDPC_PHASE_FILE\""}, dir + "/logs/p.log", &error);
    CHECK(h.has_value() && wait_end(*h) == 0);
    CHECK(read_file(dir + "/logs/p.log", 1000) == phase_file_for_log(dir + "/logs/p.log") + "\n");
    // stopped: SIGTERM, reported once
    h = sh.start({"-c", "sleep 30"}, dir + "/b.log", &error);
    CHECK(h.has_value());
    CHECK(sh.reap().empty());
    sh.stop(*h);
    CHECK(wait_end(*h) == -1);
    CHECK(sh.reap().empty());
    // its own session: it is not in our process group
    // (a group leader of its own; the session id where ps shows it)
#if defined(__linux__)
    const char* ids = "ps -o pgid= -p $$ > \"$0\"; ps -o sid= -p $$ >> \"$0\"";
#else
    const char* ids = "ps -o pgid= -p $$ > \"$0\"";
#endif
    h = sh.start({"-c", ids, dir + "/ids"}, dir + "/c.log", &error);
    CHECK(h && wait_end(*h) == 0);
    {
        std::ifstream in(dir + "/ids");
        long pgid = 0;
        in >> pgid;
        CHECK(pgid == *h && pgid != ::getpgrp());
#if defined(__linux__)
        long sid = 0;
        in >> sid;
        CHECK(sid == *h);
#endif
    }
    // stop() of a handle it did not start does nothing
    sh.stop(::getpid());
    // a program that is not there
    PosixLauncher none(dir + "/no-such-program");
    error.clear();
    const auto n = none.start({}, dir + "/n.log", &error);
    if (n) {
        // glibc reports a failed exec as exit status 127 (other values under
        // valgrind, which forks itself): a failure either way
        std::optional<int> code;
        for (int i = 0; i < 500 && !code; i++) {
            for (const auto& e : none.reap())
                code = e.code;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(code && *code != 0);
    } else {
        CHECK(!error.empty());
    }
    // the path of this program
    const std::string self = self_path();
    CHECK(!self.empty() && fs::exists(self) && self.find("test_manager") != std::string::npos);
}

// A session opened again: the manager from Finder, Spotlight or the open
// command; not from the Dock (the session's own icon) or another session.
// The manager asks a session to the front (Linux): only one listening, the
// token through the file, the signal to its handler (not the default end)
void test_raise_request()
{
    const fs::path d = tmpdir("raise");
    fs::create_directories(d);
    // none listening: no file, no signal
    CHECK(!request_raise(d.string(), ::getpid(), "t0"));
    CHECK(quit_signals::start());
    std::atomic<int> asked{0};
    quit_signals::set_raise_handler([&asked] { asked++; });
    {
        RaiseListener l;
        CHECK(l.start(d.string()));
        CHECK(fs::exists(d / ("raise-" + std::to_string(::getpid()))));
        CHECK(request_raise(d.string(), ::getpid(), "token-1"));
        for (int i = 0; i < 200 && asked.load() == 0; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK_EQ(asked.load(), 1);
        CHECK(l.take() == "token-1");
        CHECK(l.take().empty());  // taken
        // X11: no token, still asked
        CHECK(request_raise(d.string(), ::getpid(), ""));
        CHECK(l.take().empty());
    }
    // the listener gone: its file too
    CHECK(!fs::exists(d / ("raise-" + std::to_string(::getpid()))));
    CHECK(!request_raise(d.string(), ::getpid(), "t2"));
    quit_signals::set_raise_handler(nullptr);
}

void test_reopen_starts_manager()
{
    const std::string own = "org.unreal-rdp.urdpc";
    CHECK(reopen_starts_manager("com.apple.finder", own));
    CHECK(reopen_starts_manager("com.apple.Spotlight", own));
    CHECK(reopen_starts_manager("", own));
    CHECK(!reopen_starts_manager("com.apple.dock", own));
    CHECK(!reopen_starts_manager(own, own));
}
#else
// The Windows launcher on this test program itself, as the child
// (child_main: "child-io", "child-phase", "child-args", "child-window", "child-sleep").
const char* g_self = nullptr;

int child_main(int argc, char** argv)
{
    const std::string mode = argv[1];
    _setmode(1, 0x8000);  // _O_BINARY: "\n" as sent, as the log is read back
    _setmode(2, 0x8000);
    if (mode == "child-io") {
        std::printf("out\n");
        std::fflush(stdout);
        const char* pw = std::getenv("URDPC_PASSWORD");
        std::fprintf(stderr, "err %s\n", pw && *pw ? pw : "none");
        std::fflush(stderr);
        char line[64] = {};
        const bool got = std::fgets(line, sizeof line, stdin) != nullptr;
        std::printf("in[%s]\n", got ? line : "");
        return 3;
    }
    if (mode == "child-phase") {
        const char* f = std::getenv("URDPC_PHASE_FILE");
        std::printf("%s\n", f ? f : "none");
        return 0;
    }
    if (mode == "child-args") {
        // UTF-8 as the client reads them (SDL's argv), also where the
        // manifest's UTF-8 code page is not honoured (before Windows 10 1903)
        const std::vector<std::string> a = args_utf8(argc, argv);
        for (size_t i = 2; i < a.size(); i++)
            std::printf("<%s>\n", a[i].c_str());
        return 0;
    }
    if (mode == "child-window") {
        // a window that ends the process cleanly when closed
        WNDCLASSW wc{};
        wc.lpfnWndProc = [](HWND w, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
            if (m == WM_CLOSE) {
                std::printf("closed\n");
                std::fflush(stdout);
                DestroyWindow(w);
                return 0;
            }
            if (m == WM_DESTROY) {
                PostQuitMessage(7);
                return 0;
            }
            return DefWindowProcW(w, m, wp, lp);
        };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"urdpc-test-child";
        RegisterClassW(&wc);
        HWND w = CreateWindowExW(0, wc.lpszClassName, L"child", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr,
                                 nullptr, wc.hInstance, nullptr);
        ShowWindow(w, SW_SHOWNOACTIVATE);
        std::printf("window\n");
        std::fflush(stdout);
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
            DispatchMessageW(&msg);
        return static_cast<int>(msg.wParam);
    }
    Sleep(30000);  // child-sleep
    return 0;
}

void test_windows_launcher()
{
    const std::string dir = tmpdir("launch");
    WinLauncher l(g_self);
    std::string error;
    auto wait_end = [&](int64_t h) -> std::optional<int> {
        for (int i = 0; i < 1000; i++) {
            for (const auto& e : l.reap())
                if (e.handle == h)
                    return e.code;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::nullopt;
    };
    // exit code, output and error to the log, input from NUL, no password passed on
    _putenv_s("URDPC_PASSWORD", "secret");
    auto h = l.start({"child-io"}, dir + "/logs/a.log", &error);
    _putenv_s("URDPC_PASSWORD", "");
    CHECK(h.has_value());
    CHECK(h && wait_end(*h) == 3);
    CHECK(read_file(dir + "/logs/a.log", 1000) == "out\nerr none\nin[]\n");
    // the session learns where to write its phase: next to its log
    h = l.start({"child-phase"}, dir + "/logs/p.log", &error);
    CHECK(h && wait_end(*h) == 0);
    CHECK(read_file(dir + "/logs/p.log", 1000) == phase_file_for_log(dir + "/logs/p.log") + "\n");
    // arguments arrive as given
    const std::vector<std::string> args = {"a b", "\"q\"", "back\\", "C:\\with space\\", "x\\\"y", "", "plain", "t\tab", "\xc3\xa9"};
    std::vector<std::string> with = {"child-args"};
    with.insert(with.end(), args.begin(), args.end());
    h = l.start(with, dir + "/args.log", &error);
    CHECK(h && wait_end(*h) == 0);
    std::string want;
    for (const auto& a : args)
        want += "<" + a + ">\n";
    CHECK(read_file(dir + "/args.log", 1000) == want);
    // stopped with a window: closed, it ends by itself. Only where there are
    // windows to find: an interactive window station (a service's, as an
    // ssh session's, keeps a child's windows out of reach)
    USEROBJECTFLAGS uf{};
    const bool interactive = GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &uf, sizeof uf, nullptr) &&
                             (uf.dwFlags & WSF_VISIBLE);
    if (!interactive)
        std::printf("launcher: no interactive window station, the window close not tried\n");
    h = interactive ? l.start({"child-window"}, dir + "/w.log", &error) : std::nullopt;
    if (interactive) {
        CHECK(h.has_value());
        for (int i = 0; i < 500 && read_file(dir + "/w.log", 100) != "window\n"; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(l.reap().empty());
        if (h)
            l.stop(*h);
        CHECK(h && wait_end(*h) == 7);
        CHECK(read_file(dir + "/w.log", 100) == "window\nclosed\n");
    }
    // stopped without one: ended, reported as killed, once
    h = l.start({"child-sleep"}, dir + "/s.log", &error);
    CHECK(h.has_value());
    l.stop(*h);
    CHECK(h && wait_end(*h) == -1);
    CHECK(l.reap().empty());
    // stop() of a process it did not start does nothing
    l.stop(static_cast<int64_t>(GetCurrentProcessId()));
    // a program that is not there
    WinLauncher none(dir + "/no-such-program.exe");
    error.clear();
    CHECK(!none.start({}, dir + "/n.log", &error) && !error.empty());
    // the path of this program
    const std::string self = self_path();
    CHECK(!self.empty() && fs::exists(fs::u8path(self)) && self.find("test_manager") != std::string::npos);
    CHECK(quote_windows_arg("") == "\"\"");
    CHECK(quote_windows_arg("a\\b") == "a\\b");
}
#endif

}  // namespace

// One manager: a second lock fails while the first is held, telling its
// holder's pid; once let go, it is taken.
void test_manager_lock()
{
    const std::string path = tmpdir("lock") + "/sub/manager.lock";
    auto first = std::make_unique<ManagerLock>();
    int64_t holder = -1;
    CHECK(first->take(path, &holder));
    CHECK_EQ(holder, 0);
    ManagerLock second;
    CHECK(!second.take(path, &holder));
    CHECK_EQ(holder, static_cast<int64_t>(::getpid()));
    first.reset();
    CHECK(second.take(path, &holder));
    CHECK_EQ(holder, 0);
#if !defined(_WIN32)
    // a file that cannot be made: not locked, the manager still runs
    ManagerLock none;
    CHECK(none.take("/dev/null/manager.lock", &holder));
#endif
}

int main(int argc, char** argv)
{
#if defined(_WIN32)
    g_self = argv[0];
    if (argc >= 2 && std::strncmp(argv[1], "child-", 6) == 0)
        return child_main(argc, argv);
#else
    (void)argc;
    (void)argv;
#endif
    test_json();
    test_json_strings();
    test_json_numbers_and_structure();
    test_profiles();
    test_profile_args();
    test_manager();
    test_session_registry();
    test_manager_adopts();
    test_advanced_settings();
    test_copy_name();
    test_manager_duplicate();
    test_manager_broken_file();
    test_clean_utf8();
    test_last_log_line();
#if !defined(_WIN32)
    test_posix_launcher();
    test_reopen_starts_manager();
#else
    test_windows_launcher();
#endif
    test_manager_lock();
#if !defined(_WIN32)
    test_raise_request();  // last: the signals' thread blocks SIGTERM for children started after it
#endif
    std::error_code ec;
    fs::remove_all(fs::temp_directory_path() / ("urdpc-test-manager-" + std::to_string(::getpid())), ec);
    return test::result();
}
