#include <doctest/doctest.h>

#include "davinci/lib/board.hpp"
#include "test_world.hpp"

TEST_CASE("voice: a board registers its events and their explicit wires") {
    auto w = test_world(0);
    dv::board::Library library(*w);
    library.open();
    for (const char* name : {"dv::voice::Words", "dv::voice::Speak", "dv::voice::Hush", "dv::voice::Spoken",
                             "dv::SendTo<dv::voice::Words>", "dv::SendTo<dv::voice::Speak>",
                             "dv::SendTo<dv::voice::Hush>", "dv::SendTo<dv::voice::Spoken>"}) {
        INFO(name);
        CHECK(w->store().find_type(name) != dv::kNoType);
    }
}
