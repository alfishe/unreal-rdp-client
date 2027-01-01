// SPDX-License-Identifier: GPL-3.0-or-later
// Where the user name and password come from, and what is remembered.
//
// Order: the command line (-p / URDPC_PASSWORD), then the remembered login
// of the server, then the login form (web dialog), then the terminal. A
// remembered password the server refuses is forgotten and the form is shown
// with the reason; a given one it refuses is followed by the remembered one
// (if it is another), then the form; a password typed into the form is remembered once the
// server has accepted it, if "Remember password" was ticked.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "app/credentials.h"
#include "app/flat_json.h"

namespace urdpc {

enum class LoginSource { Given, Stored, Asked, Terminal };

struct LoginChoice
{
    std::string user;
    std::string password;
    LoginSource source = LoginSource::Given;
    bool remember = false;
};

// Shows the login form with these initial values; the form's answer, or
// nullopt when cancelled or the window was closed. Set only where a form
// can be shown.
using LoginForm = std::function<std::optional<FlatJson>(const FlatJson& init)>;
using TerminalPrompt = std::function<bool(const std::string& prompt, std::string* password)>;

struct LoginContext
{
    std::string host;
    uint16_t port = 3389;
    std::string user;      // from the command line, may be empty
    std::string password;  // from the command line, may be empty
    const CredentialStore* store = nullptr;
    LoginForm form;
    TerminalPrompt terminal;
    // nobody looks at this run (windowless_video_driver()): no form, and
    // the first refusal ends it - no other password is tried
    bool unattended = false;
};

// nullopt: the user cancelled. last: the attempt the server refused (null
// for the first one), error: why (shown in the form). A retry never takes
// the given password again, nor the remembered one after it was refused.
std::optional<LoginChoice> choose_login(const LoginContext& c, const std::string& error, const LoginChoice* last);

// After a connection: remember, keep or forget. accepted: the server let the
// user in; denied: it refused the credentials.
void after_login(const LoginContext& c, const LoginChoice& l, bool accepted, bool denied);

}  // namespace urdpc
