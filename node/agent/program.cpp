#include "agent/program.hpp"

#include <poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace dv::code_process {

namespace {

// The pidfd is taken before the check, so it is the parent's.
void end_with(pid_t parent) {
    int fd = int(syscall(SYS_pidfd_open, parent, 0));
    if (fd < 0 || getppid() != parent) quit("the board process is gone");
    std::thread([fd] {
        pollfd p{fd, POLLIN, 0};
        while (::poll(&p, 1, -1) < 0 && errno == EINTR) {
        }
        quit("the board process is gone");
    }).detach();
}

} // namespace

std::string world_arg(const WorldPlace& p) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%#" PRIxPTR ":%zu", p.address, p.reserve);
    return buf;
}

ProgramArgs parse_program_args(int argc, char** argv) {
    ProgramArgs a;
    for (int i = 1; i < argc; ++i) {
        const char* k = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : "";
        if (std::strcmp(k, "--parent") == 0) a.parent = pid_t(std::atol(v));
        else if (std::strcmp(k, "--core-dumps") == 0) a.core_dumps = true;
        else if (std::strcmp(k, "--memory") == 0) a.memory_limit = std::strtoull(v, nullptr, 10);
        else if (std::strcmp(k, "--system") == 0) a.system = v;
        else if (std::strcmp(k, "--world") == 0 && std::sscanf(v, "%" SCNxPTR ":%zu", &a.place.address, &a.place.reserve) != 2)
            quit("--world ADDRESS:RESERVE is malformed");
    }
    return a;
}

void begin_program(const ProgramArgs& args) {
    end_with(args.parent);
    // A crash is expected, and a dump of all this process has mapped would delay its restart by seconds.
    if (!args.core_dumps) prctl(PR_SET_DUMPABLE, 0);
    if (args.memory_limit) {
        rlimit lim{rlim_t(args.memory_limit), rlim_t(args.memory_limit)};
        if (setrlimit(RLIMIT_DATA, &lim) != 0) quit("cannot limit memory to %llu bytes", (unsigned long long)args.memory_limit);
    }
}

void quit(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "%s: ", program_invocation_short_name);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
    std::_Exit(1);
}

} // namespace dv::code_process
