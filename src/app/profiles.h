// SPDX-License-Identifier: GPL-3.0-or-later
// Saved connections ("profiles") of the connection manager.
//
// File profiles.json in config_dir():
//   {"view": "icons" | "list",
//    "profiles": [{"id", "name", "host", "port", "user", "domain", "width",
//                  "height", "fullscreen", "audio", "clipboard",
//                  "remote_resize", "trust_any_cert"}, ...]}
// Passwords are not in it: they are the remembered logins of the server
// (CredentialStore, by host and port). A connection runs as its own urdpc
// process with the profile's command line (profile_args).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/json.h"

namespace urdpc {

struct Profile
{
    std::string id;    // stable, unique in the list
    std::string name;  // shown; empty: the host
    std::string host;
    uint16_t port = 3389;
    std::string user;
    std::string domain;
    int width = 0;  // window size in points; 0: a default
    int height = 0;
    bool fullscreen = false;
    bool audio = true;
    bool clipboard = true;
    bool remote_resize = true;
    std::optional<bool> trust_any_cert;  // unset: the settings file decides
    // the advanced settings by key (advanced_settings()); one not here is
    // urdpc's default
    std::map<std::string, std::string> advanced;

    std::string title() const { return name.empty() ? host : name; }
    bool operator==(const Profile&) const = default;
};

struct ProfileList
{
    std::string view = "icons";
    std::vector<Profile> profiles;

    const Profile* find(const std::string& id) const;
    // an id no profile has
    std::string new_id() const;
};

// An advanced setting of a profile: an option of urdpc (app/options.cpp
// has their meaning and limits), shown in the settings' Advanced tab. Its
// value is text:
//   Choice   one of choices, the option's argument
//   Number   an integer in min..max, or "auto" where auto_ok; the argument
//   Switch   "on" or "off": on_flag or off_flag (a null flag: that side is
//            the default and not offered)
//   Codecs   the sound formats, comma separated (--audio-codecs)
struct AdvancedSetting
{
    enum class Kind { Choice, Number, Switch, Codecs };
    const char* key;
    const char* group;  // the heading it is shown under
    const char* label;
    const char* hint;   // shown under it; says the default
    Kind kind;
    const char* flag = nullptr;  // Choice, Number, Codecs: FLAG VALUE
    const char* on_flag = nullptr;
    const char* off_flag = nullptr;
    std::vector<std::pair<std::string, std::string>> choices;  // value, label
    int min = 0;
    int max = 0;
    bool auto_ok = false;
};

const std::vector<AdvancedSetting>& advanced_settings();
// The table for the page (labels, kinds, limits)
Json advanced_settings_json();
// The urdpc arguments of one setting; empty for an unknown key or a bad value
std::vector<std::string> advanced_args(const std::string& key, const std::string& value);

constexpr size_t kMaxProfiles = 1000;
constexpr size_t kMaxProfilesFileBytes = 1u << 20;

Json profile_to_json(const Profile& p);
// Checks every field (see the limits in profiles.cpp); *error says what is
// wrong, for the user. Missing fields take the defaults.
std::optional<Profile> profile_from_json(const Json& j, std::string* error);

Json profiles_to_json(const ProfileList& l);
// Bad profiles are skipped with a warning each; a file that is not JSON at
// all gives nullopt.
std::optional<ProfileList> profiles_from_json(const Json& j, std::vector<std::string>* warnings);

// A missing file gives an empty list; nullopt only for an unreadable or
// broken file (which is then left alone, not overwritten).
std::optional<ProfileList> load_profiles(const std::string& path, std::vector<std::string>* warnings);
bool save_profiles(const std::string& path, const ProfileList& l);

// The urdpc command line of a connection, without the program name
std::vector<std::string> profile_args(const Profile& p);

}  // namespace urdpc
