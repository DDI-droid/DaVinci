#include <format>

#include "agent/api.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/text.hpp"

// What hello.cpp made reached the board when its turn ended.
dv::board_process::once([](dv::World& w) {
    w.query<const dv::ink::Stroke>().each([](dv::Id, const dv::ink::Stroke& stroke) {
        dv::board_process::print(std::format("ink on the board: {} samples, outlined: {}\n", stroke.nsamples, stroke.noutline > 0));
    });
    w.query<const dv::text::Text>().each([](dv::Id, const dv::text::Text& text) {
        dv::board_process::print(std::format("text on the board: {} letters, laid out: {}\n", text.nbytes, text.extent.x > 0));
    });
});
