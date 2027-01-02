#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include <sys/types.h>

#include "agent/protocol.hpp"
#include "agent/wire.hpp"

namespace dv::code_process {

using Clock = std::chrono::steady_clock;

// How a process ended, in words.
std::string exit_text(int status);

// A program the board process started, and the socket between them; it is killed when this goes.
class ChildProcess {
public:
    // The program gets `files` as its descriptors from kFirstFd on, then its end of the socket, and nothing else that is open here.
    static std::unique_ptr<ChildProcess> start(std::vector<std::string> command, std::span<const int> files, std::string* error);
    static void hide_environment(const std::string& name);
    ~ChildProcess();
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    pid_t pid() const { return pid_; }
    Clock::time_point started() const { return started_; }
    bool alive() const;
    // Kills it if it still runs and returns how it ended.
    int end();

    void send(Msg kind, std::span<const std::byte> body);
    // Moves what the socket takes and holds now, never waiting; false once the other end is closed or broke the stream.
    bool pump() { return writer_.flush(socket_) && reader_.pump(socket_); }
    bool next(Frame& f) { return reader_.next(f); }
    // Bytes sent that the socket hasn't taken yet; they get fewer as the program reads.
    size_t unsent() const { return writer_.pending(); }

private:
    ChildProcess() = default;

    pid_t pid_ = 0;
    int pidfd_ = -1, socket_ = -1;
    Clock::time_point started_ = Clock::now();
    FrameReader reader_;
    FrameWriter writer_;
};

// A crash restarts a process at once, then after `again` doubling to `most`; a healthy run resets it (Kubernetes).
struct RestartSettings {
    std::chrono::milliseconds again{500};
    std::chrono::milliseconds most{30000};
    std::chrono::milliseconds healthy{60000};
};

// When a program whose processes end may start again.
class Restarts {
public:
    explicit Restarts(RestartSettings settings) : settings_(settings) {}
    bool due() const { return Clock::now() >= at_; }
    // One that ran since `started` ended.
    void ended(Clock::time_point started);
    void reset() { *this = Restarts(settings_); }

private:
    RestartSettings settings_;
    uint32_t in_a_row_ = 0;
    Clock::time_point at_{};
};

} // namespace dv::code_process
