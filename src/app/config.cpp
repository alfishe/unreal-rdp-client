// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/config.h"
#include "app/utf8_env.h"

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace urdpc {

namespace {

std::string trim(const std::string& s)
{
    const auto b = s.find_first_not_of(" \t\r");
    if (b == std::string::npos)
        return {};
    const auto e = s.find_last_not_of(" \t\r");
    return s.substr(b, e - b + 1);
}

std::optional<bool> parse_bool(const std::string& v)
{
    if (v == "true" || v == "yes" || v == "on" || v == "1")
        return true;
    if (v == "false" || v == "no" || v == "off" || v == "0")
        return false;
    return std::nullopt;
}

std::string env(const char* name)
{
    return env_utf8(name).value_or("");
}

}  // namespace

std::string config_dir()
{
    if (const std::string d = env("URDPC_CONFIG_DIR"); !d.empty())
        return d;
#if defined(_WIN32)
    return env("APPDATA") + "\\urdpc";
#elif defined(__APPLE__)
    return env("HOME") + "/Library/Application Support/urdpc";
#else
    if (const std::string x = env("XDG_CONFIG_HOME"); !x.empty())
        return x + "/urdpc";
    return env("HOME") + "/.config/urdpc";
#endif
}

Settings parse_settings(const std::string& text, std::vector<std::string>* warnings)
{
    Settings s;
    std::istringstream in(text);
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        n++;
        line = trim(line.substr(0, line.find('#')));
        if (line.empty())
            continue;
        const auto eq = line.find('=');
        const std::string key = trim(line.substr(0, eq));
        const std::string value = eq == std::string::npos ? "" : trim(line.substr(eq + 1));
        if (key == "trust-any-certificate") {
            if (const auto b = parse_bool(value))
                s.trust_any_certificate = b;
            else if (warnings)
                warnings->push_back("line " + std::to_string(n) + ": " + key + " wants true or false");
        } else if (warnings) {
            warnings->push_back("line " + std::to_string(n) + ": unknown setting '" + key + "'");
        }
    }
    return s;
}

Settings load_settings(const std::string& path, std::vector<std::string>* warnings)
{
    std::ifstream in(path);
    if (!in)
        return {};
    std::stringstream text;
    text << in.rdbuf();
    return parse_settings(text.str(), warnings);
}

}  // namespace urdpc
