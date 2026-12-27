#pragma once
// A supervisor for tests that run real trees: run them under systemd-run --user --scope -p Delegate=yes.
#include <doctest/doctest.h>

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "davinci/process/supervisor.hpp"

namespace dv::process::test {

constexpr std::chrono::milliseconds kWait{10000};
constexpr int kPollMs = 100;
// A poll(100) that returns this fast with nothing to report is a spin.
constexpr std::chrono::milliseconds kSpinReturn{1};

struct Rig {
    std::unique_ptr<Supervisor> sup;
    std::vector<Event> events;
    std::filesystem::path dir;

    Rig() {
        std::string error;
        sup = Supervisor::open(settings(), &error);
        REQUIRE_MESSAGE(sup, error);
        dir = std::filesystem::temp_directory_path() / ("dv_process_test_" + std::to_string(::getpid()));
        std::filesystem::create_directories(dir);
    }
    ~Rig() {
        sup.reset();
        std::filesystem::remove_all(dir);
    }

    static SupervisorSettings settings() {
        SupervisorSettings s;
        s.launcher = DV_PROCESS_LAUNCHER;
        return s;
    }

    LaunchSpec probe(std::vector<std::string> args) {
        LaunchSpec s;
        s.argv = {DV_PROCESS_PROBE};
        s.argv.insert(s.argv.end(), args.begin(), args.end());
        return s;
    }

    Handle launch(const LaunchSpec& s, const std::vector<std::shared_ptr<UhidDevice>>& devices = {}) {
        auto r = sup->launch(s, devices);
        REQUIRE_MESSAGE(r.handle, r.error);
        return r.handle;
    }

    bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = kWait) {
        auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            sup->poll(10, events);
        }
        return true;
    }

    const Event* find(Handle h, Event::Kind k) const {
        for (const auto& e : events) {
            if (e.process == h && e.kind == k) return &e;
        }
        return nullptr;
    }

    size_t count(Handle h, Event::Kind k) const {
        return size_t(std::count_if(events.begin(), events.end(), [&](const Event& e) { return e.process == h && e.kind == k; }));
    }

    const Event& wait(Handle h, Event::Kind k) {
        bool got = until([&] { return find(h, k) != nullptr; });
        REQUIRE(got);
        return *find(h, k);
    }

    // Polls until `k` arrives for `h`, counting wakeups that came back at once with nothing to report.
    size_t idle_wakeups_until(Handle h, Event::Kind k) {
        size_t idle = 0;
        auto deadline = std::chrono::steady_clock::now() + kWait;
        while (!find(h, k) && std::chrono::steady_clock::now() < deadline) {
            size_t before = events.size();
            auto t = std::chrono::steady_clock::now();
            sup->poll(kPollMs, events);
            if (events.size() == before && std::chrono::steady_clock::now() - t < kSpinReturn) ++idle;
        }
        REQUIRE(find(h, k));
        return idle;
    }

    bool wait_pids(Handle h, uint64_t n) {
        return until([&] { return sup->usage(h)->pids == n; });
    }

    std::string log_path(const char* name) const { return (dir / name).string(); }
};

inline std::string slurp(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

inline bool readable_within(int fd, std::chrono::milliseconds t) {
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, int(t.count())) > 0;
}

} // namespace dv::process::test
