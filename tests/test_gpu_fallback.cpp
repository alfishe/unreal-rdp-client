// SPDX-License-Identifier: GPL-3.0-or-later
// urdpc started again without the GPU (app/gpu_fallback.h): the login and
// the window survive the exec, over a pipe and the environment; nothing of
// it is left behind for the image after.
#include "app/gpu_fallback.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "check.h"

using namespace urdpc;

namespace {

// the image after the exec: prints what it was handed, one field a line
int child()
{
    const bool active = gpu_fallback_active();
    const auto f = gpu_fallback_take();
    const auto again = gpu_fallback_take();
    std::printf("active %d\n", active ? 1 : 0);
    std::printf("taken %d again %d\n", f ? 1 : 0, again ? 1 : 0);
    if (f)
        std::printf("user [%s]\npassword [%s]\nwindow %dx%d %d\n", f->user.c_str(), f->password.c_str(), f->width,
                    f->height, f->fullscreen ? 1 : 0);
    std::printf("fd env %s\nwindow env %s\ncombiner env %s\n", std::getenv("URDPC_GPU_FALLBACK_FD") ? "set" : "gone",
                std::getenv("URDPC_GPU_FALLBACK_WINDOW") ? "set" : "gone",
                std::getenv("URDPC_NO_VULKAN_COMBINER") ? "set" : "gone");
    return 0;
}

void check_codec()
{
    GpuFallback f;
    f.user = "us:er";
    f.password = std::string("p\0w:12:\n\xd0\xb6", 9);
    const auto d = gpu_fallback_decode(gpu_fallback_encode(f));
    CHECK(d);
    CHECK(d && d->user == f.user && d->password == f.password);
    CHECK(gpu_fallback_decode(gpu_fallback_encode(GpuFallback{})));
    CHECK(!gpu_fallback_decode(""));
    CHECK(!gpu_fallback_decode("5:abc"));          // short
    CHECK(!gpu_fallback_decode("1:a1:b1:c"));      // trailing
    CHECK(!gpu_fallback_decode("x:a0:"));          // not a length
    CHECK(!gpu_fallback_decode("1:a0:junk"));
}

void check_not_active()
{
    CHECK(!gpu_fallback_active());
    CHECK(!gpu_fallback_take());
}

// the whole hand-over: a child execs this test again through
// gpu_fallback_restart, the new image reports what arrived
void check_restart(const char* self)
{
    int out[2];
    CHECK(pipe(out) == 0);
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(out[1], 1);
        close(out[0]);
        close(out[1]);
        GpuFallback f;
        f.user = "alice";
        f.password = "s3cret pass:1";
        f.width = 1280;
        f.height = 720;
        f.fullscreen = true;
        char* argv[] = {const_cast<char*>(self), const_cast<char*>("--child"), nullptr};
        gpu_fallback_restart(argv, f);
        _exit(9);  // the exec failed
    }
    close(out[1]);
    std::string got;
    char buf[1024];
    ssize_t n;
    while ((n = read(out[0], buf, sizeof buf)) > 0)
        got.append(buf, static_cast<size_t>(n));
    close(out[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    std::printf("%s", got.c_str());
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got.find("active 1\n") != std::string::npos);
    CHECK(got.find("taken 1 again 0\n") != std::string::npos);
    CHECK(got.find("user [alice]\n") != std::string::npos);
    CHECK(got.find("password [s3cret pass:1]\n") != std::string::npos);
    CHECK(got.find("window 1280x720 1\n") != std::string::npos);
    CHECK(got.find("fd env gone\n") != std::string::npos);
    CHECK(got.find("window env gone\n") != std::string::npos);
    CHECK(got.find("combiner env set\n") != std::string::npos);
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc > 1 && std::strcmp(argv[1], "--child") == 0)
        return child();
    check_codec();
    check_not_active();
    check_restart(argv[0]);
    return test::result();
}
