// The nodes these tests start keep their key in a directory of the run's own, never in the user's.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <cstdlib>

#include "scratch_dir.hpp"

int main(int argc, char** argv) {
    const ScratchDir data;
    setenv("XDG_DATA_HOME", data.path.c_str(), 1);
    return doctest::Context(argc, argv).run();
}
