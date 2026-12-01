// SPDX-License-Identifier: GPL-3.0-or-later
// ClipSync driven by any sequence of UI-thread calls (poll, fetch,
// fetch_files, the system clipboard changing) and server events, with a
// fake server on a real I/O thread answering from the second part of the
// input: wrong kinds, hostile file lists, short, long or missing chunks,
// stale ids, silence. Runs in the current directory: a fixture of local
// files (with links) and a download cache below it.
// Checks: the fixture is never changed; every path fetch_files hands out is
// inside the cache and not a link; downloads hold only private regular
// files and directories, never links; at most two downloads stay; nothing
// served is over the chunk limit; fetch returns only the kind asked for.
#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <sys/stat.h>
#include <unistd.h>

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

#include "app/clip_sync.h"

using namespace urdpc;

#define MUST(c)                                                         \
    do {                                                                \
        if (!(c)) {                                                     \
            std::fprintf(stderr, "MUST failed: %s line %d\n", #c, __LINE__); \
            __builtin_trap();                                           \
        }                                                               \
    } while (0)

namespace {

constexpr uint32_t kServeChunk = 4096;

struct Input
{
    const uint8_t* p = nullptr;
    size_t n = 0;
    bool empty() const { return n == 0; }
    uint8_t u8()
    {
        if (!n)
            return 0;
        n--;
        return *p++;
    }
    uint32_t u32()
    {
        uint32_t v = 0;
        for (int i = 0; i < 4; i++)
            v |= static_cast<uint32_t>(u8()) << (8 * i);
        return v;
    }
    Bytes bytes(size_t max)
    {
        size_t len = u8();
        if (len == 255)
            len = u32();
        len = std::min({len, n, max});
        Bytes b(p, p + len);
        p += len;
        n -= len;
        return b;
    }
};

const ClipKind kKinds[] = {ClipKind::Text, ClipKind::Html, ClipKind::Rtf, ClipKind::Image, ClipKind::Files};

std::vector<ClipKind> some_kinds(Input& in)
{
    std::vector<ClipKind> k;
    const uint8_t mask = in.u8();
    for (int i = 0; i < 5; i++)
        if (mask & (1 << i))
            k.push_back(kKinds[i]);
    return k;
}

std::string some_name(Input& in)
{
    static const char* const names[] = {"a",     "a/b",  "dir",    "dir/x", "../evil", "/abs", "a\\b", "",
                                        ".",     "x/..", "a//b",   "dir/",  "b",       "c/d/e", "..",  "con",
                                        "a/b/c", "x.txt", "dir/y", "a/.."};
    const uint8_t c = in.u8();
    if (c < 200)
        return names[c % (sizeof(names) / sizeof(names[0]))];
    const Bytes b = in.bytes(300);
    return std::string(b.begin(), b.end());
}

// what the server answers for a data request
std::optional<ClipData> server_data(Input& in, ClipKind asked)
{
    const uint8_t c = in.u8();
    if (c % 8 == 0)
        return std::nullopt;
    ClipData d;
    d.kind = c % 8 == 1 ? kKinds[in.u8() % 5] : asked;  // now and then the wrong kind
    if (d.kind == ClipKind::Files) {
        const uint8_t n = in.u8() % 8;
        for (uint8_t i = 0; i < n; i++) {
            ClipFile f;
            f.path = some_name(in);
            f.directory = in.u8() & 1;
            const uint8_t s = in.u8();
            f.size = s < 240 ? s * 97u : (s == 255 ? ~0ull : in.u32());
            f.has_size = (in.u8() & 7) != 0;
            d.files.push_back(f);
        }
    } else {
        const Bytes b = in.bytes(4096);
        d.text.assign(b.begin(), b.end());
        d.bytes = b;
    }
    return d;
}

// the system clipboard, in memory; its files are paths into the fixture.
// read() and file_paths() run on ClipSync's reader thread (LocalClipboard's
// contract), the rest on the UI thread: `mx` guards what both touch.
struct FakeLocal : LocalClipboard
{
    std::mutex mx;
    uint64_t count = 1;
    std::vector<ClipKind> held;
    std::vector<std::string> paths;
    ClipProvider* provider = nullptr;
    size_t items = 0;

    uint64_t change_count() override { return count; }
    std::vector<ClipKind> kinds() override
    {
        std::lock_guard lk(mx);
        return held;
    }
    std::optional<ClipData> read(ClipKind kind) override
    {
        MUST(kind != ClipKind::Files);
        std::lock_guard lk(mx);
        if (std::find(held.begin(), held.end(), kind) == held.end())
            return std::nullopt;
        ClipData d;
        d.kind = kind;
        d.text = "local";
        d.bytes = {1, 2, 3};
        return d;
    }
    std::vector<std::string> file_paths() override
    {
        std::lock_guard lk(mx);
        return paths;
    }
    uint64_t offer(const std::vector<ClipKind>& k, size_t n, ClipProvider* p) override
    {
        MUST(!k.empty());
        std::lock_guard lk(mx);
        held = k;
        items = n;
        provider = p;
        paths.clear();
        return ++count;
    }
    uint64_t clear() override
    {
        std::lock_guard lk(mx);
        held.clear();
        paths.clear();
        provider = nullptr;
        return ++count;
    }
    // the user copies something here
    void copy(std::vector<ClipKind> k, std::vector<std::string> p)
    {
        std::lock_guard lk(mx);
        held = std::move(k);
        paths = std::move(p);
        provider = nullptr;
        count++;
    }
};

// the connection's I/O thread with a fake server behind ClipLink
struct Io : ClipLink
{
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<void()>> q;
    bool stop = false;
    bool busy = false;
    ClipSync* sync = nullptr;
    Input server;  // touched on the I/O thread only
    uint64_t next_id = 1;
    std::thread t;

    void start()
    {
        t = std::thread([this] {
            std::unique_lock lk(m);
            for (;;) {
                cv.wait(lk, [&] { return stop || !q.empty(); });
                if (q.empty())
                    break;
                auto f = std::move(q.front());
                q.pop_front();
                busy = true;
                lk.unlock();
                f();
                lk.lock();
                busy = false;
                cv.notify_all();
            }
        });
    }
    void post(std::function<void()> f)
    {
        {
            std::lock_guard lk(m);
            q.push_back(std::move(f));
        }
        cv.notify_all();
    }
    void drain()
    {
        std::unique_lock lk(m);
        cv.wait(lk, [&] { return q.empty() && !busy; });
    }
    void finish()
    {
        {
            std::lock_guard lk(m);
            stop = true;
        }
        cv.notify_all();
        t.join();
    }

    // ClipLink: the server's side
    void local_changed(const std::vector<ClipKind>&) override {}
    void provide(uint64_t, const std::optional<ClipData>& d) override
    {
        if (d && d->kind == ClipKind::Files)
            MUST(d->files.size() <= kMaxClipFiles);
    }
    std::optional<uint64_t> request(ClipKind kind) override
    {
        const uint8_t c = server.u8();
        if (c % 8 == 0)
            return std::nullopt;
        const uint64_t id = next_id++;
        if (c % 8 == 1)
            return id;  // never answered
        auto d = server_data(server, kind);
        const uint64_t answer_id = c % 8 == 2 ? id + 1 : id;  // now and then someone else's
        post([this, answer_id, d] { sync->on_data(answer_id, d); });
        if (c % 8 == 3)
            post([this, id, d] { sync->on_data(id, d); });  // twice
        return id;
    }
    void request_file_contents(const FileContentsRequest& r) override
    {
        MUST(r.flags == kFileContentsRange);
        MUST(r.requested > 0);
        const uint8_t c = server.u8();
        std::optional<Bytes> d;
        uint32_t sid = r.stream_id;
        switch (c % 10) {
        case 0:
            return;  // silence
        case 1:
            break;  // refused
        case 2:
            d = Bytes{};
            break;
        case 3:
            d = Bytes(r.requested + 1u, 'L');  // too long
            break;
        case 4:
            d = Bytes(std::max<uint32_t>(1, r.requested / 2), 'h');  // short: more chunks
            break;
        case 5:
            sid++;  // the wrong stream
            d = Bytes(r.requested, 's');
            break;
        default:
            d = Bytes(r.requested, static_cast<uint8_t>('0' + c % 10));
            break;
        }
        post([this, sid, d] { sync->on_file_contents(sid, d); });
    }
    void provide_file_contents(uint32_t, const std::optional<Bytes>& d) override
    {
        if (d)
            MUST(d->size() <= kServeChunk);
    }
};

std::string g_fixture;
std::string g_cache;
std::map<std::string, std::string> g_fixture_files;  // path: contents

std::string read_file(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

void write_file(const std::string& p, size_t n, char c)
{
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << std::string(n, c);
}

int remove_entry(const char* path, const struct stat*, int, struct FTW*) { return ::remove(path); }

void setup()
{
    char* cwd = getcwd(nullptr, 0);
    MUST(cwd);
    const std::string base = cwd;
    free(cwd);
    g_fixture = base + "/fixture";
    g_cache = base + "/cache";
    nftw(g_fixture.c_str(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
    nftw(g_cache.c_str(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
    MUST(mkdir(g_fixture.c_str(), 0700) == 0);
    MUST(mkdir((g_fixture + "/dir").c_str(), 0700) == 0);
    MUST(mkdir((g_fixture + "/dir/sub").c_str(), 0700) == 0);
    write_file(g_fixture + "/a.txt", 100, 'a');
    write_file(g_fixture + "/dir/b.bin", 9000, 'b');
    write_file(g_fixture + "/dir/sub/c", 0, 'c');
    MUST(symlink("a.txt", (g_fixture + "/link").c_str()) == 0);
    MUST(symlink("sub", (g_fixture + "/dir/out").c_str()) == 0);
    for (const char* f : {"/a.txt", "/dir/b.bin", "/dir/sub/c"})
        g_fixture_files[g_fixture + f] = read_file(g_fixture + f);
}

std::vector<std::string> some_paths(Input& in)
{
    static const char* const rel[] = {"/a.txt", "/dir", "/link", "/dir/out", "/missing", "/dir/sub", "", "/dir/b.bin"};
    std::vector<std::string> p;
    const uint8_t n = in.u8() % 4;
    for (uint8_t i = 0; i < n; i++)
        p.push_back(g_fixture + rel[in.u8() % 8]);
    return p;
}

// downloads: private directories and regular files, nothing else
void check_tree(const std::string& dir)
{
    DIR* d = opendir(dir.c_str());
    MUST(d);
    std::vector<std::string> names;
    while (dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        if (n != "." && n != "..")
            names.push_back(n);
    }
    closedir(d);
    for (const auto& n : names) {
        const std::string p = dir + "/" + n;
        struct stat st{};
        MUST(lstat(p.c_str(), &st) == 0);
        MUST(S_ISDIR(st.st_mode) || S_ISREG(st.st_mode));
        MUST((st.st_mode & 077) == 0);
        if (S_ISDIR(st.st_mode))
            check_tree(p);
    }
}

void check_paths(const std::vector<std::string>& paths)
{
    for (const auto& p : paths) {
        MUST(p.compare(0, g_cache.size() + 1, g_cache + "/") == 0);
        MUST(p.find("/../") == std::string::npos);
        struct stat st{};
        if (lstat(p.c_str(), &st) == 0)  // gone if a newer download replaced it
            MUST(!S_ISLNK(st.st_mode));
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    static const bool ready = (setup(), true);
    (void)ready;
    if (size < 1)
        return 0;
    // the first byte splits the rest: UI calls, then the server's answers
    const size_t k = std::min(size - 1, static_cast<size_t>(data[0]) * (size - 1) / 255);
    Input ops{data + 1, k};
    auto io = std::make_unique<Io>();
    io->server = Input{data + 1 + k, size - 1 - k};

    ClipSync::Config cfg;
    cfg.cache_dir = g_cache;
    cfg.max_download_bytes = 64 * 1024;
    cfg.data_timeout_ms = 5;
    cfg.chunk_timeout_ms = 5;
    cfg.chunk_bytes = 3000;
    cfg.max_serve_chunk = kServeChunk;
    Io* iop = io.get();
    auto sync = std::make_unique<ClipSync>(
        cfg, [iop](std::function<void(ClipLink&)> fn) { iop->post([iop, fn = std::move(fn)] { fn(*iop); }); },
        [] {});
    io->sync = sync.get();
    io->start();
    ClipSync* s = sync.get();
    FakeLocal local;

    int steps = 0;
    while (!ops.empty() && steps++ < 64) {
        switch (ops.u8() % 13) {
        case 0:
            s->poll(local);
            break;
        case 1: {
            const ClipKind kind = kKinds[ops.u8() % 5];
            if (const auto d = s->fetch(kind))
                MUST(d->kind == kind);
            break;
        }
        case 2:
            if (const auto p = s->fetch_files())
                check_paths(*p);
            break;
        case 3:
            io->post([s] { s->on_ready(); });
            break;
        case 4: {
            const auto kinds = some_kinds(ops);
            io->post([s, kinds] { s->on_remote_formats(kinds); });
            break;
        }
        case 5: {
            const uint64_t serial = ops.u8();
            const ClipKind kind = kKinds[ops.u8() % 5];
            io->post([s, serial, kind] { s->on_data_request(serial, kind); });
            break;
        }
        case 6: {
            FileContentsRequest r;
            r.stream_id = ops.u8();
            r.index = ops.u8() % 16;
            r.flags = ops.u8() & 3;
            const uint8_t pos = ops.u8();
            r.position = pos < 250 ? pos * 37u : (pos == 255 ? ~0ull : (1ull << 63) + pos);
            const uint8_t req = ops.u8();
            r.requested = req < 250 ? req * 41u : ~0u;
            io->post([s, r] { s->on_file_contents_request(r); });
            break;
        }
        case 7: {
            const uint64_t id = ops.u8();
            const ClipKind kind = kKinds[ops.u8() % 5];
            auto d = server_data(ops, kind);
            io->post([s, id, d] { s->on_data(id, d); });
            break;
        }
        case 8: {
            const uint32_t sid = ops.u8();
            std::optional<Bytes> b;
            if (ops.u8() & 1)
                b = ops.bytes(4096);
            io->post([s, sid, b] { s->on_file_contents(sid, b); });
            break;
        }
        case 9:
            // copied here
            local.copy(some_kinds(ops), some_paths(ops));
            break;
        case 10:
            s->detach(local);
            break;
        case 11:
            io->drain();
            break;
        case 12:
            // something here pastes what the clipboard holds
            if (local.provider) {
                const ClipKind kind = kKinds[ops.u8() % 5];
                if (kind == ClipKind::Files) {
                    if (const auto p = local.provider->fetch_files())
                        check_paths(*p);
                } else if (const auto d = local.provider->fetch(kind)) {
                    MUST(d->kind == kind);
                }
            }
            break;
        }
    }
    // `local` ends with this call: the reader thread must be done with it
    // (the fake answers at once; in the app the clipboard outlives ClipSync)
    MUST(s->wait_reads(10000));
    s->close();
    io->finish();
    sync.reset();

    // nothing local was touched
    for (const auto& [p, c] : g_fixture_files)
        MUST(read_file(p) == c);
    struct stat st{};
    MUST(lstat((g_fixture + "/link").c_str(), &st) == 0 && S_ISLNK(st.st_mode));

    // the downloads left: at most two, clean
    if (DIR* d = opendir(g_cache.c_str())) {
        int dirs = 0;
        while (dirent* e = readdir(d))
            if (std::string(e->d_name) != "." && std::string(e->d_name) != "..")
                dirs++;
        closedir(d);
        MUST(dirs <= 2);
        check_tree(g_cache);
        nftw(g_cache.c_str(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
    }
    return 0;
}
