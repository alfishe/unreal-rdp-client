// SPDX-License-Identifier: GPL-3.0-or-later
// The clipboard shared between this computer and the server: the system
// clipboard (LocalClipboard, UI thread) on one side, the connection's
// clipboard channel (ClipLink, I/O thread) on the other.
//
//  - Something copied here: poll() sees the system clipboard change and
//    tells the server what kinds it holds. The server asks for the data
//    when something pastes there; poll() reads it here and answers.
//    Files are served from where they are, by index, as the server asks.
//  - Something copied on the server: the system clipboard is given the
//    kinds, the data on demand. When something here pastes, the system
//    calls fetch() (on the UI thread), which asks the server and waits for
//    the answer (bounded). Files: the list is fetched as soon as the
//    server offers files (its length says how many entries to offer);
//    fetch_files() downloads them into the cache directory, below
//    "<pid>-<n>", and hands out the paths. A process keeps its newest two
//    downloads; the directories of processes no longer running go at the
//    next start (clip_cache_cleanup).
//
// Our own offer is not taken for a change here (no echo). When both sides
// change at once, ours wins (CliprdrClient drops a crossing list).
//
// Everything from the server is checked: the file list (safe relative
// names, sizes, at most max_download_bytes in all), every chunk (no more
// than asked), and downloads never follow links or overwrite anything.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "proto/cliprdr.h"

namespace urdpc {

// The connection's clipboard (RdpClient's clip_* in the app); I/O thread.
// Its calls never call back into ClipSync before returning.
class ClipLink
{
public:
    virtual ~ClipLink() = default;
    virtual void local_changed(const std::vector<ClipKind>& kinds) = 0;
    virtual void provide(uint64_t serial, const std::optional<ClipData>& data) = 0;
    virtual std::optional<uint64_t> request(ClipKind kind) = 0;
    virtual void request_file_contents(const FileContentsRequest& r) = 0;
    virtual void provide_file_contents(uint32_t stream_id, const std::optional<Bytes>& data) = 0;
};

// What the system clipboard calls when something pastes the server's; UI
// thread.
class ClipProvider
{
public:
    virtual ~ClipProvider() = default;
    // Text, Html: UTF-8 text; Rtf: the bytes; Image: PNG
    virtual std::optional<ClipData> fetch(ClipKind kind) = 0;
    // the downloaded top-level entries, absolute paths, as many as offered
    virtual std::optional<std::vector<std::string>> fetch_files() = 0;
};

// The system clipboard; UI thread, except read() and file_paths(): ClipSync
// calls those on a thread of its own (one at a time), since they wait for
// the application that copied, which may never answer.
class LocalClipboard
{
public:
    virtual ~LocalClipboard() = default;
    // changes whenever the clipboard does (also by offer() and clear())
    virtual uint64_t change_count() = 0;
    virtual std::vector<ClipKind> kinds() = 0;
    // not for Files
    virtual std::optional<ClipData> read(ClipKind kind) = 0;
    // Files: absolute paths
    virtual std::vector<std::string> file_paths() = 0;
    // Holds the server's clipboard from now on: these kinds (Files as
    // file_items entries), the data from provider when asked. Returns the
    // change count it leaves.
    virtual uint64_t offer(const std::vector<ClipKind>& kinds, size_t file_items, ClipProvider* provider) = 0;
    // Empties it; returns the change count it leaves.
    virtual uint64_t clear() = 0;
};

// Removes the download directories of processes no longer running; the
// number removed.
int clip_cache_cleanup(const std::string& cache_dir);
// The default cache directory: ~/Library/Caches/urdpc/clipboard on macOS,
// %LOCALAPPDATA%/urdpc/clipboard on Windows, $XDG_CACHE_HOME (or
// ~/.cache)/urdpc/clipboard elsewhere; empty if there is no home. Paths
// are UTF-8 with '/' everywhere, also on Windows ("C:/Users/...").
std::string clip_default_cache_dir();
// The entries below these paths, depth first (links left out), and where
// each is on disk; false if there are none, too many, or a name the other
// side cannot take at the top.
bool clip_list_local_files(const std::vector<std::string>& paths, std::vector<ClipFile>* files,
                           std::vector<std::string>* where);

class ClipSync : public ClipProvider
{
public:
    struct Config
    {
        std::string cache_dir;  // empty: no files from the server
        uint64_t max_download_bytes = 4ull << 30;
        uint32_t data_timeout_ms = 15000;   // a paste waits this long for the server
        uint32_t chunk_timeout_ms = 30000;  // a download, this long for each chunk
        uint32_t chunk_bytes = 1u << 20;
        uint32_t max_serve_chunk = 16u << 20;
        std::function<void(const std::string&)> log;
    };
    // runs fn on the I/O thread with the connection's clipboard
    using Post = std::function<void(std::function<void(ClipLink&)>)>;

    ClipSync(Config cfg, Post post, std::function<void()> wake_ui);
    ~ClipSync() override;
    ClipSync(const ClipSync&) = delete;
    ClipSync& operator=(const ClipSync&) = delete;

    // I/O thread: RdpClient's clipboard events
    void on_ready();
    void on_remote_formats(const std::vector<ClipKind>& kinds);
    void on_data_request(uint64_t serial, ClipKind kind);
    void on_data(uint64_t request, std::optional<ClipData> data);
    void on_file_contents_request(const FileContentsRequest& r);
    void on_file_contents(uint32_t stream_id, std::optional<Bytes> data);

    // UI thread: changes here to the server, the server's requests
    // answered, the server's clipboard offered here. Cheap when nothing
    // changed: call it often (the system tells no one of changes).
    void poll(LocalClipboard& local);
    // UI thread, at the end: empties the system clipboard if it holds the
    // server's (nobody can fetch it any more)
    void detach(LocalClipboard& local);
    std::optional<ClipData> fetch(ClipKind kind) override;
    std::optional<std::vector<std::string>> fetch_files() override;

    // Any thread: the connection is gone; waiting fetches fail at once.
    void close();

    // for tests
    std::string last_download_dir() const;
    // waits until the server's requests taken by poll() are answered; false
    // if that takes longer than ms
    bool wait_reads(int ms);

private:
    struct Download
    {
        uint64_t gen = 0;
        std::string root;
        intptr_t root_fd = -1;  // the directory, open (POSIX)
        std::vector<ClipFile> files;
        std::vector<std::string> top;  // absolute, in list order
        size_t index = 0;
        intptr_t fd = -1;  // the file written (a descriptor or a HANDLE)
        uint64_t offset = 0;
        uint32_t stream_id = 0;
        uint64_t progress_ms = 0;
        bool on_wire = false;  // a chunk asked for
        bool running = false;
        bool done = false;
        bool failed = false;
    };

    void log(const std::string& m) const;
    static uint64_t now_ms();
    // with mx_ held
    void finish_slot(uint64_t token, std::optional<ClipData> d);
    bool start_download_locked(ClipLink& link);
    bool open_next_file_locked();
    void request_chunk_locked(ClipLink& link);
    void end_download_locked(bool ok);
    // the reader thread: the server's requests for our clipboard
    struct ReadJob
    {
        uint64_t serial = 0;
        ClipKind kind = ClipKind::Text;
        LocalClipboard* local = nullptr;
        bool holds_ours = false;
    };
    struct Reader
    {
        std::mutex mx;  // also held while the thread uses the ClipSync
        std::condition_variable cv;
        std::deque<ReadJob> jobs;
        bool busy = false;
        bool alive = true;  // the ClipSync; false: the thread ends
    };
    static void read_job(const std::shared_ptr<Reader>& r, ClipSync* self, const ReadJob& job);

    const Config cfg_;
    const Post post_;
    const std::function<void()> wake_ui_;
    // shared with the reader thread, which may outlive this (left waiting
    // for a clipboard owner that does not answer)
    const std::shared_ptr<Reader> reader_ = std::make_shared<Reader>();
    bool reader_started_ = false;  // UI thread

    mutable std::mutex mx_;
    std::condition_variable cv_;
    bool closed_ = false;
    bool ready_ = false;
    bool announce_ = false;  // the channel is up: tell the server what we hold

    // here: the system clipboard
    uint64_t seen_count_ = 0;
    bool seen_any_ = false;
    std::optional<uint64_t> ours_count_;  // the change count of our own offer
    std::deque<std::pair<uint64_t, ClipKind>> data_requests_;
    struct Served
    {
        std::string abs;
        bool directory = false;
    };
    std::vector<Served> served_;  // files offered, by index

    // the server's clipboard
    std::vector<ClipKind> remote_kinds_;
    uint64_t remote_gen_ = 0;
    uint64_t offered_gen_ = 0;
    enum class ListState { None, Waiting, Ready, Failed };
    ListState list_state_ = ListState::None;
    std::optional<uint64_t> list_request_;
    std::vector<ClipFile> remote_files_;
    std::vector<std::string> remote_top_;  // relative first components, in order
    std::map<ClipKind, ClipData> cache_;   // fetched for remote_gen_

    // pastes waiting for the server
    struct Slot
    {
        bool done = false;
        std::optional<ClipData> data;
    };
    std::map<uint64_t, Slot> slots_;
    std::map<uint64_t, uint64_t> slot_of_request_;
    uint64_t next_token_ = 1;

    Download dl_;
    uint32_t next_stream_id_ = 1;
    std::deque<std::string> done_dirs_;  // newest last
    std::string last_dir_;
};

}  // namespace urdpc
