// SPDX-License-Identifier: GPL-3.0-or-later
// The connection manager without its window: answers the messages of its
// page (ui/manager.html), keeps the profiles, starts and stops connections.
//
// Page to manager, JSON objects by "cmd":
//   ready                          the page is up: send the state
//   connect {id}                   start the profile's connection (one
//                                  running: bring it to the front)
//   disconnect {id}                end it
//   save {profile, password, forget_password}
//                                  add (empty id) or change a profile; a
//                                  password given is remembered for its
//                                  server, forget_password drops the one
//                                  remembered
//   duplicate {id}                 a copy of the profile after it, named
//                                  copy_name(); the remembered password is
//                                  the server's, so the copy has it too
//   delete {id}                    end, remove, and forget its password
//                                  unless another profile has the server
//   view {mode: "icons" | "list"}
// Manager to page, by "type":
//   state {view, profiles: [profile + running, has_password, error],
//          writable, notice}
//   saved {id}                     the settings were taken: close the form
//   form_error {text}              they were not: show why in the form
//
// Every connection is its own urdpc process (profile_args), so one that
// fails takes nothing else with it; its standard error goes to a log file
// whose last line is shown when it ends with an error.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/credentials.h"
#include "app/json.h"
#include "app/profiles.h"

namespace urdpc {

class SessionLauncher
{
public:
    virtual ~SessionLauncher() = default;
    // Starts urdpc with these arguments (program name not included), its
    // standard output and error to log_path. A handle, or nullopt with
    // *error.
    virtual std::optional<int64_t> start(const std::vector<std::string>& args, const std::string& log_path,
                                         std::string* error) = 0;
    // Asks the connection to end; reap() reports it once it has
    virtual void stop(int64_t handle) = 0;
    // Brings its window to the front, where the platform can
    virtual void focus(int64_t /*handle*/) {}
    struct Ended
    {
        int64_t handle;
        int code;       // exit code; -1 when killed by a signal
    };
    virtual std::vector<Ended> reap() = 0;
};

class Manager
{
public:
    struct Paths
    {
        std::string profiles;  // profiles.json
        std::string logins;    // CredentialStore
        std::string logs;      // directory of the connections' logs
    };

    Manager(Paths paths, SessionLauncher& launcher);

    // A message of the page; messages for it are appended to *out
    void on_message(const std::string& text, std::vector<std::string>* out);
    // Notices connections that ended (call a few times a second)
    void tick(std::vector<std::string>* out);

    bool running(const std::string& id) const;
    const ProfileList& profiles() const { return list_; }

private:
    void connect(const std::string& id, std::vector<std::string>* out);
    void disconnect(const std::string& id);
    void save(const Json& msg, std::vector<std::string>* out);
    void remove(const std::string& id);
    void duplicate(const std::string& id);
    bool persist();
    std::string state() const;
    std::string log_path(const std::string& id) const;
    bool server_shared(const Profile& p) const;  // another profile has its host and port

    Paths paths_;
    SessionLauncher& launcher_;
    CredentialStore store_;
    ProfileList list_;
    bool writable_ = true;  // false: the file was broken, left alone
    std::string notice_;    // shown above the machines (load problems)
    struct Running
    {
        int64_t handle;
        bool stopping = false;
        std::string phase;  // as the session last wrote it (app/session_phase.h)
    };
    std::map<std::string, Running> running_;     // by profile id
    std::map<std::string, std::string> errors_;  // last error by profile id
};

// The name of a copy of a profile titled title: "title - copy", else
// "title - copy 2", 3, ... the first no title in taken has; a copy of a copy
// is named after the original ("X - copy" gives "X - copy 2")
std::string copy_name(const std::string& title, const std::vector<std::string>& taken);

// Valid UTF-8 for display, of any bytes: each byte of a bad sequence becomes '?',
// control characters other than tab become spaces
std::string clean_utf8(const std::string& s);

// The last line with text of a log file, for an error message (bounded)
std::string last_log_line(const std::string& path);

}  // namespace urdpc
