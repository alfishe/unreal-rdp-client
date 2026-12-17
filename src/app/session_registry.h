// SPDX-License-Identifier: GPL-3.0-or-later
// The running sessions, for the manager: every session process (started by a
// manager or from the command line) keeps a record <pid>.json in the
// registry directory (sessions/ of the configuration directory) while it
// runs, locked by it. A manager started later finds them there: a record
// nobody holds is a session that is gone (crashed; a pid used again by
// another process cannot fool it), and is removed.
//
// Record: {"pid", "host", "port", "user", "phase_file"} (phase_file: where
// the session writes its phase, app/session_phase.h; the manager knows its
// own profiles' by their logs).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace urdpc {

struct SessionInfo
{
    int64_t pid = 0;
    std::string host;
    uint16_t port = 3389;
    std::string user;
    std::string phase_file;
    bool operator==(const SessionInfo&) const = default;
};

// The session's own record, held while this lives
class SessionRecord
{
public:
    SessionRecord() = default;
    SessionRecord(const SessionRecord&) = delete;
    SessionRecord& operator=(const SessionRecord&) = delete;
    ~SessionRecord();
    // False (nothing kept) where the directory or the file cannot be made
    bool open(const std::string& dir, const SessionInfo& info);

private:
#if defined(_WIN32)
    void* file_ = nullptr;  // HANDLE, the file deleted when it closes
#else
    std::string path_;
    int fd_ = -1;
#endif
};

// The sessions running now (their records held), in pid order. Records
// nobody holds and older than STALE_MS (a session's record is made, then
// locked) are removed.
std::vector<SessionInfo> live_sessions(const std::string& dir, int64_t stale_ms = 10000);

}  // namespace urdpc
