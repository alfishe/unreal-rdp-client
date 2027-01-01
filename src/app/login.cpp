// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/login.h"

#include <cstdio>

namespace urdpc {

std::optional<LoginChoice> choose_login(const LoginContext& c, const std::string& error, const LoginChoice* last)
{
    const bool retry = last != nullptr;
    if (retry && c.unattended)
        return std::nullopt;
    if (!retry && !c.password.empty())
        return LoginChoice{c.user, c.password, LoginSource::Given, false};
    // first, or after a refused given password (an old one in a script or
    // URDPC_PASSWORD): the remembered login, unless it is what was refused
    if (c.store && (!retry || last->source == LoginSource::Given)) {
        if (auto s = c.store->find(c.host, c.port); s && (c.user.empty() || c.user == s->user) &&
                                                    !s->password.empty() &&
                                                    !(retry && s->user == last->user && s->password == last->password))
            return LoginChoice{s->user, s->password, LoginSource::Stored, true};
    }
    std::string user = c.user;
    if (user.empty() && c.store)
        if (auto s = c.store->find(c.host, c.port))
            user = s->user;
    if (c.form && !c.unattended) {
        FlatJson init;
        init.strings["server"] = c.port == 3389 ? c.host : c.host + ":" + std::to_string(c.port);
        init.strings["user"] = user;
        if (!error.empty())
            init.strings["error"] = error;
        init.flags["remember"] = true;
        // no answer: the window was closed - as Cancel, not on to the
        // terminal (there may be none, and nobody looking at it)
        auto a = c.form(init);
        if (!a || a->strings["action"] != "connect")
            return std::nullopt;
        return LoginChoice{a->strings["user"], a->strings["password"], LoginSource::Asked, a->flags["remember"]};
    }
    if (c.terminal) {
        LoginChoice l{user, "", LoginSource::Terminal, false};
        if (!error.empty())
            std::fprintf(stderr, "urdpc: %s\n", error.c_str());
        const std::string who = (user.empty() ? "" : user + "@") + c.host;
        if (c.terminal("password for " + who + ": ", &l.password))
            return l;
        if (retry)
            return std::nullopt;
        return l;  // no terminal either: try without a password
    }
    return retry ? std::nullopt : std::optional<LoginChoice>(LoginChoice{user, "", LoginSource::Given, false});
}

void after_login(const LoginContext& c, const LoginChoice& l, bool accepted, bool denied)
{
    if (!c.store)
        return;
    if (l.source == LoginSource::Stored && denied)
        c.store->forget(c.host, c.port);
    if (l.source == LoginSource::Asked && accepted) {
        if (l.remember)
            c.store->save(c.host, c.port, {l.user, l.password});
        else
            c.store->forget(c.host, c.port);
    }
}

}  // namespace urdpc
