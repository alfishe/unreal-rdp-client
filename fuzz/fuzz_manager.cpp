// SPDX-License-Identifier: GPL-3.0-or-later
// The connection manager driven by any sequence of page messages (raw, or
// well-formed commands with fuzzed fields) and connections ending, with a
// launcher that starts nothing. Checks: every message to the page is JSON
// of a known type; the state agrees with the manager; the profiles file
// always reads back as the manager's list; a stop goes only to what runs.
#include <filesystem>
#include <set>
#include <string>
#include <unistd.h>

#include "app/manager.h"

using namespace urdpc;
namespace fs = std::filesystem;

#define MUST(c)               \
    do {                      \
        if (!(c))             \
            __builtin_trap(); \
    } while (0)

namespace {

struct Input
{
    const uint8_t* p;
    size_t n;
    bool empty() const { return n == 0; }
    uint8_t u8()
    {
        if (!n)
            return 0;
        n--;
        return *p++;
    }
    std::string str()
    {
        size_t len = u8() % 48;
        len = std::min(len, n);
        std::string s(reinterpret_cast<const char*>(p), len);
        p += len;
        n -= len;
        return s;
    }
};

class Launcher : public SessionLauncher
{
public:
    std::set<int64_t> live;
    std::vector<Ended> ending;
    int64_t next = 1;
    bool fail = false;
    std::optional<int64_t> start(const std::vector<std::string>& args, const std::string&, std::string* e) override
    {
        MUST(!args.empty() && args.back()[0] != '-');
        if (fail) {
            *e = "no";
            return std::nullopt;
        }
        live.insert(next);
        return next++;
    }
    void stop(int64_t h) override
    {
        MUST(live.count(h));
        live.erase(h);
        ending.push_back({h, -1});
    }
    std::vector<Ended> reap() override { return std::exchange(ending, {}); }
};

const char* const kIds[] = {"p1", "p2", "p3", "", "zz", "../x"};
const char* const kHosts[] = {"a.example", "B.example", "-x", "", "h h", "10.0.0.1", "a.example"};

std::string some_profile(Input& in)
{
    Json p = Json::object();
    const uint8_t mask = in.u8();
    p.set("id", Json::string(kIds[in.u8() % 6]));
    p.set("host", Json::string((mask & 1) ? in.str() : kHosts[in.u8() % 7]));
    if (mask & 2)
        p.set("port", Json::integer(static_cast<int64_t>(in.u8()) * 300 - 1000));
    if (mask & 4)
        p.set("name", Json::string(in.str()));
    if (mask & 8)
        p.set("user", Json::string(in.str()));
    if (mask & 16) {
        p.set("width", Json::integer(in.u8() * 70));
        p.set("height", Json::integer(in.u8() * 70));
    }
    if (mask & 32)
        p.set("audio", Json::boolean(in.u8() & 1));
    if (mask & 64)
        p.set("trust_any_cert", (in.u8() & 1) ? Json::boolean(true) : Json::string("x"));
    return to_json(p);
}

void check_out(const std::vector<std::string>& out, const Manager& m)
{
    for (const auto& s : out) {
        const auto j = parse_json(s);
        MUST(j && j->type == Json::Type::Object);
        const std::string type = j->str("type");
        MUST(type == "state" || type == "saved" || type == "form_error");
        if (type == "state") {
            const Json* arr = j->get("profiles");
            MUST(arr && arr->items.size() == m.profiles().profiles.size());
            for (const auto& p : arr->items)
                MUST(p.flag("running", false) == m.running(p.str("id")));
        }
        if (type == "form_error")
            MUST(!j->str("text").empty());
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    static const std::string dir =
        (fs::temp_directory_path() / ("urdpc-fuzz-manager-" + std::to_string(::getpid()))).string();
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const Manager::Paths paths{dir + "/profiles.json", dir + "/logins", dir + "/logs"};
    Input in{data, size};
    Launcher l;
    Manager m(paths, l);
    int steps = 0;
    while (!in.empty() && steps++ < 64) {
        std::vector<std::string> out;
        const std::string id = kIds[in.u8() % 6];
        switch (in.u8() % 9) {
        case 0: m.on_message(in.str(), &out); break;
        case 1: m.on_message(R"({"cmd":"connect","id":")" + id + "\"}", &out); break;
        case 2: m.on_message(R"({"cmd":"disconnect","id":")" + id + "\"}", &out); break;
        case 3: m.on_message(R"({"cmd":"delete","id":")" + id + "\"}", &out); break;
        case 4: {
            std::string msg = R"({"cmd":"save","profile":)" + some_profile(in);
            if (in.u8() & 1)
                msg += R"(,"password":)" + to_json(Json::string(in.str()));
            if (in.u8() & 1)
                msg += R"(,"forget_password":true)";
            m.on_message(msg + "}", &out);
            break;
        }
        case 5: m.on_message(std::string(R"({"cmd":"view","mode":")") + ((in.u8() & 1) ? "list" : "x") + "\"}", &out); break;
        case 6:
            // a connection ends by itself
            if (!l.live.empty()) {
                auto it = l.live.begin();
                std::advance(it, in.u8() % l.live.size());
                l.ending.push_back({*it, static_cast<int>(in.u8() % 3) - 1});
                l.live.erase(it);
            }
            m.tick(&out);
            break;
        case 7: l.fail = in.u8() & 1; break;
        case 8: m.on_message(R"({"cmd":"ready"})", &out); break;
        }
        check_out(out, m);
        // the file is the list
        const auto saved = load_profiles(paths.profiles, nullptr);
        MUST(saved && saved->profiles == m.profiles().profiles);
    }
    return 0;
}
