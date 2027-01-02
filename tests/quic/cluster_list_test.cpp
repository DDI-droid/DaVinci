#include <doctest/doctest.h>

#include <cstddef>
#include <span>

#include "davinci/net/cluster.hpp"

TEST_CASE("cluster list: machines and boards survive the wire") {
    dv::net::Answer sent;
    sent.number = 4;
    sent.boards = {{7, "Kitchen", 123, true}, {8, "Garden", 122, false}};
    sent.machines = {
        {"main-key", "Studio", dv::MachineKind::Node, true, true, 100, {7}},
        {"pad-key", "iPad 123", dv::MachineKind::IPad, false, false, 120, {}},
        {"node-key", "Workshop", dv::MachineKind::Node, false, true, 121, {7, 8}},
    };
    const auto bytes = dv::net::bytes_of(sent);
    const auto got = dv::net::read_answer(bytes);
    REQUIRE(got);
    CHECK(got->number == sent.number);
    CHECK(got->boards == sent.boards);
    CHECK(got->machines == sent.machines);
    for (size_t n = 0; n < bytes.size(); ++n) CHECK_FALSE(dv::net::read_answer(std::span(bytes.data(), n)));
}
