// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/clip_sync.h"

#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <functional>
#include <thread>

namespace urdpc {

namespace {

constexpr size_t kKeepDone = 2;  // finished downloads a process keeps
std::atomic<uint32_t> g_dir_counter{0};

bool has_kind(const std::vector<ClipKind>& v, ClipKind k) { return std::find(v.begin(), v.end(), k) != v.end(); }

bool write_all(int fd, const uint8_t* p, size_t n)
{
    while (n > 0) {
        const ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return false;
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

bool mkdirs(const std::string& path)
{
    size_t i = 0;
    while (i <= path.size()) {
        const size_t j = path.find('/', i);
        const size_t end = j == std::string::npos ? path.size() : j;
        const std::string cur = path.substr(0, end);
        if (!cur.empty() && mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST)
            return false;
        if (j == std::string::npos)
            break;
        i = j + 1;
    }
    struct stat st{};
    return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Opens (creating as needed) the directory of rel's parent below root_fd,
// never following links; *leaf gets the last component. -1 on failure.
int open_parent(int root_fd, const std::string& rel, std::string* leaf)
{
    int fd = dup(root_fd);
    if (fd < 0)
        return -1;
    size_t i = 0;
    for (;;) {
        const size_t j = rel.find('/', i);
        if (j == std::string::npos) {
            *leaf = rel.substr(i);
            return fd;
        }
        const std::string c = rel.substr(i, j - i);
        if (mkdirat(fd, c.c_str(), 0700) != 0 && errno != EEXIST) {
            ::close(fd);
            return -1;
        }
        const int next = openat(fd, c.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(fd);
        if (next < 0)
            return -1;
        fd = next;
        i = j + 1;
    }
}

int remove_entry(const char* path, const struct stat*, int, struct FTW*) { return ::remove(path); }

void remove_tree(const std::string& dir)
{
    if (!dir.empty())
        nftw(dir.c_str(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

// a local entry and what is below it, depth first; false: too many
bool walk(const std::string& abs, const std::string& rel, std::vector<ClipFile>* files,
          std::vector<std::string>* where)
{
    DIR* d = opendir(abs.c_str());
    if (!d)
        return true;
    std::vector<std::string> names;
    while (dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        if (n != "." && n != "..")
            names.push_back(n);
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    for (const auto& n : names) {
        if (files->size() >= kMaxClipFiles)
            return false;
        const std::string a = abs + "/" + n;
        struct stat st{};
        if (lstat(a.c_str(), &st) != 0)
            continue;
        const auto r = clip_safe_relative_path(rel + "/" + n);
        if (!r)
            continue;  // a name the other side cannot take
        ClipFile f;
        f.path = *r;
        f.write_time = clip_unix_to_filetime(st.st_mtime);
        if (S_ISDIR(st.st_mode)) {
            f.directory = true;
            files->push_back(f);
            where->push_back(a);
            if (!walk(a, *r, files, where))
                return false;
        } else if (S_ISREG(st.st_mode)) {
            f.size = static_cast<uint64_t>(st.st_size);
            f.has_size = true;
            files->push_back(f);
            where->push_back(a);
        }
    }
    return true;
}

}  // namespace

int clip_cache_cleanup(const std::string& cache_dir)
{
    DIR* d = opendir(cache_dir.c_str());
    if (!d)
        return 0;
    std::vector<std::string> gone;
    while (dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        const size_t dash = n.find('-');
        if (dash == std::string::npos || dash == 0 || dash > 10 || n.find_first_not_of("0123456789") != dash ||
            n.size() == dash + 1 || n.find_first_not_of("0123456789", dash + 1) != std::string::npos)
            continue;  // not ours
        const long pid = std::strtol(n.substr(0, dash).c_str(), nullptr, 10);
        if (pid <= 0 || pid > INT_MAX)
            continue;
        if (kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM)
            continue;  // still there
        gone.push_back(cache_dir + "/" + n);
    }
    closedir(d);
    for (const auto& g : gone)
        remove_tree(g);
    return static_cast<int>(gone.size());
}

std::string clip_default_cache_dir()
{
    const char* home = std::getenv("HOME");
#ifdef __APPLE__
    if (!home || !*home)
        return {};
    return std::string(home) + "/Library/Caches/urdpc/clipboard";
#else
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    if (xdg && *xdg == '/')
        return std::string(xdg) + "/urdpc/clipboard";
    if (!home || !*home)
        return {};
    return std::string(home) + "/.cache/urdpc/clipboard";
#endif
}

bool clip_list_local_files(const std::vector<std::string>& paths, std::vector<ClipFile>* files,
                           std::vector<std::string>* where)
{
    files->clear();
    where->clear();
    for (const auto& p : paths) {
        char* real = realpath(p.c_str(), nullptr);
        if (!real)
            continue;
        const std::string abs = real;
        free(real);
        struct stat st{};
        if (stat(abs.c_str(), &st) != 0)
            continue;
        const auto r = clip_safe_relative_path(abs.substr(abs.rfind('/') + 1));
        if (!r)
            continue;
        ClipFile f;
        f.path = *r;
        f.write_time = clip_unix_to_filetime(st.st_mtime);
        if (S_ISDIR(st.st_mode)) {
            f.directory = true;
            files->push_back(f);
            where->push_back(abs);
            if (!walk(abs, *r, files, where))
                return false;
        } else if (S_ISREG(st.st_mode)) {
            f.size = static_cast<uint64_t>(st.st_size);
            f.has_size = true;
            files->push_back(f);
            where->push_back(abs);
        }
        if (files->size() > kMaxClipFiles)
            return false;
    }
    return !files->empty();
}

ClipSync::ClipSync(Config cfg, Post post, std::function<void()> wake_ui)
    : cfg_(std::move(cfg)), post_(std::move(post)), wake_ui_(std::move(wake_ui))
{
}

ClipSync::~ClipSync()
{
    {
        // the reader thread touches this only with reader_->mx held and
        // alive set; it is detached, a read may never return
        std::lock_guard lk(reader_->mx);
        reader_->alive = false;
    }
    reader_->cv.notify_all();
    std::lock_guard lk(mx_);
    closed_ = true;
    if (dl_.running)
        end_download_locked(false);
}

bool ClipSync::wait_reads(int ms)
{
    std::unique_lock lk(reader_->mx);
    return reader_->cv.wait_for(lk, std::chrono::milliseconds(ms),
                                [&] { return reader_->jobs.empty() && !reader_->busy; });
}

void ClipSync::log(const std::string& m) const
{
    if (cfg_.log)
        cfg_.log("clipboard: " + m);
}

uint64_t ClipSync::now_ms()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

std::string ClipSync::last_download_dir() const
{
    std::lock_guard lk(mx_);
    return last_dir_;
}

void ClipSync::close()
{
    {
        std::lock_guard lk(mx_);
        closed_ = true;
        if (dl_.running)
            end_download_locked(false);
    }
    cv_.notify_all();
}

// --- I/O thread ---

void ClipSync::on_ready()
{
    {
        std::lock_guard lk(mx_);
        ready_ = true;
        announce_ = true;
    }
    wake_ui_();
}

void ClipSync::on_remote_formats(const std::vector<ClipKind>& kinds)
{
    {
        std::lock_guard lk(mx_);
        if (closed_)
            return;
        remote_kinds_ = kinds;
        const uint64_t gen = ++remote_gen_;
        cache_.clear();
        remote_files_.clear();
        remote_top_.clear();
        list_request_.reset();
        if (dl_.running) {
            end_download_locked(false);  // for the previous clipboard
            cv_.notify_all();
        }
        list_state_ = ListState::None;
        if (has_kind(kinds, ClipKind::Files)) {
            if (cfg_.cache_dir.empty()) {
                list_state_ = ListState::Failed;
            } else {
                // the list says how many entries to offer here: fetched now
                list_state_ = ListState::Waiting;
                post_([this, gen](ClipLink& l) {
                    const auto id = l.request(ClipKind::Files);
                    bool wake = false;
                    {
                        std::lock_guard g(mx_);
                        if (gen != remote_gen_ || list_state_ != ListState::Waiting)
                            return;
                        if (id) {
                            list_request_ = id;
                        } else {
                            list_state_ = ListState::Failed;
                            wake = true;
                        }
                    }
                    if (wake)
                        wake_ui_();
                });
            }
        }
    }
    wake_ui_();
}

void ClipSync::on_data_request(uint64_t serial, ClipKind kind)
{
    {
        std::lock_guard lk(mx_);
        if (closed_)
            return;
        data_requests_.emplace_back(serial, kind);
    }
    wake_ui_();
}

void ClipSync::finish_slot(uint64_t token, std::optional<ClipData> d)
{
    const auto it = slots_.find(token);
    if (it == slots_.end())
        return;  // gave up waiting
    it->second.done = true;
    it->second.data = std::move(d);
    cv_.notify_all();
}

void ClipSync::on_data(uint64_t request, std::optional<ClipData> data)
{
    bool wake = false;
    {
        std::lock_guard lk(mx_);
        if (list_request_ && request == *list_request_) {
            list_request_.reset();
            wake = true;
            uint64_t total = 0;
            bool ok = data && data->kind == ClipKind::Files && !data->files.empty();
            for (const auto& f : ok ? data->files : std::vector<ClipFile>{}) {
                if (clip_safe_relative_path(f.path) != f.path) {
                    log("an unsafe file name");  // the decoder refuses them; checked again
                    ok = false;
                    break;
                }
                if (f.directory)
                    continue;
                if (!f.has_size) {
                    log("a file without its size");
                    ok = false;
                    break;
                }
                total += f.size;
                if (total > cfg_.max_download_bytes) {
                    log("files over the size limit");
                    ok = false;
                    break;
                }
            }
            if (ok) {
                remote_files_ = std::move(data->files);
                for (const auto& f : remote_files_) {
                    const std::string first = f.path.substr(0, f.path.find('/'));
                    if (std::find(remote_top_.begin(), remote_top_.end(), first) == remote_top_.end())
                        remote_top_.push_back(first);
                }
                list_state_ = ListState::Ready;
            } else {
                list_state_ = ListState::Failed;
            }
        } else {
            const auto it = slot_of_request_.find(request);
            if (it != slot_of_request_.end()) {
                const uint64_t token = it->second;
                slot_of_request_.erase(it);
                finish_slot(token, std::move(data));
            }
        }
    }
    if (wake)
        wake_ui_();
}

void ClipSync::on_file_contents_request(const FileContentsRequest& r)
{
    std::optional<Bytes> out;
    const uint32_t which = r.flags & (kFileContentsSize | kFileContentsRange);
    Served s;
    bool have = false;
    {
        std::lock_guard lk(mx_);
        if (closed_)
            return;
        if (r.index < served_.size()) {
            s = served_[r.index];
            have = true;
        }
    }
    if (have && !s.directory && (which == kFileContentsSize || which == kFileContentsRange)) {
        const int fd = open(s.abs.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st{};
        if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
            if (which == kFileContentsSize) {
                Bytes b(8);
                const auto size = static_cast<uint64_t>(st.st_size);
                for (int i = 0; i < 8; i++)
                    b[static_cast<size_t>(i)] = static_cast<uint8_t>(size >> (8 * i));
                out = std::move(b);
            } else if (r.position <= static_cast<uint64_t>(LLONG_MAX)) {
                const uint32_t want = std::min(r.requested, cfg_.max_serve_chunk);
                Bytes b(want);
                size_t got = 0;
                while (got < want) {
                    const ssize_t n = pread(fd, b.data() + got, want - got, static_cast<off_t>(r.position + got));
                    if (n < 0 && errno == EINTR)
                        continue;
                    if (n <= 0)
                        break;
                    got += static_cast<size_t>(n);
                }
                b.resize(got);
                out = std::move(b);
            }
        }
        if (fd >= 0)
            ::close(fd);
    }
    const uint32_t id = r.stream_id;
    post_([id, out = std::move(out)](ClipLink& l) { l.provide_file_contents(id, out); });
}

void ClipSync::on_file_contents(uint32_t stream_id, std::optional<Bytes> data)
{
    std::lock_guard lk(mx_);
    if (!dl_.running || !dl_.on_wire || stream_id != dl_.stream_id || dl_.fd < 0)
        return;  // nobody asked for it (any more)
    dl_.on_wire = false;
    const ClipFile& f = dl_.files[dl_.index];
    const uint64_t want = std::min<uint64_t>(cfg_.chunk_bytes, f.size - dl_.offset);
    if (!data || data->empty() || data->size() > want || !write_all(dl_.fd, data->data(), data->size())) {
        log("file contents failed: " + f.path);
        end_download_locked(false);
        return;
    }
    dl_.offset += data->size();
    dl_.progress_ms = now_ms();
    if (dl_.offset == f.size) {
        ::close(dl_.fd);
        dl_.fd = -1;
        dl_.index++;
        if (!open_next_file_locked()) {
            log("cannot create " + (dl_.index < dl_.files.size() ? dl_.files[dl_.index].path : std::string()));
            end_download_locked(false);
            return;
        }
        if (dl_.index >= dl_.files.size()) {
            end_download_locked(true);
            return;
        }
    }
    const uint64_t gen = dl_.gen;
    post_([this, gen](ClipLink& l) {
        std::lock_guard g(mx_);
        if (dl_.running && dl_.gen == gen && !dl_.on_wire && dl_.fd >= 0)
            request_chunk_locked(l);
    });
}

bool ClipSync::start_download_locked(ClipLink& link)
{
    if (cfg_.cache_dir.empty() || !mkdirs(cfg_.cache_dir))
        return false;
    dl_.root = cfg_.cache_dir + "/" + std::to_string(getpid()) + "-" + std::to_string(++g_dir_counter);
    if (mkdir(dl_.root.c_str(), 0700) != 0) {
        dl_.root.clear();  // not ours to remove
        return false;
    }
    dl_.root_fd = open(dl_.root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dl_.root_fd < 0)
        return false;
    dl_.files = remote_files_;
    for (const auto& t : remote_top_)
        dl_.top.push_back(dl_.root + "/" + t);
    if (!open_next_file_locked())
        return false;
    if (dl_.index >= dl_.files.size()) {
        end_download_locked(true);  // only directories and empty files
        return true;
    }
    request_chunk_locked(link);
    return true;
}

// Creates directories and empty files up to the next file with contents,
// and opens that one. False on failure.
bool ClipSync::open_next_file_locked()
{
    while (dl_.index < dl_.files.size()) {
        const ClipFile& f = dl_.files[dl_.index];
        std::string leaf;
        const int dir = open_parent(dl_.root_fd, f.path, &leaf);
        if (dir < 0)
            return false;
        if (f.directory) {
            const bool ok = mkdirat(dir, leaf.c_str(), 0700) == 0 || errno == EEXIST;
            struct stat st{};
            const bool is_dir = ok && fstatat(dir, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode);
            ::close(dir);
            if (!is_dir)
                return false;
            dl_.index++;
            continue;
        }
        const int fd = openat(dir, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        ::close(dir);
        if (fd < 0)
            return false;  // twice the same name, or something in the way
        if (f.size == 0) {
            ::close(fd);
            dl_.index++;
            continue;
        }
        dl_.fd = fd;
        dl_.offset = 0;
        return true;
    }
    return true;
}

void ClipSync::request_chunk_locked(ClipLink& link)
{
    const ClipFile& f = dl_.files[dl_.index];
    FileContentsRequest r;
    r.stream_id = next_stream_id_++;
    r.index = static_cast<uint32_t>(dl_.index);
    r.flags = kFileContentsRange;
    r.position = dl_.offset;
    r.requested = static_cast<uint32_t>(std::min<uint64_t>(cfg_.chunk_bytes, f.size - dl_.offset));
    dl_.stream_id = r.stream_id;
    dl_.on_wire = true;
    dl_.progress_ms = now_ms();
    link.request_file_contents(r);
}

void ClipSync::end_download_locked(bool ok)
{
    if (dl_.fd >= 0)
        ::close(dl_.fd);
    dl_.fd = -1;
    if (dl_.root_fd >= 0)
        ::close(dl_.root_fd);
    dl_.root_fd = -1;
    dl_.running = false;
    dl_.on_wire = false;
    if (!ok) {
        dl_.failed = true;
        remove_tree(dl_.root);
        cv_.notify_all();
        return;
    }
    dl_.done = true;
    // the previous clipboard's stays too (a paste may still copy from it)
    done_dirs_.push_back(dl_.root);
    while (done_dirs_.size() > kKeepDone) {
        remove_tree(done_dirs_.front());
        done_dirs_.pop_front();
    }
    last_dir_ = dl_.root;
    log("received " + std::to_string(dl_.files.size()) + " file(s) in " + dl_.root);
    cv_.notify_all();
}

// --- UI thread ---

// the reader thread; `self` may be gone: used only with r->alive, under r->mx
void ClipSync::read_job(const std::shared_ptr<Reader>& r, ClipSync* self, const ReadJob& job)
{
    std::optional<ClipData> d;
    std::vector<ClipFile> files;
    std::vector<std::string> where;
    bool listed = false;
    if (!job.holds_ours) {
        if (job.kind == ClipKind::Files)
            listed = clip_list_local_files(job.local->file_paths(), &files, &where);
        else
            d = job.local->read(job.kind);
    }
    std::lock_guard rl(r->mx);
    if (!r->alive)
        return;
    if (job.kind == ClipKind::Files && !job.holds_ours) {
        std::vector<Served> served;
        if (listed) {
            served.reserve(where.size());
            for (size_t i = 0; i < where.size(); i++)
                served.push_back({where[i], files[i].directory});
            ClipData fd;
            fd.kind = ClipKind::Files;
            fd.files = std::move(files);
            d = std::move(fd);
        }
        std::lock_guard lk(self->mx_);
        self->served_ = std::move(served);
    }
    self->post_([serial = job.serial, d = std::move(d)](ClipLink& l) { l.provide(serial, d); });
}

void ClipSync::poll(LocalClipboard& local)
{
    std::deque<std::pair<uint64_t, ClipKind>> requests;
    bool ready = false;
    bool announce = false;
    std::optional<uint64_t> ours;
    {
        std::lock_guard lk(mx_);
        if (closed_)
            return;
        requests.swap(data_requests_);
        ready = ready_;
        announce = announce_;
        announce_ = false;
        ours = ours_count_;
    }
    const uint64_t count = local.change_count();
    const bool holds_ours = ours && count == *ours;

    // the server pastes ours: read on the reader thread, the application
    // that copied may take long or never answer (the UI goes on meanwhile)
    if (!requests.empty()) {
        {
            std::lock_guard lk(reader_->mx);
            for (const auto& req : requests)
                reader_->jobs.push_back({req.first, req.second, &local, holds_ours});
        }
        reader_->cv.notify_all();
        if (!reader_started_) {
            reader_started_ = true;
            std::thread([r = reader_, this] {
                std::unique_lock lk(r->mx);
                while (true) {
                    r->cv.wait(lk, [&] { return !r->alive || !r->jobs.empty(); });
                    if (!r->alive)
                        return;
                    const ReadJob job = r->jobs.front();
                    r->jobs.pop_front();
                    r->busy = true;
                    lk.unlock();
                    // the ClipSync may go meanwhile: read_job checks
                    read_job(r, this, job);
                    lk.lock();
                    r->busy = false;
                    r->cv.notify_all();
                }
            }).detach();
        }
    }

    // copied here: tell the server
    if (ready) {
        bool changed;
        {
            std::lock_guard lk(mx_);
            changed = announce || !seen_any_ || count != seen_count_;
            seen_any_ = true;
            seen_count_ = count;
        }
        if (changed && !holds_ours) {
            const std::vector<ClipKind> kinds = local.kinds();
            post_([kinds](ClipLink& l) { l.local_changed(kinds); });
            if (!kinds.empty()) {
                // ours wins over a server's clipboard not offered here yet
                std::lock_guard lk(mx_);
                offered_gen_ = remote_gen_;
            }
        }
    }

    // copied on the server: offer it here
    std::vector<ClipKind> kinds;
    size_t items = 0;
    {
        std::lock_guard lk(mx_);
        if (remote_gen_ == offered_gen_ || list_state_ == ListState::Waiting)
            return;
        offered_gen_ = remote_gen_;
        kinds = remote_kinds_;
        if (list_state_ != ListState::Ready)
            std::erase(kinds, ClipKind::Files);
        items = remote_top_.size();
    }
    std::optional<uint64_t> left;
    if (!kinds.empty())
        left = local.offer(kinds, items, this);
    else if (local.change_count() == ours.value_or(~0ull))
        left = local.clear();  // the server's is gone, and nothing replaces it
    if (left) {
        std::lock_guard lk(mx_);
        ours_count_ = left;
        seen_count_ = *left;
        seen_any_ = true;
    }
}

void ClipSync::detach(LocalClipboard& local)
{
    std::optional<uint64_t> ours;
    {
        std::lock_guard lk(mx_);
        ours = ours_count_;
        ours_count_.reset();
    }
    if (ours && local.change_count() == *ours)
        local.clear();
}

std::optional<ClipData> ClipSync::fetch(ClipKind kind)
{
    std::unique_lock lk(mx_);
    if (closed_ || kind == ClipKind::Files || !has_kind(remote_kinds_, kind))
        return std::nullopt;
    if (const auto c = cache_.find(kind); c != cache_.end())
        return c->second;
    const uint64_t gen = remote_gen_;
    const uint64_t token = next_token_++;
    slots_[token] = {};
    lk.unlock();
    post_([this, token, kind](ClipLink& l) {
        const auto id = l.request(kind);
        std::lock_guard g(mx_);
        if (!id)
            finish_slot(token, std::nullopt);
        else if (slots_.count(token))
            slot_of_request_[*id] = token;
    });
    lk.lock();
    cv_.wait_for(lk, std::chrono::milliseconds(cfg_.data_timeout_ms),
                 [&] { return closed_ || slots_[token].done; });
    Slot s = std::move(slots_[token]);
    slots_.erase(token);
    std::erase_if(slot_of_request_, [token](const auto& p) { return p.second == token; });
    if (!s.done) {
        log(std::string("the server does not answer for ") + clip_kind_name(kind));
        return std::nullopt;
    }
    if (s.data && s.data->kind != kind)
        s.data.reset();
    if (s.data && gen == remote_gen_)
        cache_[kind] = *s.data;
    return s.data;
}

std::optional<std::vector<std::string>> ClipSync::fetch_files()
{
    std::unique_lock lk(mx_);
    if (closed_ || list_state_ != ListState::Ready)
        return std::nullopt;
    const uint64_t gen = remote_gen_;
    if (dl_.gen == gen && dl_.done)
        return dl_.top;
    if (!(dl_.gen == gen && dl_.running)) {
        if (dl_.running)
            end_download_locked(false);
        dl_ = Download{};
        dl_.gen = gen;
        dl_.running = true;
        dl_.progress_ms = now_ms();
        post_([this, gen](ClipLink& l) {
            std::lock_guard g(mx_);
            if (!dl_.running || dl_.gen != gen)
                return;
            if (!start_download_locked(l)) {
                log("cannot store the files in " + cfg_.cache_dir);
                end_download_locked(false);
            }
        });
    }
    for (;;) {
        cv_.wait_for(lk, std::chrono::milliseconds(std::min<uint32_t>(100, cfg_.chunk_timeout_ms)));
        if (closed_ || dl_.gen != gen || dl_.failed)
            return std::nullopt;
        if (dl_.done)
            return dl_.top;
        if (now_ms() - dl_.progress_ms > cfg_.chunk_timeout_ms) {
            log("the server does not send the files");
            end_download_locked(false);
            return std::nullopt;
        }
    }
}

}  // namespace urdpc
