// Preloaded into the compositor, it answers wlroots' search for a GPU as a driver would: with a thread that blocks no signal.
#include <pthread.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>

extern "C" int drmGetDevices2(uint32_t, void**, int) {
    pthread_t thread;
    pthread_create(&thread, nullptr, [](void*) -> void* { for (;;) pause(); }, nullptr);
    std::fprintf(stderr, "dv-driver-probe thread\n");
    return 0;
}
