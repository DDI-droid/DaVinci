// A library the tests preload into a launched app; it announces itself on stderr.
#include <cstdio>

__attribute__((constructor)) static void announce() {
    std::fprintf(stderr, "dv-preload-probe loaded\n");
}
