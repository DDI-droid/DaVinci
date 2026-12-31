#include <signal.h>

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

#include "agent_board.hpp"
#include "cross_source.hpp"

using namespace agent_board;

TEST_CASE("cross processor session selection survives the wire") {
    OpenRequest sent;
    sent.exports = {"target-exports"};
    sent.deadline_ms = 1000;
    sent.first_number = 7;
    sent.processor = 2;
    sent.reuse = true;
    OpenRequest got;
    REQUIRE(decode(encode(sent), got));
    CHECK(got.processor == sent.processor);
    CHECK(got.reuse == sent.reuse);
    CHECK(got.exports == sent.exports);
    CHECK(got.first_number == sent.first_number);
}

TEST_CASE("cross processor library starts and its system runs in the real code process") {
    const char* file = std::getenv("DV_CROSS_CODE");
    REQUIRE(file);
    std::ifstream in(file, std::ios::binary);
    REQUIRE(in);
    const std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    REQUIRE_FALSE(bytes.empty());
    std::vector<std::byte> encoded;
    for (unsigned char c : bytes) encoded.push_back(std::byte(c));
    dv::compiler::Code code;
    REQUIRE(dv::compiler::decode(encoded, code));
    REQUIRE(code.source == kCrossSource);

    HostSettings settings = test_settings();
    settings.program = DV_CODE_PROCESS_BIN;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    const auto result = board.compile(kCrossSource);
    REQUIRE_MESSAGE(result.ok, result.diagnostics);
    Host& host = board.code_process_controller->host();
    SessionState session = host.session();
    REQUIRE(session.snippets.size() == 1);
    REQUIRE(session.snippets[0].id == code.id);
    session.snippets[0].code = encoded;
    host.set_session(std::move(session));
    const pid_t old = host.pid();
    REQUIRE(kill(old, SIGKILL) == 0);
    REQUIRE(board.step_until([&] { return host.attached() && host.pid() && host.pid() != old; }));
    REQUIRE(host.session().snippets[0].code == encoded);
    const float before = board.count();
    REQUIRE(board.step_until([&] { return board.count() > before; }));
}
