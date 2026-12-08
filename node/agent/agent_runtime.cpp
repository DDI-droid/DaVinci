#include "agent/agent_runtime.hpp"

#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "agent/wire.hpp"

namespace dv::agent {

void quit(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fputs("davinci-agent: ", stderr);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
    std::_Exit(1);
}

AgentRuntime::AgentRuntime(int argc, char** argv) : args_(parse_agent_args(argc, argv)) {
    if (!args_.error.empty()) quit("%s", args_.error.c_str());
    std::string error;
    shared_ = SharedWorld::map(kWorldFd, args_.place, &error);
    if (!shared_) quit("%s", error.c_str());
    world_ = shared_->make_world();
    // The process goes when the main process does, even if it died before this line.
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != args_.parent) quit("the main process is gone");
    // A crash in agent code is an expected event; a core dump of a process holding Clang delays its restart by seconds.
    if (!args_.core_dumps) prctl(PR_SET_DUMPABLE, 0);
    turns_ = Turns::map(kTurnsFd, &error);
    if (!turns_) quit("%s", error.c_str());
}

bool AgentRuntime::send(uint32_t kind, std::span<const std::byte> body) {
    std::lock_guard lock(send_mu_);
    return send_frame(kControlFd, kind, body);
}

void AgentRuntime::serve() {
    std::vector<std::byte> call;
    for (;;) {
        uint32_t kind = turns_->next();
        std::span<const std::byte> req = turns_->request();
        call.assign(req.begin(), req.end());
        auto it = handlers_.find(kind);
        Answer a = it == handlers_.end() ? Answer{} : it->second(call);
        turns_->set_running(0);
        reply(a);
    }
}

// An answer bigger than one message goes in parts, each fetched by the main process with kContinueCall.
void AgentRuntime::reply(const Answer& a) {
    size_t at = 0;
    for (;;) {
        size_t n = std::min(a.bytes.size() - at, turns_->capacity());
        std::memcpy(turns_->message().data(), a.bytes.data() + at, n);
        at += n;
        bool continues = at < a.bytes.size();
        turns_->reply(a.kind, n, continues);
        if (!continues) return;
        if (turns_->next() != kContinueCall) quit("the main process stopped reading an answer in parts");
    }
}

} // namespace dv::agent
