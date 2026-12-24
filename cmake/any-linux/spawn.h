#pragma once
#include_next <spawn.h>

#ifdef __cplusplus
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>

// glibc 2.34's call, which the base's 2.28 lacks: the machine's own where it has one, else a close for every descriptor that can be open.
static inline int posix_spawn_file_actions_addclosefrom_np(posix_spawn_file_actions_t* actions, int from) {
    using AddCloseFrom = int (*)(posix_spawn_file_actions_t*, int);
    if (auto machines = reinterpret_cast<AddCloseFrom>(dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addclosefrom_np"))) return machines(actions, from);
    // The kernel gives out the lowest free number, so what another thread opens meanwhile lands within this many of the highest.
    constexpr int kOpenedMeanwhile = 1024;
    DIR* open = opendir("/proc/self/fd");
    if (!open) return errno;
    int highest = from;
    while (const dirent* entry = readdir(open)) {
        if (const int fd = atoi(entry->d_name); fd > highest) highest = fd;
    }
    closedir(open);
    for (int fd = from; fd <= highest + kOpenedMeanwhile; ++fd) {
        const int error = posix_spawn_file_actions_addclose(actions, fd);
        if (error == EBADF) return 0;
        if (error != 0) return error;
    }
    return 0;
}
#endif
