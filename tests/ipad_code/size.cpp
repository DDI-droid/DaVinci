// A program that is as small as one with a world can be; the size it has with and without DV_WITH_IPAD_CODE is what an app pays for running agents' code.
#include "davinci/framework.hpp"
#ifdef DV_WITH_IPAD_CODE
#include "davinci/ipad_code/ipad_code.hpp"
#endif

int main(int argc, char** argv) {
    const auto w = dv::World::create(1, size_t(1) << 30);
    dv::register_framework(*w);
#ifdef DV_WITH_IPAD_CODE
    dv::ipad_code::add(*w, argv[0], std::as_bytes(std::span(argv, size_t(argc))));
#else
    if (argc < 0) w->report("%s", argv[0]);
#endif
    w->step();
}
