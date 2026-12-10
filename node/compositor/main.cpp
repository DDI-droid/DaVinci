// davinci-compositor [--size WxH] [--outlives-app] -- APP [ARGS...]: one app's own headless compositor.
#include <signal.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "compositor.hpp"
#include "davinci/process/display.hpp"

namespace {

namespace display = dv::process::display;
using dv::compositor::AppStatus;

constexpr int kDefaultWidth = 1280;
constexpr int kDefaultHeight = 720;
constexpr int kExitSignalBase = 128;
constexpr int kUsageExit = 2;
constexpr int kStartFailedExit = 1;

bool parse_size(const char* text, int& width, int& height) {
    return std::sscanf(text, "%dx%d", &width, &height) == 2 && width > 0 && height > 0 &&
           width <= int(display::kMaxDimension) && height <= int(display::kMaxDimension);
}

// Ends the way the app ended, so the supervisor sees the app's own signal or code.
[[noreturn]] void exit_like(AppStatus s) {
    if (s.signal) {
        sigset_t one;
        sigemptyset(&one);
        sigaddset(&one, s.signal);
        signal(s.signal, SIG_DFL);
        sigprocmask(SIG_UNBLOCK, &one, nullptr);
        raise(s.signal);
    }
    std::exit(s.signal ? kExitSignalBase + s.signal : s.code);
}

} // namespace

int main(int argc, char** argv) {
    int width = kDefaultWidth, height = kDefaultHeight;
    bool outlives_app = false;
    int app = 1;
    for (; app < argc && std::strcmp(argv[app], "--") != 0; ++app) {
        if (std::strcmp(argv[app], "--size") == 0 && app + 1 < argc && parse_size(argv[app + 1], width, height)) ++app;
        else if (std::strcmp(argv[app], "--outlives-app") == 0) outlives_app = true;
    }
    if (app + 1 >= argc) {
        std::fprintf(stderr, "usage: davinci-compositor [--size WxH] [--outlives-app] -- APP [ARGS...]\n");
        return kUsageExit;
    }
    std::vector<int> channels = dv::compositor::take_app_channels();
    wlr_log_init(WLR_ERROR, nullptr);
    AppStatus status;
    {
        dv::compositor::Compositor c;
        if (!c.start(width, height) || !c.spawn(argv + app + 1, outlives_app, channels)) {
            std::fprintf(stderr, "davinci-compositor: cannot start\n");
            return kStartFailedExit;
        }
        c.run();
        status = c.status();
    }
    exit_like(status);
}
