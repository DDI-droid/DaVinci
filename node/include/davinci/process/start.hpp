#pragma once
#include <sys/types.h>

#include <string>
#include <utility>
#include <vector>

#include "davinci/process/fd.hpp"

// Starting a program with the kernel's clone3 itself, which needs no newer C library: straight into its cgroup, and tracked by a pidfd.
namespace dv::process {

struct Start {
    std::vector<std::string> args; // args[0] is the program's path
    std::vector<std::string> env;
    std::string cwd; // empty: this process's
    // Each fd here and its number in the program, which gets no others but /dev/null as its stdin and the report.
    std::vector<std::pair<int, int>> fds;
    // Where a failure to start is written as "ERRNO what"; its number in the program comes right after every other's.
    int report = -1;
    int report_as = -1;
    int cgroup = -1; // -1: this process's
};

struct Started {
    pid_t pid = 0;
    Fd pidfd; // none when the kernel refused, with errno set
};

// Every fd in `fds` and the report must be above report_as.
Started start(const Start& s);

} // namespace dv::process
