// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/gpu_fallback.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__linux__)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace urdpc {

namespace {

const char* const kActive = "URDPC_GPU_FALLBACK";  // "1" in the new image
#if defined(__linux__)
const char* const kLoginFd = "URDPC_GPU_FALLBACK_FD";     // the pipe's read end
const char* const kWindow = "URDPC_GPU_FALLBACK_WINDOW";  // WxH[,fullscreen]
#endif

// length-prefixed fields: any bytes in the password
void put(std::string* out, const std::string& v)
{
    *out += std::to_string(v.size());
    *out += ':';
    *out += v;
}

bool get(const std::string& s, size_t* pos, std::string* v)
{
    const size_t colon = s.find(':', *pos);
    if (colon == std::string::npos || colon == *pos || colon - *pos > 9)
        return false;
    size_t n = 0;
    for (size_t i = *pos; i < colon; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        n = n * 10 + static_cast<size_t>(s[i] - '0');
    }
    if (n > s.size() - colon - 1)
        return false;
    *v = s.substr(colon + 1, n);
    *pos = colon + 1 + n;
    return true;
}

}  // namespace

std::string gpu_fallback_encode(const GpuFallback& f)
{
    std::string out;
    put(&out, f.user);
    put(&out, f.password);
    return out;
}

std::optional<GpuFallback> gpu_fallback_decode(const std::string& s)
{
    GpuFallback f;
    size_t pos = 0;
    if (!get(s, &pos, &f.user) || !get(s, &pos, &f.password) || pos != s.size())
        return std::nullopt;
    return f;
}

bool gpu_fallback_active()
{
    const char* v = std::getenv(kActive);
    return v && std::strcmp(v, "1") == 0;
}

#if defined(__linux__)

bool gpu_fallback_restart(char** argv, const GpuFallback& f)
{
    const std::string login = gpu_fallback_encode(f);
    int p[2];
    if (pipe(p) != 0)
        return false;
    // the login fits the pipe's buffer (64 KiB) many times over: written
    // whole before the exec, read by the new image
    size_t done = 0;
    while (done < login.size()) {
        const ssize_t n = write(p[1], login.data() + done, login.size() - done);
        if (n <= 0) {
            close(p[0]);
            close(p[1]);
            return false;
        }
        done += static_cast<size_t>(n);
    }
    close(p[1]);
    // only the read end is inherited (pipe() leaves both without FD_CLOEXEC)
    char window[64];
    std::snprintf(window, sizeof window, "%dx%d%s", f.width, f.height, f.fullscreen ? ",fullscreen" : "");
    setenv(kActive, "1", 1);
    setenv(kLoginFd, std::to_string(p[0]).c_str(), 1);
    setenv(kWindow, window, 1);
    std::fflush(nullptr);
    execv("/proc/self/exe", argv);
    std::fprintf(stderr, "urdpc: cannot start again: %s\n", std::strerror(errno));
    close(p[0]);
    unsetenv(kActive);
    unsetenv(kLoginFd);
    unsetenv(kWindow);
    return false;
}

std::optional<GpuFallback> gpu_fallback_take()
{
    const char* fd_s = std::getenv(kLoginFd);
    if (!gpu_fallback_active() || !fd_s)
        return std::nullopt;
    const int fd = std::atoi(fd_s);
    unsetenv(kLoginFd);
    // AVC444's views combined on the CPU: no Vulkan device made for it
    setenv("URDPC_NO_VULKAN_COMBINER", "1", 1);
    std::string login;
    if (fd > 2 && fcntl(fd, F_GETFD) != -1) {
        char buf[4096];
        for (;;) {
            const ssize_t n = read(fd, buf, sizeof buf);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            login.append(buf, static_cast<size_t>(n));
        }
        close(fd);
    }
    auto f = gpu_fallback_decode(login);
    std::memset(login.data(), 0, login.size());
    if (!f)
        return std::nullopt;
    if (const char* w = std::getenv(kWindow)) {
        int width = 0, height = 0;
        if (std::sscanf(w, "%dx%d", &width, &height) == 2 && width > 0 && height > 0 && width < 100000 &&
            height < 100000) {
            f->width = width;
            f->height = height;
        }
        f->fullscreen = std::strstr(w, ",fullscreen") != nullptr;
        unsetenv(kWindow);
    }
    return f;
}

#else

bool gpu_fallback_restart(char**, const GpuFallback&) { return false; }
std::optional<GpuFallback> gpu_fallback_take() { return std::nullopt; }

#endif

}  // namespace urdpc
