// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/profiles.h"

#include <filesystem>
#include <set>

#include "app/options.h"
#include "app/private_file.h"
#include "proto/audio_codec.h"

namespace urdpc {

namespace {

constexpr size_t kMaxName = 128;
constexpr size_t kMaxHost = 253;  // a DNS name
constexpr size_t kMaxUser = 256;
constexpr int kMinSize = 100;  // as -s takes it
constexpr int kMaxSize = 16384;

bool has_control(const std::string& s)
{
    for (const char c : s)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f)
            return true;
    return false;
}

// a host name or an IPv4 address; no spaces, no ':' (the port is its own
// field), and no leading '-' that urdpc would take for an option
bool good_host(const std::string& h)
{
    if (h.empty() || h.size() > kMaxHost || h[0] == '-')
        return false;
    for (const char c : h) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u == 0x7f || c == ':' || c == '/' || c == '\\' || c == '@')
            return false;
    }
    return true;
}

using Kind = AdvancedSetting::Kind;

std::vector<AdvancedSetting> make_advanced()
{
    std::vector<AdvancedSetting> v;
    auto add = [&](AdvancedSetting s) { v.push_back(std::move(s)); };
    // video
    add({"quality", "Video", "Quality",
         "Full colour comes as AVC444 or AVC444v2, as the server chooses (unreal-rdp: --avc444 v1|v2). "
         "Default: ultimate.",
         Kind::Choice, "--quality", nullptr, nullptr,
         {{"ultimate", "Ultimate: full colour 4:4:4 (AVC444), PCM sound"},
          {"high", "High: 4:2:0 (AVC420), compressed sound"}}});
    add({"refresh", "Video", "Frame rate",
         "The refresh rate asked for the remote monitor, Hz (unreal-rdp servers). Default: auto, this display's.",
         Kind::Number, "--refresh", nullptr, nullptr, {}, 1, 999, true});
    add({"decoder", "Video", "Decoder", "Default: auto, the hardware one where there is one.", Kind::Choice,
         "--decoder", nullptr, nullptr,
         {{"auto", "Auto"}, {"hw", "Hardware"}, {"sw", "Software (CPU)"}, {"sw-c", "Software without SIMD"}}});
    add({"decode_threads", "Video", "Decoding threads",
         "Surfaces decoded side by side; 0: on the network thread. Default: auto, up to 4.", Kind::Number,
         "--decode-threads", nullptr, nullptr, {}, 0, 64, true});
    add({"video_range", "Video", "Video range", "How to read the video's values. Default: auto, the stream's tag.",
         Kind::Choice, "--video-range", nullptr, nullptr,
         {{"auto", "Auto"}, {"full", "Full"}, {"limited", "Limited"}}});
    // display
    add({"presenter", "Display", "Presenter",
         "Default: native, the platform's best way. Layers: the system compositor; render: the GPU; "
         "SDL: SDL's renderer.",
         Kind::Choice, "--presenter", nullptr, nullptr,
         {{"native", "Native"}, {"layers", "Layers"}, {"render", "Render"}, {"sdl", "SDL"}}});
    add({"vsync", "Display", "Vertical sync",
         "In step with the display refresh; off: at once (less latency, tearing). Default: on.", Kind::Switch,
         nullptr, "--vsync", "--no-vsync", {}});
    add({"present_pace", "Display", "One picture per refresh",
         "Off: every picture as it comes, even faster than the display. Default: on.", Kind::Switch, nullptr,
         nullptr, "--no-present-pace", {}});
    add({"stretch", "Display", "Stretch", "Fill the window ignoring the aspect ratio. Default: off.", Kind::Switch,
         nullptr, "--stretch", nullptr, {}});
    add({"integer_scale", "Display", "Integer scaling",
         "The desktop at a whole number of pixels only, black around it. Default: off.", Kind::Switch, nullptr,
         "--integer-scale", nullptr, {}});
    add({"scale_filter", "Display", "Enlarged surfaces",
         "Surfaces the server shows larger than they are. Sharp: nearest with even pixels at any scale. "
         "Default: nearest.",
         Kind::Choice, "--scale-filter", nullptr, nullptr,
         {{"nearest", "Nearest pixel"}, {"sharp", "Sharp"}, {"linear", "Smooth"}}});
    add({"window_filter", "Display", "Desktop in the window", "The desktop scaled up to the window. Default: smooth.",
         Kind::Choice, "--window-filter", nullptr, nullptr,
         {{"nearest", "Nearest pixel"}, {"sharp", "Sharp"}, {"linear", "Smooth"}}});
    // sound
    add({"audio_codecs", "Sound", "Sound formats", "Offered to the server, which picks. Default: as the quality has it.",
         Kind::Codecs, "--audio-codecs", nullptr, nullptr, {}});
    add({"av_sync", "Sound", "Pictures with their sound",
         "Each picture waits for its sound (~50 ms more delay). Default: off, shown as soon as decoded.",
         Kind::Switch, nullptr, "--av-sync", "--no-av-sync", {}});
    add({"audio_latency", "Sound", "Output delay, ms",
         "Delay the system does not report (Bluetooth...), -500..500. Default: 0.", Kind::Number, "--audio-latency",
         nullptr, nullptr, {}, -500, 500});
    add({"audio_prebuffer", "Sound", "Prebuffer, ms", "Sound collected before playing starts, 10..500. Default: 40.",
         Kind::Number, "--audio-prebuffer", nullptr, nullptr, {}, 10, 500});
    add({"audio_max", "Sound", "Most queued, ms",
         "More than this (after a burst) is dropped back to the prebuffer, 20..1000. Default: 60.", Kind::Number,
         "--audio-max", nullptr, nullptr, {}, 20, 1000});
    add({"audio_device_frames", "Sound", "Output buffer, frames",
         "16..8192; 0: the system's default. Default: 256.", Kind::Number, "--audio-device-frames", nullptr, nullptr,
         {}, 0, 8192});
    // feedback to the server
    add({"qoe", "Feedback", "Frame timing to the server",
         "Tell the server how long frames take here (QoE acknowledgements). Default: on.", Kind::Switch, nullptr,
         nullptr, "--no-qoe", {}});
    add({"ack_on_present", "Feedback", "Acknowledge when shown",
         "Acknowledge frames once shown, not once decoded. Default: off.", Kind::Switch, nullptr,
         "--ack-on-present", nullptr, {}});
    // diagnostics
    add({"stats", "Diagnostics", "Statistics in the log",
         "Each second a line of frame rate, decoding, presenting and sound figures in the connection's log. "
         "Default: off.",
         Kind::Switch, nullptr, "--stats", nullptr, {}});
    return v;
}

const AdvancedSetting* find_advanced(const std::string& key)
{
    for (const auto& s : advanced_settings())
        if (key == s.key)
            return &s;
    return nullptr;
}

// the arguments, unchecked
std::vector<std::string> raw_args(const AdvancedSetting& s, const std::string& value)
{
    switch (s.kind) {
    case Kind::Switch: {
        const char* f = value == "on" ? s.on_flag : value == "off" ? s.off_flag : nullptr;
        if (!f)
            return {};
        return {f};
    }
    case Kind::Choice: {
        for (const auto& c : s.choices)
            if (c.first == value)
                return {s.flag, value};
        return {};
    }
    case Kind::Number: {
        if (value == "auto")
            return s.auto_ok ? std::vector<std::string>{s.flag, value} : std::vector<std::string>{};
        // digits with an optional '-': no spaces, no '+', no leading zeros
        // beyond "0" itself, within the limits
        size_t i = value.size() > 1 && value[0] == '-' ? 1 : 0;
        if (i == value.size() || value.size() > 6 || (value[i] == '0' && value.size() > i + 1))
            return {};
        for (size_t k = i; k < value.size(); k++)
            if (value[k] < '0' || value[k] > '9')
                return {};
        const int n = std::stoi(value);
        if (n < s.min || n > s.max || (i && n == 0))
            return {};
        return {s.flag, value};
    }
    case Kind::Codecs: {
        const auto l = parse_audio_codecs(value);
        if (value.empty() || !l || l->empty())
            return {};
        return {s.flag, value};
    }
    }
    return {};
}

}  // namespace

const std::vector<AdvancedSetting>& advanced_settings()
{
    static const std::vector<AdvancedSetting> v = make_advanced();
    return v;
}

std::vector<std::string> advanced_args(const std::string& key, const std::string& value)
{
    const AdvancedSetting* s = find_advanced(key);
    if (!s)
        return {};
    auto a = raw_args(*s, value);
    if (a.empty())
        return a;
    // and urdpc takes them (its own limits, e.g. the device frames' 1..15 gap)
    std::vector<const char*> argv{"urdpc"};
    for (const auto& x : a)
        argv.push_back(x.c_str());
    argv.push_back("host.example");
    Options o;
    if (!parse_options(static_cast<int>(argv.size()), argv.data(), &o))
        return {};
    return a;
}

Json advanced_settings_json()
{
    Json arr = Json::array();
    for (const auto& s : advanced_settings()) {
        Json j = Json::object();
        j.set("key", Json::string(s.key));
        j.set("group", Json::string(s.group));
        j.set("label", Json::string(s.label));
        j.set("hint", Json::string(s.hint));
        const char* kind = s.kind == Kind::Choice   ? "choice"
                           : s.kind == Kind::Number ? "number"
                           : s.kind == Kind::Switch ? "switch"
                                                    : "codecs";
        j.set("kind", Json::string(kind));
        Json choices = Json::array();
        if (s.kind == Kind::Switch) {
            if (s.on_flag)
                choices.items.push_back(Json::string("on"));
            if (s.off_flag)
                choices.items.push_back(Json::string("off"));
        } else if (s.kind == Kind::Codecs) {
            for (const AudioCodec c : kAllAudioCodecs)
                choices.items.push_back(Json::string(audio_codec_name(c)));
        } else {
            for (const auto& c : s.choices) {
                Json o = Json::array();
                o.items.push_back(Json::string(c.first));
                o.items.push_back(Json::string(c.second));
                choices.items.push_back(std::move(o));
            }
        }
        j.set("choices", std::move(choices));
        if (s.kind == Kind::Number) {
            j.set("min", Json::integer(s.min));
            j.set("max", Json::integer(s.max));
            j.set("auto", Json::boolean(s.auto_ok));
        }
        arr.items.push_back(std::move(j));
    }
    return arr;
}

const Profile* ProfileList::find(const std::string& id) const
{
    for (const auto& p : profiles)
        if (p.id == id)
            return &p;
    return nullptr;
}

std::string ProfileList::new_id() const
{
    std::set<std::string> used;
    for (const auto& p : profiles)
        used.insert(p.id);
    for (size_t n = profiles.size() + 1;; n++) {
        std::string id = "p" + std::to_string(n);
        if (!used.count(id))
            return id;
    }
}

Json profile_to_json(const Profile& p)
{
    Json j = Json::object();
    j.set("id", Json::string(p.id));
    j.set("name", Json::string(p.name));
    j.set("host", Json::string(p.host));
    j.set("port", Json::integer(p.port));
    j.set("user", Json::string(p.user));
    j.set("domain", Json::string(p.domain));
    j.set("width", Json::integer(p.width));
    j.set("height", Json::integer(p.height));
    j.set("fullscreen", Json::boolean(p.fullscreen));
    j.set("audio", Json::boolean(p.audio));
    j.set("clipboard", Json::boolean(p.clipboard));
    j.set("remote_resize", Json::boolean(p.remote_resize));
    j.set("trust_any_cert", p.trust_any_cert ? Json::boolean(*p.trust_any_cert) : Json{});
    Json adv = Json::object();
    for (const auto& [k, v] : p.advanced)
        adv.set(k, Json::string(v));
    j.set("advanced", std::move(adv));
    return j;
}

std::optional<Profile> profile_from_json(const Json& j, std::string* error)
{
    auto fail = [&](const char* why) -> std::optional<Profile> {
        if (error)
            *error = why;
        return std::nullopt;
    };
    if (j.type != Json::Type::Object)
        return fail("not an object");
    // a field of the wrong type is an error, not a default
    for (const char* k : {"id", "name", "host", "user", "domain"})
        if (const Json* v = j.get(k); v && v->type != Json::Type::String)
            return fail("a text field holds something else");
    for (const char* k : {"port", "width", "height"})
        if (const Json* v = j.get(k); v && v->type != Json::Type::Int)
            return fail("a number field holds something else");
    for (const char* k : {"fullscreen", "audio", "clipboard", "remote_resize"})
        if (const Json* v = j.get(k); v && v->type != Json::Type::Bool)
            return fail("a switch holds something else");
    Profile p;
    p.id = j.str("id");
    p.name = j.str("name");
    p.host = j.str("host");
    p.user = j.str("user");
    p.domain = j.str("domain");
    // ids name the log files: letters, digits, '-' and '_' only
    if (p.id.empty() || p.id.size() > 64 ||
        p.id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
        return fail("bad id");
    if (p.name.size() > kMaxName || has_control(p.name))
        return fail("The name is too long or has control characters.");
    if (!good_host(p.host))
        return fail("Enter a host name or address, without spaces, ':' or a leading '-'.");
    if (p.user.size() > kMaxUser || has_control(p.user) || p.domain.size() > kMaxUser || has_control(p.domain))
        return fail("The user name or domain is too long or has control characters.");
    const int64_t port = j.num("port").value_or(3389);
    if (port < 1 || port > 65535)
        return fail("The port is a number from 1 to 65535.");
    p.port = static_cast<uint16_t>(port);
    const int64_t w = j.num("width").value_or(0);
    const int64_t h = j.num("height").value_or(0);
    const bool none = w == 0 && h == 0;
    if (!none && (w < kMinSize || w > kMaxSize || h < kMinSize || h > kMaxSize))
        return fail("The window size is 100 to 16384 points each way, or 0 by 0 for the default.");
    p.width = static_cast<int>(w);
    p.height = static_cast<int>(h);
    p.fullscreen = j.flag("fullscreen", false);
    p.audio = j.flag("audio", true);
    p.clipboard = j.flag("clipboard", true);
    p.remote_resize = j.flag("remote_resize", true);
    if (const Json* t = j.get("trust_any_cert")) {
        if (t->type == Json::Type::Bool)
            p.trust_any_cert = t->b;
        else if (t->type != Json::Type::Null)
            return fail("a switch holds something else");
    }
    if (const Json* a = j.get("advanced")) {
        if (a->type != Json::Type::Object)
            return fail("the advanced settings are not an object");
        for (const auto& [k, v] : a->fields) {
            if (v.type != Json::Type::String)
                return fail("an advanced setting holds something else");
            if (!find_advanced(k))
                return fail("an unknown advanced setting");
            if (v.s.empty())
                continue;  // the default
            if (advanced_args(k, v.s).empty()) {
                if (error)
                    *error = std::string("The value of \"") + find_advanced(k)->label + "\" is not valid.";
                return std::nullopt;
            }
            p.advanced[k] = v.s;
        }
    }
    return p;
}

Json profiles_to_json(const ProfileList& l)
{
    Json j = Json::object();
    j.set("view", Json::string(l.view));
    Json arr = Json::array();
    for (const auto& p : l.profiles)
        arr.items.push_back(profile_to_json(p));
    j.set("profiles", std::move(arr));
    return j;
}

std::optional<ProfileList> profiles_from_json(const Json& j, std::vector<std::string>* warnings)
{
    if (j.type != Json::Type::Object)
        return std::nullopt;
    ProfileList l;
    const std::string view = j.str("view", "icons");
    l.view = view == "list" ? "list" : "icons";
    const Json* arr = j.get("profiles");
    if (arr && arr->type != Json::Type::Array)
        return std::nullopt;
    if (!arr)
        return l;
    std::set<std::string> ids;
    for (size_t k = 0; k < arr->items.size(); k++) {
        std::string why;
        auto p = profile_from_json(arr->items[k], &why);
        if (p && !ids.insert(p->id).second)
            p.reset(), why = "an id used twice";
        if (p && l.profiles.size() >= kMaxProfiles)
            p.reset(), why = "too many profiles";
        if (!p) {
            if (warnings)
                warnings->push_back("profile " + std::to_string(k + 1) + " skipped: " + why);
            continue;
        }
        l.profiles.push_back(std::move(*p));
    }
    return l;
}

std::optional<ProfileList> load_profiles(const std::string& path, std::vector<std::string>* warnings)
{
    std::error_code ec;
    if (!std::filesystem::exists(path, ec))
        return ProfileList{};
    const auto text = read_file(path, kMaxProfilesFileBytes);
    if (!text)
        return std::nullopt;
    const auto j = parse_json(*text);
    if (!j)
        return std::nullopt;
    return profiles_from_json(*j, warnings);
}

bool save_profiles(const std::string& path, const ProfileList& l)
{
    return write_private_file(path, to_json(profiles_to_json(l)) + "\n");
}

std::vector<std::string> profile_args(const Profile& p)
{
    std::vector<std::string> a;
    if (!p.user.empty())
        a.insert(a.end(), {"-u", p.user});
    if (!p.domain.empty())
        a.insert(a.end(), {"-d", p.domain});
    if (p.width && p.height)
        a.insert(a.end(), {"-s", std::to_string(p.width) + "x" + std::to_string(p.height)});
    if (p.fullscreen)
        a.push_back("-f");
    if (!p.audio)
        a.push_back("--no-audio");
    if (!p.clipboard)
        a.push_back("--no-clipboard");
    if (!p.remote_resize)
        a.push_back("--no-resize");
    if (p.trust_any_cert)
        a.push_back(*p.trust_any_cert ? "--trust-any-cert" : "--verify-cert");
    // in the table's order, so the command line does not depend on the map
    for (const auto& s : advanced_settings())
        if (const auto it = p.advanced.find(s.key); it != p.advanced.end())
            for (auto& x : advanced_args(it->first, it->second))
                a.push_back(std::move(x));
    a.push_back(p.port == 3389 ? p.host : p.host + ":" + std::to_string(p.port));
    return a;
}

}  // namespace urdpc
