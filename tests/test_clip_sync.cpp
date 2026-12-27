// SPDX-License-Identifier: GPL-3.0-or-later
// ClipSync: the system clipboard (a fake) and the connection's clipboard (a
// fake server on a real I/O thread), with real files in a directory made
// below the working directory.
#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "app/clip_sync.h"
#include "check.h"

using namespace urdpc;

namespace {

std::string g_base;

namespace fs = std::filesystem;

fs::path native(const std::string& p) { return fs::path(std::u8string(p.begin(), p.end())); }

int pid()
{
#if defined(_WIN32)
    return _getpid();
#else
    return static_cast<int>(getpid());
#endif
}

// a symbolic link; false where the system does not let us make one
// (Windows without developer mode)
bool make_link(const std::string& target, const std::string& path)
{
#if defined(_WIN32)
    return CreateSymbolicLinkW(native(path).c_str(), native(target).c_str(),
                               SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != 0;
#else
    return symlink(target.c_str(), path.c_str()) == 0;
#endif
}

void write_file(const std::string& path, const std::string& content)
{
    std::ofstream f(path, std::ios::binary);
    f << content;
}

std::string read_file(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

bool exists(const std::string& path)
{
    std::error_code ec;
    return fs::symlink_status(native(path), ec).type() != fs::file_type::not_found;
}

void remove_all_below(const std::string& dir)
{
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(native(dir), ec))
        fs::remove_all(e.path(), ec);
}

int entries(const std::string& dir)
{
    int n = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(native(dir), ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec))
        n++;
    return n;
}

// The I/O thread with a fake server behind the link: it answers data
// requests from `answers` (none: never), file contents from `files`, and
// records what we send.
struct Io : ClipLink
{
    ClipSync* sync = nullptr;
    std::mutex mx;
    std::condition_variable cv;
    std::deque<std::function<void()>> tasks;
    bool stop = false;
    std::thread th;

    // the fake server
    std::map<ClipKind, std::optional<ClipData>> answers;
    std::map<uint32_t, std::string> files;  // contents by index
    bool answer_files = true;
    bool oversize_chunk = false;
    std::atomic<int> requests{0};
    std::atomic<int> file_requests{0};
    // what we sent
    std::vector<std::vector<ClipKind>> announced;
    std::map<uint64_t, std::optional<ClipData>> provided;
    std::map<uint32_t, std::optional<Bytes>> file_answers;
    uint64_t next_id = 1;

    Io() : th([this] { run(); }) {}
    ~Io()
    {
        {
            std::lock_guard lk(mx);
            stop = true;
        }
        cv.notify_all();
        th.join();
    }
    void run()
    {
        std::unique_lock lk(mx);
        for (;;) {
            cv.wait(lk, [&] { return stop || !tasks.empty(); });
            if (tasks.empty())
                return;
            auto t = std::move(tasks.front());
            tasks.pop_front();
            lk.unlock();
            t();
            lk.lock();
        }
    }
    void queue(std::function<void()> fn)
    {
        {
            std::lock_guard lk(mx);
            tasks.push_back(std::move(fn));
        }
        cv.notify_all();
    }
    ClipSync::Post post()
    {
        return [this](std::function<void(ClipLink&)> fn) { queue([this, fn = std::move(fn)] { fn(*this); }); };
    }
    // waits until the I/O thread has nothing left to do
    void drain()
    {
        for (int i = 0; i < 200; i++) {
            std::atomic<bool> done{false};
            queue([&] { done = true; });
            while (!done)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::lock_guard lk(mx);
            if (tasks.empty())
                return;
        }
    }

    // ClipLink (on the I/O thread)
    void local_changed(const std::vector<ClipKind>& kinds) override
    {
        std::lock_guard lk(mx);
        announced.push_back(kinds);
    }
    void provide(uint64_t serial, const std::optional<ClipData>& data) override
    {
        std::lock_guard lk(mx);
        provided[serial] = data;
    }
    std::optional<uint64_t> request(ClipKind kind) override
    {
        requests++;
        std::unique_lock lk(mx);
        const auto it = answers.find(kind);
        if (it == answers.end())
            return std::nullopt;  // not offered
        const uint64_t id = next_id++;
        const auto a = it->second;
        if (a)
            tasks.push_back([this, id, a] { sync->on_data(id, *a); });
        return id;  // without an answer: never answered
    }
    void request_file_contents(const FileContentsRequest& r) override
    {
        file_requests++;
        std::lock_guard lk(mx);
        if (!answer_files)
            return;
        std::optional<Bytes> b;
        const auto it = files.find(r.index);
        if (it != files.end() && r.position <= it->second.size()) {
            const std::string part =
                it->second.substr(static_cast<size_t>(r.position), r.requested + (oversize_chunk ? 1 : 0));
            b = Bytes(part.begin(), part.end());
        }
        tasks.push_back([this, id = r.stream_id, b] { sync->on_file_contents(id, b); });
    }
    void provide_file_contents(uint32_t stream_id, const std::optional<Bytes>& data) override
    {
        std::lock_guard lk(mx);
        file_answers[stream_id] = data;
    }
};

struct FakeLocal : LocalClipboard
{
    uint64_t count = 1;
    std::vector<ClipKind> held{ClipKind::Text};
    std::map<ClipKind, ClipData> data;
    std::vector<std::string> paths;
    // the server's, as offered
    std::vector<ClipKind> offered;
    size_t offered_items = 0;
    ClipProvider* provider = nullptr;
    std::atomic<int> reads{0};
    std::atomic<int> reads_returned{0};  // read() is out of this object
    // read() waits for this first (the application that copied, slow)
    std::function<void()> before_read;

    void copy(ClipKind k, const std::string& text)
    {
        count++;
        held = {k};
        ClipData d;
        d.kind = k;
        d.text = text;
        data[k] = d;
    }
    uint64_t change_count() override { return count; }
    std::vector<ClipKind> kinds() override { return held; }
    std::optional<ClipData> read(ClipKind k) override
    {
        reads++;
        if (before_read)
            before_read();
        std::optional<ClipData> r;
        if (const auto it = data.find(k); it != data.end())
            r = it->second;
        reads_returned++;  // the last touch of this object
        return r;
    }
    std::vector<std::string> file_paths() override { return paths; }
    uint64_t offer(const std::vector<ClipKind>& kinds, size_t items, ClipProvider* p) override
    {
        offered = kinds;
        offered_items = items;
        provider = p;
        held = kinds;
        return ++count;
    }
    uint64_t clear() override
    {
        offered.clear();
        provider = nullptr;
        held.clear();
        return ++count;
    }
};

ClipData text_data(ClipKind k, const std::string& t)
{
    ClipData d;
    d.kind = k;
    d.text = t;
    return d;
}

std::string make_dir(const std::string& name)
{
    const std::string d = g_base + "/" + name;
    std::error_code ec;
    fs::create_directory(native(d), ec);
    return d;
}

// Far longer than any machine holds a test up: what must end by itself ends
// well before it, a wait for something that never comes fails there. The time
// limits checked below are either this or a short one that is meant to pass.
constexpr uint32_t kNeverMs = 60000;

int64_t ms_since(std::chrono::steady_clock::time_point t0)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}

// waits for f; false if that takes kNeverMs
bool wait_until(const std::function<bool()>& f)
{
    const auto t0 = std::chrono::steady_clock::now();
    while (!f()) {
        if (ms_since(t0) > kNeverMs)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

struct Rig
{
    Io io;
    FakeLocal local;
    std::atomic<int> wakes{0};
    std::vector<std::string> logs;
    std::mutex log_mx;
    std::unique_ptr<ClipSync> sync;

    explicit Rig(ClipSync::Config c = {})
    {
        c.log = [this](const std::string& m) {
            std::lock_guard lk(log_mx);
            logs.push_back(m);
        };
        sync = std::make_unique<ClipSync>(c, io.post(), [this] { wakes++; });
        io.sync = sync.get();
    }
    ~Rig()
    {
        if (!sync)
            return;
        sync->close();
        io.drain();
    }
    void poll()
    {
        sync->poll(local);
        CHECK(sync->wait_reads(kNeverMs));
        io.drain();
    }
};

void test_local_to_server()
{
    Rig r;
    // nothing before the channel is up
    r.poll();
    CHECK(r.io.announced.empty());
    r.sync->on_ready();
    CHECK(r.wakes > 0);
    r.local.copy(ClipKind::Text, "hello");
    r.poll();
    CHECK(r.io.announced.size() == 1 && r.io.announced[0] == std::vector<ClipKind>{ClipKind::Text});
    // unchanged: nothing sent
    r.poll();
    CHECK_EQ(r.io.announced.size(), 1u);
    // the server pastes it, and asks for something we do not hold
    r.sync->on_data_request(7, ClipKind::Text);
    r.sync->on_data_request(8, ClipKind::Image);
    r.poll();
    CHECK(r.io.provided.count(7) && r.io.provided[7] && r.io.provided[7]->text == "hello");
    CHECK(r.io.provided.count(8) && !r.io.provided[8]);
    // a new copy
    r.local.copy(ClipKind::Html, "<b>x</b>");
    r.poll();
    CHECK(r.io.announced.size() == 2 && r.io.announced[1] == std::vector<ClipKind>{ClipKind::Html});
    // a new connection's channel (ready again): announced again
    r.sync->on_ready();
    r.poll();
    CHECK_EQ(r.io.announced.size(), 3u);
}

void test_server_to_local()
{
    Rig r;
    r.sync->on_ready();
    r.local.held.clear();
    r.poll();
    CHECK(r.io.announced.size() == 1 && r.io.announced[0].empty());
    r.io.answers[ClipKind::Text] = text_data(ClipKind::Text, "from the server");
    r.io.answers[ClipKind::Html] = text_data(ClipKind::Html, "<i>s</i>");
    r.sync->on_remote_formats({ClipKind::Text, ClipKind::Html});
    r.poll();
    CHECK((r.local.offered == std::vector<ClipKind>{ClipKind::Text, ClipKind::Html}));
    CHECK(r.local.provider == r.sync.get());
    // our own offer is no change to send back
    r.poll();
    CHECK_EQ(r.io.announced.size(), 1u);
    // a paste here
    const auto t = r.local.provider->fetch(ClipKind::Text);
    CHECK(t && t->text == "from the server");
    // again: from the cache, not asked again
    const int asked = r.io.requests;
    const auto t2 = r.local.provider->fetch(ClipKind::Text);
    CHECK(t2 && t2->text == "from the server");
    CHECK_EQ(r.io.requests.load(), asked);
    const auto h = r.local.provider->fetch(ClipKind::Html);
    CHECK(h && h->text == "<i>s</i>");
    // a kind the server does not offer, Files through fetch(): nothing, not asked
    CHECK(!r.local.provider->fetch(ClipKind::Image));
    CHECK(!r.local.provider->fetch(ClipKind::Files));
    CHECK_EQ(r.io.requests.load(), asked + 1);
    // the server pastes while ours holds its own: refused, not read
    r.sync->on_data_request(3, ClipKind::Text);
    const int reads = r.local.reads;
    r.poll();
    CHECK(r.io.provided.count(3) && !r.io.provided[3]);
    CHECK_EQ(r.local.reads.load(), reads);
    // the channel up again (a reconnect) while ours holds the server's:
    // not announced back to it
    r.sync->on_ready();
    r.poll();
    CHECK_EQ(r.io.announced.size(), 1u);
    // the server's clipboard emptied: ours goes too
    r.sync->on_remote_formats({});
    r.poll();
    CHECK(r.local.held.empty() && !r.local.provider);
    CHECK_EQ(r.io.announced.size(), 1u);
    // ...but not something copied here since
    r.sync->on_remote_formats({ClipKind::Text});
    r.poll();
    r.local.copy(ClipKind::Text, "mine");
    r.poll();
    CHECK_EQ(r.io.announced.size(), 2u);
    r.sync->on_remote_formats({});
    r.poll();
    CHECK(r.local.held == std::vector<ClipKind>{ClipKind::Text} && r.local.data[ClipKind::Text].text == "mine");
    // detach: our offer goes, something else stays
    r.sync->detach(r.local);
    CHECK(r.local.held == std::vector<ClipKind>{ClipKind::Text});
    r.sync->on_remote_formats({ClipKind::Text});
    r.poll();
    CHECK(r.local.provider);
    r.sync->detach(r.local);
    CHECK(!r.local.provider && r.local.held.empty());
}

// both change before the UI looks: ours wins (the server takes it)
void test_both_change()
{
    Rig r;
    r.sync->on_ready();
    r.poll();
    r.sync->on_remote_formats({ClipKind::Html});
    r.local.copy(ClipKind::Text, "here");
    r.poll();
    CHECK(r.local.offered.empty());
    CHECK(r.io.announced.size() == 2 && r.io.announced[1] == std::vector<ClipKind>{ClipKind::Text});
    // the next change of the server's is taken
    r.sync->on_remote_formats({ClipKind::Html});
    r.poll();
    CHECK(r.local.offered == std::vector<ClipKind>{ClipKind::Html});
}

void test_timeouts()
{
    ClipSync::Config c;
    c.data_timeout_ms = 200;
    Rig r(c);
    r.sync->on_ready();
    r.poll();
    r.io.answers[ClipKind::Text] = std::nullopt;  // offered, never answered
    r.sync->on_remote_formats({ClipKind::Text});
    r.poll();
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(!r.local.provider->fetch(ClipKind::Text));
    const int64_t ms = ms_since(t0);
    CHECK(ms >= 190 && ms < ClipSync::Config{}.data_timeout_ms / 2);  // the time given, not the default
    // a late answer finds nobody
    r.sync->on_data(1, text_data(ClipKind::Text, "late"));
    // the answer is of another kind: refused
    r.io.answers[ClipKind::Text] = text_data(ClipKind::Html, "x");
    CHECK(!r.local.provider->fetch(ClipKind::Text));
}

// the connection ends while a paste waits: it fails then, not at its timeout
void test_close_while_waiting()
{
    ClipSync::Config c;
    c.data_timeout_ms = kNeverMs;
    Rig r(c);
    r.sync->on_ready();
    r.poll();
    r.io.answers[ClipKind::Text] = std::nullopt;  // offered, never answered
    r.sync->on_remote_formats({ClipKind::Text});
    r.poll();
    std::thread closer([&] {
        CHECK(wait_until([&] { return r.io.requests > 0; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // most likely waiting by now
        r.sync->close();
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(!r.local.provider->fetch(ClipKind::Text));
    CHECK(ms_since(t0) < kNeverMs / 2);
    closer.join();
    // closed: nothing more
    CHECK(!r.sync->fetch(ClipKind::Text));
    r.sync->on_data_request(1, ClipKind::Text);
    r.poll();
    CHECK(r.io.provided.empty());
}

ClipData file_list(const std::vector<ClipFile>& files)
{
    ClipData d;
    d.kind = ClipKind::Files;
    d.files = files;
    return d;
}

ClipFile entry(const std::string& path, bool dir, uint64_t size = 0, bool has_size = true)
{
    ClipFile f;
    f.path = path;
    f.directory = dir;
    f.size = size;
    f.has_size = !dir && has_size;
    return f;
}

void test_files_from_server()
{
    const std::string cache = g_base + "/cache";
    ClipSync::Config c;
    c.cache_dir = cache;
    c.chunk_bytes = 1000;
    c.max_download_bytes = 100000;
    Rig r(c);
    r.sync->on_ready();
    r.poll();
    const std::string big(2500, 'x');
    r.io.answers[ClipKind::Files] = file_list({entry("d", true), entry("d/a.txt", false, 5), entry("d/e", true),
                                               entry("d/empty", false, 0), entry("b.bin", false, big.size())});
    r.io.files[1] = "hello";
    r.io.files[4] = big;
    r.sync->on_remote_formats({ClipKind::Files, ClipKind::Text});
    // the list is fetched before anything is offered
    r.io.drain();
    r.poll();
    CHECK((r.local.offered == std::vector<ClipKind>{ClipKind::Files, ClipKind::Text}));
    CHECK_EQ(r.local.offered_items, 2u);
    const auto paths = r.local.provider->fetch_files();
    CHECK(paths && paths->size() == 2);
    if (paths && paths->size() == 2) {
        const std::string root = r.sync->last_download_dir();
        CHECK(root.rfind(cache + "/" + std::to_string(pid()) + "-", 0) == 0);
        CHECK((*paths)[0] == root + "/d");
        CHECK((*paths)[1] == root + "/b.bin");
        CHECK(read_file(root + "/d/a.txt") == "hello");
        CHECK(read_file(root + "/b.bin") == big);
        CHECK(exists(root + "/d/e") && exists(root + "/d/empty"));
#if !defined(_WIN32)
        struct stat st{};
        CHECK(stat((root + "/b.bin").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
        CHECK(stat(root.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
#endif
    }
    CHECK_EQ(r.io.file_requests.load(), 4);  // 5 bytes, then 2500 in chunks of 1000
    // a second paste: the same files, not fetched again
    const auto again = r.local.provider->fetch_files();
    CHECK(again && paths && *again == *paths);
    CHECK_EQ(r.io.file_requests.load(), 4);

    // three more clipboards: only the newest two downloads stay
    std::vector<std::string> roots{r.sync->last_download_dir()};
    for (int i = 0; i < 3; i++) {
        r.io.answers[ClipKind::Files] = file_list({entry("f" + std::to_string(i), false, 5)});
        r.io.files[0] = "12345";
        r.sync->on_remote_formats({ClipKind::Files});
        r.io.drain();
        r.poll();
        CHECK_EQ(r.local.offered_items, 1u);
        CHECK(r.local.provider->fetch_files());
        roots.push_back(r.sync->last_download_dir());
    }
    CHECK(!exists(roots[0]) && !exists(roots[1]) && exists(roots[2]) && exists(roots[3]));
    CHECK_EQ(entries(cache), 2 + 2);  // two directories, a file in each

    // refused lists: never offered as files (the rest is)
    const std::vector<std::vector<ClipFile>> bad = {
        {entry("x", false, 5, false)},                         // no size
        {entry("x", false, 60000), entry("y", false, 60000)},  // over the limit
        {entry("../x", false, 1)},                              // unsafe
        {entry("/etc/x", false, 1)},
        {},
    };
    for (const auto& b : bad) {
        r.io.answers[ClipKind::Files] = file_list(b);
        r.sync->on_remote_formats({ClipKind::Files, ClipKind::Text});
        r.io.drain();
        r.poll();
        CHECK(r.local.offered == std::vector<ClipKind>{ClipKind::Text});
        CHECK(!r.local.provider->fetch_files());
    }
    // the list still on the way: nothing offered yet (the count is not
    // known), the server's previous clipboard stays
    r.io.answers[ClipKind::Files] = std::nullopt;  // never answered
    r.sync->on_remote_formats({ClipKind::Files, ClipKind::Html});
    r.io.drain();
    r.poll();
    CHECK(r.local.offered == std::vector<ClipKind>{ClipKind::Text});
    CHECK(r.local.offered_items == 0u);
    // the list request refused by the server: likewise
    r.io.answers[ClipKind::Files] = std::nullopt;
    r.io.answers.erase(ClipKind::Files);
    r.sync->on_remote_formats({ClipKind::Files});
    r.io.drain();
    r.poll();
    CHECK(r.local.held.empty());  // nothing to offer: ours emptied
    CHECK_EQ(entries(cache), 4);
}

void test_files_from_server_refused()
{
    const std::string cache = g_base + "/cache2";
    ClipSync::Config c;
    c.cache_dir = cache;
    c.chunk_bytes = 2;
    c.chunk_timeout_ms = kNeverMs;
    Rig r(c);
    r.sync->on_ready();
    r.poll();
    auto offer = [&](const std::vector<ClipFile>& files) {
        r.io.answers[ClipKind::Files] = file_list(files);
        r.sync->on_remote_formats({ClipKind::Files});
        r.io.drain();
        r.poll();
    };
    // the same name twice: the second is not written over the first
    offer({entry("a", false, 3), entry("a", false, 3)});
    r.io.files[0] = "one";
    r.io.files[1] = "two";
    CHECK(!r.local.provider->fetch_files());
    CHECK_EQ(entries(cache), 0);  // the partial download removed
    // a file where a directory goes
    offer({entry("a", false, 3), entry("a/b", false, 3)});
    CHECK(!r.local.provider->fetch_files());
    CHECK_EQ(entries(cache), 0);
#if defined(_WIN32)
    // names Windows cannot keep (devices, trailing dots and spaces, refused
    // characters), at the top or below: the download fails, nothing left
    for (const char* n : {"con.txt", "NUL", "Aux", "com1", "LPT9.log", "conin$", "a.", "b ", "x|y", "q?", "d/prn"}) {
        offer({entry("ok", false, 2), entry(n, false, 2)});
        r.io.files[0] = "ok";
        r.io.files[1] = "no";
        CHECK(!r.local.provider->fetch_files());
        CHECK_EQ(entries(cache), 0);
    }
    // a name differing only in case: the same file here, not written over
    offer({entry("Same", false, 2), entry("same", false, 2)});
    CHECK(!r.local.provider->fetch_files());
    CHECK_EQ(entries(cache), 0);
    // names like them that Windows keeps
    offer({entry("console.txt", false, 2), entry("com10", false, 2), entry("nul_", false, 2)});
    r.io.files[0] = "c1";
    r.io.files[1] = "c2";
    r.io.files[2] = "c3";
    CHECK(r.local.provider->fetch_files());
    remove_all_below(cache);
#endif
    // more than asked for (here: just what the file still lacks)
    r.io.oversize_chunk = true;
    offer({entry("a", false, 3)});
    r.io.files[0] = "abcd";
    CHECK(!r.local.provider->fetch_files());
    CHECK_EQ(entries(cache), 0);
    r.io.oversize_chunk = false;
    // less than the file: what is there is no file
    offer({entry("a", false, 10)});
    r.io.files[0] = "";
    CHECK(!r.local.provider->fetch_files());
    CHECK_EQ(entries(cache), 0);
    // no answer: given up after the chunk timeout
    {
        ClipSync::Config s = c;
        s.chunk_timeout_ms = 300;
        Rig q(s);
        q.sync->on_ready();
        q.poll();
        q.io.answer_files = false;
        q.io.answers[ClipKind::Files] = file_list({entry("a", false, 3)});
        q.sync->on_remote_formats({ClipKind::Files});
        q.io.drain();
        q.poll();
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(!q.local.provider->fetch_files());
        const int64_t ms = ms_since(t0);
        CHECK(ms >= 290 && ms < ClipSync::Config{}.chunk_timeout_ms / 2);  // the time given, not the default
        CHECK_EQ(entries(cache), 0);
    }
    // contents for a stream nobody asked for: ignored
    r.sync->on_file_contents(12345, Bytes{1});
    // a new clipboard on the server while a download runs: that one fails
    r.io.answer_files = false;
    offer({entry("a", false, 3)});
    const int asked = r.io.file_requests;
    std::thread changer([&] {
        CHECK(wait_until([&] { return r.io.file_requests > asked; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // most likely waiting by now
        r.sync->on_remote_formats({ClipKind::Text});
    });
    const auto t1 = std::chrono::steady_clock::now();
    CHECK(!r.local.provider->fetch_files());
    CHECK(ms_since(t1) < kNeverMs / 2);  // then, not timed out
    changer.join();
    CHECK_EQ(entries(cache), 0);
    // no cache directory: files are not offered
    Rig r2;
    r2.sync->on_ready();
    r2.poll();
    r2.io.answers[ClipKind::Files] = file_list({entry("a", false, 3)});
    r2.sync->on_remote_formats({ClipKind::Files, ClipKind::Text});
    r2.io.drain();
    r2.poll();
    CHECK(r2.local.offered == std::vector<ClipKind>{ClipKind::Text});
    CHECK_EQ(r2.io.requests.load(), 0);
}

void test_files_to_server()
{
    const std::string src = make_dir("src");
    make_dir("src/dir");
    make_dir("src/dir/sub");
    write_file(src + "/dir/one.txt", "first");
    write_file(src + "/dir/sub/two.bin", std::string(3000, 'z'));
    write_file(src + "/top.txt", "top");
    write_file(g_base + "/outside.txt", "outside");
    const bool links = make_link(g_base + "/outside.txt", src + "/dir/link");
#if !defined(_WIN32)
    CHECK(links);
#endif
    if (!links)
        std::printf("no symbolic links here: link checks skipped\n");
    ClipSync::Config c;
    c.max_serve_chunk = 1024;
    Rig r(c);
    r.sync->on_ready();
    r.local.count++;
    r.local.held = {ClipKind::Files};
    r.local.paths = {src + "/dir", src + "/top.txt", src + "/missing"};
    r.poll();
    CHECK(r.io.announced.size() == 1 && r.io.announced[0] == std::vector<ClipKind>{ClipKind::Files});
    r.sync->on_data_request(1, ClipKind::Files);
    r.poll();
    CHECK(r.io.provided.count(1) && r.io.provided[1]);
    if (r.io.provided[1]) {
        const auto& f = r.io.provided[1]->files;
        // depth first, sorted, the link left out
        CHECK_EQ(f.size(), 5u);
        if (f.size() == 5) {
            CHECK(f[0].path == "dir" && f[0].directory);
            CHECK(f[1].path == "dir/one.txt" && f[1].size == 5 && f[1].has_size);
            CHECK(f[2].path == "dir/sub" && f[2].directory);
            CHECK(f[3].path == "dir/sub/two.bin" && f[3].size == 3000);
            CHECK(f[4].path == "top.txt");
        }
    }
    auto ask = [&](uint32_t stream, uint32_t index, uint32_t flags, uint64_t pos, uint32_t n) {
        FileContentsRequest q;
        q.stream_id = stream;
        q.index = index;
        q.flags = flags;
        q.position = pos;
        q.requested = n;
        r.sync->on_file_contents_request(q);
        r.io.drain();
        return r.io.file_answers[stream];
    };
    const auto size = ask(1, 3, kFileContentsSize, 0, 8);
    CHECK(size && *size == (Bytes{0xB8, 0x0B, 0, 0, 0, 0, 0, 0}));
    const auto part = ask(2, 1, kFileContentsRange, 1, 3);
    CHECK(part && std::string(part->begin(), part->end()) == "irs");
    // at most max_serve_chunk at once
    const auto big = ask(3, 3, kFileContentsRange, 0, 100000);
    CHECK(big && big->size() == 1024);
    // past the end: empty
    const auto end = ask(4, 1, kFileContentsRange, 100, 3);
    CHECK(end && end->empty());
    // a directory, an index out of range, bad flags: refused
    CHECK(!ask(5, 0, kFileContentsRange, 0, 3));
    CHECK(!ask(6, 99, kFileContentsRange, 0, 3));
    CHECK(!ask(7, 1, 0, 0, 3));
    CHECK(!ask(8, 1, kFileContentsSize | kFileContentsRange, 0, 3));
    CHECK(!ask(9, 1, kFileContentsRange, ~0ull, 3));
    // a file swapped for a link after the list: not followed
    if (links) {
        ::remove((src + "/top.txt").c_str());
        CHECK(make_link(g_base + "/outside.txt", src + "/top.txt"));
        CHECK(!ask(10, 4, kFileContentsRange, 0, 3));
    }
    // nothing to serve: refused
    r.local.paths = {src + "/missing"};
    r.sync->on_data_request(2, ClipKind::Files);
    r.poll();
    CHECK(r.io.provided.count(2) && !r.io.provided[2]);
    CHECK(!ask(11, 1, kFileContentsRange, 0, 3));
}

void test_cache_cleanup()
{
    const std::string cache = make_dir("cache3");
    make_dir("cache3/" + std::to_string(pid()) + "-1");
    make_dir("cache3/2147483646-1");  // no such process (most likely)
    make_dir("cache3/2147483646-1/x");
    make_dir("cache3/notours");
    make_dir("cache3/12-");
    make_dir("cache3/99999999999-1");
    CHECK_EQ(clip_cache_cleanup(cache), 1);
    CHECK(exists(cache + "/" + std::to_string(pid()) + "-1"));
    CHECK(!exists(cache + "/2147483646-1"));
    CHECK(exists(cache + "/notours") && exists(cache + "/12-") && exists(cache + "/99999999999-1"));
    CHECK_EQ(clip_cache_cleanup(g_base + "/none"), 0);
    CHECK(!clip_default_cache_dir().empty());
}

// many pastes and changes from several threads at once (for TSan)
void test_concurrency()
{
    ClipSync::Config c;
    c.data_timeout_ms = 2000;
    Rig r(c);
    r.sync->on_ready();
    r.io.answers[ClipKind::Text] = text_data(ClipKind::Text, "t");
    std::atomic<bool> stop{false};
    std::thread server([&] {
        for (int i = 0; i < 300; i++) {
            r.io.queue([&r, i] {
                r.sync->on_remote_formats({ClipKind::Text});
                r.sync->on_data_request(static_cast<uint64_t>(i), ClipKind::Text);
            });
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        stop = true;
    });
    int fetched = 0;
    // held up while the server's thread ran: one more round gets its text
    const auto t0 = std::chrono::steady_clock::now();
    while (!stop || (fetched == 0 && ms_since(t0) < kNeverMs)) {
        r.sync->poll(r.local);
        if (r.local.provider && r.local.provider->fetch(ClipKind::Text))
            fetched++;
    }
    server.join();
    r.io.drain();
    r.poll();
    CHECK(fetched > 0);
    CHECK_EQ(r.io.provided.size(), 300u);
}

}  // namespace

// The application that copied does not answer (seen: NSPasteboard waiting
// for its owner, forever): the UI thread goes on, the answer comes when the
// read does, and a ClipSync dropped meanwhile is left alone by the reader.
void test_owner_not_answering()
{
    std::mutex mx;
    std::condition_variable cv;
    bool release = false;
    auto block = [&] {
        std::unique_lock lk(mx);
        cv.wait(lk, [&] { return release; });
    };
    auto open = [&] {
        {
            std::lock_guard lk(mx);
            release = true;
        }
        cv.notify_all();
    };
    {
        Rig r;
        r.sync->on_ready();
        r.local.copy(ClipKind::Text, "slow");
        r.poll();
        r.local.before_read = block;
        r.sync->on_data_request(5, ClipKind::Text);
        // poll() on another thread: it must return while the read waits
        std::atomic<bool> returned{false};
        std::thread ui([&] {
            r.sync->poll(r.local);
            returned = true;
        });
        CHECK(wait_until([&] { return returned.load(); }));
        CHECK(!r.sync->wait_reads(50));  // still waiting for the owner
        r.io.drain();
        CHECK(!r.io.provided.count(5));
        open();
        ui.join();
        CHECK(r.sync->wait_reads(kNeverMs));
        r.io.drain();
        CHECK(r.io.provided.count(5) && r.io.provided[5] && r.io.provided[5]->text == "slow");
        r.local.before_read = nullptr;
    }
    // dropped while a read waits: the reader finds it gone and does nothing
    release = false;
    std::atomic<int> after{0};
    {
        auto r = std::make_unique<Rig>();
        r->sync->on_ready();
        r->local.copy(ClipKind::Text, "late");
        r->poll();
        r->local.before_read = [&] {
            block();
            after++;
        };
        r->sync->on_data_request(6, ClipKind::Text);
        r->sync->poll(r->local);
        CHECK(wait_until([&] { return r->local.reads == 1; }));
        // the read waits: drop the ClipSync now, then let the read finish
        r->sync->close();
        r->io.drain();
        r->sync.reset();
        open();
        // the read out of the FakeLocal before it goes (TSan saw it still reading at the end)
        CHECK(wait_until([&] { return r->local.reads_returned == 1; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the reader past read_job's check
        CHECK(after == 1);
        CHECK(!r->io.provided.count(6));  // nothing posted for the gone one
        r->local.before_read = nullptr;
    }
}

int main()
{
    std::error_code ec;
    const fs::path base = fs::absolute("test_clip_sync." + std::to_string(pid()));
    fs::remove_all(base, ec);
    if (!fs::create_directory(base, ec))
        return 1;
    const std::u8string b = fs::canonical(base).generic_u8string();
    g_base.assign(b.begin(), b.end());
    test_local_to_server();
    test_server_to_local();
    test_both_change();
    test_timeouts();
    test_close_while_waiting();
    test_files_from_server();
    test_files_from_server_refused();
    test_files_to_server();
    test_cache_cleanup();
    test_concurrency();
    test_owner_not_answering();
    fs::remove_all(native(g_base), ec);
    return test::result();
}
