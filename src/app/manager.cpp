// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/manager.h"
#include "app/session_phase.h"

#include <algorithm>
#include <cstdio>
#include <fstream>

namespace urdpc {

std::string clean_utf8(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size();) {
        const auto u = static_cast<unsigned char>(s[i]);
        size_t more = 0;
        uint32_t cp = 0;
        if (u < 0x80) {
            out += u < 0x20 && u != '\t' ? ' ' : s[i];
            i++;
            continue;
        }
        if (u >= 0xC2 && u < 0xE0)
            more = 1, cp = u & 0x1F;
        else if (u >= 0xE0 && u < 0xF0)
            more = 2, cp = u & 0x0F;
        else if (u >= 0xF0 && u < 0xF5)
            more = 3, cp = u & 0x07;
        bool ok = more > 0;
        for (size_t k = 1; ok && k <= more; k++) {
            if (i + k >= s.size() || (static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80)
                ok = false;
            else
                cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        }
        if (ok && ((more == 2 && cp < 0x800) || (more == 3 && (cp < 0x10000 || cp > 0x10FFFF)) ||
                   (cp >= 0xD800 && cp < 0xE000)))
            ok = false;
        if (!ok) {
            out += '?';
            i++;
            continue;
        }
        out.append(s, i, more + 1);
        i += more + 1;
    }
    return out;
}

namespace {

std::string message(const char* type, Json body = Json::object())
{
    body.set("type", Json::string(type));
    return to_json(body);
}

}  // namespace

std::string last_log_line(const std::string& path)
{
    constexpr std::streamoff kTail = 4096;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size <= 0)
        return {};
    const std::streamoff from = size > kTail ? size - kTail : 0;
    in.seekg(from);
    std::string tail(static_cast<size_t>(size - from), '\0');
    in.read(tail.data(), static_cast<std::streamsize>(tail.size()));
    tail.resize(static_cast<size_t>(in.gcount()));
    // the last line with something on it
    size_t end = tail.size();
    while (end > 0) {
        while (end > 0 && (tail[end - 1] == '\n' || tail[end - 1] == '\r' || tail[end - 1] == ' '))
            end--;
        const size_t nl = tail.rfind('\n', end ? end - 1 : 0);
        const size_t start = nl == std::string::npos || end == 0 ? 0 : nl + 1;
        std::string line = tail.substr(start, end - start);
        if (line.rfind("urdpc: ", 0) == 0)
            line.erase(0, 7);
        else if (line == "urdpc:")  // the prefix alone, its space cut with the line's end
            line.clear();
        if (!line.empty()) {
            if (line.size() > 300)
                line = line.substr(0, 300) + "...";
            return clean_utf8(line);
        }
        if (start == 0)
            break;
        end = start;
    }
    return {};
}

Manager::Manager(Paths paths, SessionLauncher& launcher)
    : paths_(std::move(paths)), launcher_(launcher), store_(paths_.logins)
{
    std::vector<std::string> warnings;
    if (auto l = load_profiles(paths_.profiles, &warnings)) {
        list_ = std::move(*l);
    } else {
        writable_ = false;
        notice_ = "The saved connections (" + paths_.profiles +
                  ") could not be read. Nothing is saved until the file is fixed or removed.";
    }
    for (const auto& w : warnings)
        notice_ += (notice_.empty() ? "" : " ") + w + ".";
    notice_ = clean_utf8(notice_);
    scan();
}

bool Manager::running(const std::string& id) const
{
    return running_.count(id) > 0 || temporary_.count(id) > 0;
}

namespace {

constexpr const char* kTemporaryPrefix = "session:";

bool same_user(const std::string& a, const std::string& b)
{
    if (a.empty() || b.empty())
        return true;
    return CredentialStore::same_host(a, b);  // case does not matter either
}

}  // namespace

bool Manager::matches(const Profile& p, const SessionInfo& s) const
{
    return p.port == s.port && CredentialStore::same_host(p.host, s.host) && same_user(p.user, s.user);
}

bool Manager::scan()
{
    if (paths_.sessions.empty())
        return false;
    bool changed = false;
    const std::vector<SessionInfo> live = live_sessions(paths_.sessions);
    auto alive = [&](int64_t pid) {
        return std::any_of(live.begin(), live.end(), [&](const SessionInfo& s) { return s.pid == pid; });
    };
    // others that ended (ours are reaped)
    for (auto it = running_.begin(); it != running_.end();) {
        if (it->second.other && !alive(it->second.handle)) {
            it = running_.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    for (auto it = temporary_.begin(); it != temporary_.end();) {
        if (!alive(it->second.pid)) {
            it = temporary_.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    for (const SessionInfo& s : live) {
        const auto known = [&] {
            for (const auto& [id, r] : running_)
                if (r.handle == s.pid)
                    return true;
            return temporary_.count(kTemporaryPrefix + std::to_string(s.pid)) > 0;
        }();
        if (known)
            continue;
        // started for a profile (its phase file is that profile's), else to its server
        const Profile* to = nullptr;
        for (const auto& p : list_.profiles)
            if (!running_.count(p.id) && !s.phase_file.empty() &&
                s.phase_file == phase_file_for_log(log_path(p.id)) && matches(p, s))
                to = &p;
        for (size_t i = 0; !to && i < list_.profiles.size(); i++)
            if (!running_.count(list_.profiles[i].id) && matches(list_.profiles[i], s))
                to = &list_.profiles[i];
        if (to) {
            errors_.erase(to->id);
            running_[to->id] = Running{s.pid, false, {}, true, s.phase_file};
        } else {
            temporary_[kTemporaryPrefix + std::to_string(s.pid)] =
                Temporary{s.pid, s.host, s.port, s.user, s.phase_file, false, {}};
        }
        changed = true;
    }
    return changed;
}

std::string Manager::log_path(const std::string& id) const
{
    return paths_.logs + "/" + id + ".log";
}

bool Manager::server_shared(const Profile& p) const
{
    for (const auto& o : list_.profiles)
        if (o.id != p.id && o.port == p.port && CredentialStore::same_host(o.host, p.host))
            return true;
    return false;
}

bool Manager::persist()
{
    if (!writable_)
        return false;
    return save_profiles(paths_.profiles, list_);
}

std::string Manager::state() const
{
    Json j = Json::object();
    j.set("view", Json::string(list_.view));
    j.set("writable", Json::boolean(writable_));
    j.set("notice", Json::string(notice_));
    Json arr = Json::array();
    for (const auto& p : list_.profiles) {
        Json o = profile_to_json(p);
        o.set("running", Json::boolean(running(p.id)));
        // where the running connection is: "connecting" until it says more
        const auto r = running_.find(p.id);
        o.set("phase", Json::string(r == running_.end() ? ""
                                    : r->second.phase.empty() ? kPhaseConnecting : r->second.phase));
        const auto login = store_.find(p.host, p.port);
        o.set("has_password", Json::boolean(login && !login->password.empty()));
        const auto e = errors_.find(p.id);
        o.set("error", Json::string(e == errors_.end() ? "" : e->second));
        arr.items.push_back(std::move(o));
    }
    for (const auto& [id, t] : temporary_) {
        Profile p;
        p.id = id;
        p.host = t.host;
        p.port = t.port;
        p.user = t.user;
        Json o = profile_to_json(p);
        o.set("running", Json::boolean(true));
        o.set("temporary", Json::boolean(true));
        o.set("phase", Json::string(t.phase.empty() ? kPhaseConnecting : t.phase));
        o.set("has_password", Json::boolean(false));
        o.set("error", Json::string(""));
        arr.items.push_back(std::move(o));
    }
    j.set("profiles", std::move(arr));
    j.set("advanced_settings", advanced_settings_json());
    return message("state", std::move(j));
}

void Manager::on_message(const std::string& text, std::vector<std::string>* out)
{
    const auto msg = parse_json(text);
    if (!msg || msg->type != Json::Type::Object)
        return;
    const std::string cmd = msg->str("cmd");
    const std::string id = msg->str("id");
    if (cmd == "ready") {
        // nothing more
    } else if (cmd == "connect") {
        connect(id, out);
    } else if (cmd == "disconnect") {
        disconnect(id);
    } else if (cmd == "save") {
        save(*msg, out);
    } else if (cmd == "duplicate") {
        duplicate(id);
    } else if (cmd == "keep") {
        keep(id);
    } else if (cmd == "delete") {
        remove(id);
    } else if (cmd == "view") {
        const std::string mode = msg->str("mode");
        if (mode != "icons" && mode != "list")
            return;
        list_.view = mode;
        persist();
    } else {
        return;
    }
    out->push_back(state());
}

void Manager::connect(const std::string& id, std::vector<std::string>* /*out*/)
{
    if (const auto t = temporary_.find(id); t != temporary_.end()) {
        if (!t->second.stopping)
            launcher_.focus_other(t->second.pid);
        return;
    }
    const Profile* p = list_.find(id);
    if (!p)
        return;
    if (const auto r = running_.find(id); r != running_.end()) {
        if (r->second.stopping)
            return;
        if (r->second.other)
            launcher_.focus_other(r->second.handle);
        else
            launcher_.focus(r->second.handle);
        return;
    }
    errors_.erase(id);
    std::string error;
    const auto h = launcher_.start(profile_args(*p), log_path(id), &error);
    if (!h) {
        errors_[id] = clean_utf8(error.empty() ? "The connection could not be started." : error);
        return;
    }
    running_[id] = Running{*h, false, {}, false, {}};
}

void Manager::disconnect(const std::string& id)
{
    if (const auto t = temporary_.find(id); t != temporary_.end()) {
        if (!t->second.stopping) {
            t->second.stopping = true;
            launcher_.stop_other(t->second.pid);
        }
        return;
    }
    const auto it = running_.find(id);
    if (it == running_.end() || it->second.stopping)
        return;
    it->second.stopping = true;
    if (it->second.other)
        launcher_.stop_other(it->second.handle);
    else
        launcher_.stop(it->second.handle);
}

void Manager::keep(const std::string& id)
{
    const auto t = temporary_.find(id);
    if (t == temporary_.end() || !writable_ || list_.profiles.size() >= kMaxProfiles)
        return;
    Profile p;
    p.id = list_.new_id();
    p.host = t->second.host;
    p.port = t->second.port;
    p.user = t->second.user;
    const ProfileList before = list_;
    list_.profiles.push_back(p);
    if (!persist()) {
        list_ = before;
        return;
    }
    // the session is the new profile's connection now
    Running r{t->second.pid, t->second.stopping, t->second.phase, true, t->second.phase_file};
    temporary_.erase(t);
    running_[p.id] = std::move(r);
}

void Manager::save(const Json& msg, std::vector<std::string>* out)
{
    auto form_error = [&](const std::string& t) {
        Json j = Json::object();
        j.set("text", Json::string(clean_utf8(t)));
        out->push_back(message("form_error", std::move(j)));
    };
    const Json* pj = msg.get("profile");
    if (!pj || pj->type != Json::Type::Object)
        return form_error("No settings were sent.");
    if (!writable_)
        return form_error("The saved connections cannot be written; see the notice in the window.");
    Json with_id = *pj;
    const std::string id = pj->str("id");
    const bool adding = id.empty();
    if (adding) {
        if (list_.profiles.size() >= kMaxProfiles)
            return form_error("There are too many saved connections.");
        with_id.set("id", Json::string(list_.new_id()));
    } else if (!list_.find(id)) {
        return form_error("This connection was deleted meanwhile.");
    }
    std::string why;
    auto p = profile_from_json(with_id, &why);
    if (!p)
        return form_error(why);
    const std::string password = msg.str("password");
    if (password.size() > 1024)
        return form_error("The password is too long.");

    const ProfileList before = list_;
    if (adding) {
        list_.profiles.push_back(*p);
    } else {
        for (auto& o : list_.profiles)
            if (o.id == id)
                o = *p;
    }
    if (!persist()) {
        list_ = before;
        return form_error("The settings could not be saved to " + paths_.profiles + ".");
    }
    if (!password.empty()) {
        if (!store_.save(p->host, p->port, {p->user, password}))
            return form_error("The password could not be saved to " + paths_.logins + ".");
    } else if (msg.flag("forget_password", false)) {
        store_.forget(p->host, p->port);
    }
    Json j = Json::object();
    j.set("id", Json::string(p->id));
    out->push_back(message("saved", std::move(j)));
}

void Manager::remove(const std::string& id)
{
    const Profile* p = list_.find(id);
    if (!p)
        return;
    disconnect(id);
    running_.erase(id);  // reap() still reports it; no profile then
    errors_.erase(id);
    if (!server_shared(*p))
        store_.forget(p->host, p->port);
    const ProfileList before = list_;
    std::erase_if(list_.profiles, [&](const Profile& o) { return o.id == id; });
    if (!persist())
        list_ = before;
}

std::string copy_name(const std::string& title, const std::vector<std::string>& taken)
{
    static const std::string kCopy = " - copy";
    std::string base = title;
    // " - copy" or " - copy N" at the end: the original's title
    if (const size_t at = base.rfind(kCopy); at != std::string::npos && at > 0) {
        const std::string rest = base.substr(at + kCopy.size());
        bool number = rest.empty();
        if (rest.size() > 1 && rest[0] == ' ' && rest[1] != '0') {
            number = rest.size() <= 10;
            for (size_t i = 1; i < rest.size() && number; i++)
                number = rest[i] >= '0' && rest[i] <= '9';
        }
        if (number)
            base.erase(at);
    }
    auto free = [&](const std::string& n) { return std::find(taken.begin(), taken.end(), n) == taken.end(); };
    std::string name = base + kCopy;
    for (size_t i = 2; !free(name); i++)
        name = base + kCopy + " " + std::to_string(i);
    return name;
}

void Manager::duplicate(const std::string& id)
{
    const Profile* p = list_.find(id);
    if (!p || !writable_ || list_.profiles.size() >= kMaxProfiles)
        return;
    std::vector<std::string> titles;
    for (const auto& o : list_.profiles)
        titles.push_back(o.title());
    Profile copy = *p;
    copy.id = list_.new_id();
    copy.name = copy_name(p->title(), titles);
    const ProfileList before = list_;
    const auto at = std::find_if(list_.profiles.begin(), list_.profiles.end(),
                                 [&](const Profile& o) { return o.id == id; });
    list_.profiles.insert(at + 1, std::move(copy));
    if (!persist())
        list_ = before;
}

void Manager::tick(std::vector<std::string>* out)
{
    bool changed = scan();
    for (auto& [id, r] : running_) {
        const std::string phase = read_phase(r.other ? r.phase_file : phase_file_for_log(log_path(id)));
        if (!phase.empty() && phase != r.phase) {
            r.phase = phase;
            changed = true;
        }
    }
    for (auto& [id, t] : temporary_) {
        const std::string phase = t.phase_file.empty() ? std::string() : read_phase(t.phase_file);
        if (!phase.empty() && phase != t.phase) {
            t.phase = phase;
            changed = true;
        }
    }
    for (const auto& e : launcher_.reap()) {
        for (auto it = running_.begin(); it != running_.end(); ++it) {
            if (it->second.other || it->second.handle != e.handle)
                continue;
            // ended by itself with a failure: say why; asked to end: fine
            if (!it->second.stopping && e.code != 0) {
                std::string line = last_log_line(log_path(it->first));
                if (line.empty())
                    line = e.code < 0 ? "The connection ended unexpectedly."
                                      : "The connection ended with an error (" + std::to_string(e.code) + ").";
                errors_[it->first] = line;
            }
            std::remove(phase_file_for_log(log_path(it->first)).c_str());
            running_.erase(it);
            changed = true;
            break;
        }
    }
    if (changed)
        out->push_back(state());
}

}  // namespace urdpc
