#include <doctest/doctest.h>

#include <optional>
#include <string>

#include "agent/code_process_controller.hpp"
#include "agent/shared_world.hpp"
#include "board_rig.hpp"
#include "davinci/framework.hpp"

using namespace dv;
using namespace dv::process;
using namespace dv::process::test;

TEST_CASE("programs: from end to end, agents' code makes a program on a board and reads its exit code") {
    std::string error;
    auto shared = code_process::SharedWorld::create(0, code_process::WorldPlace{code_process::WorldPlace::kDefaultAddress, size_t(1) << 32}, &error);
    REQUIRE_MESSAGE(shared, error);
    BoardRig b(shared->make_world());
    code_process::HostSettings settings;
    settings.program = DV_AGENT_CODE_PROCESS;
    settings.agent_program = DV_AGENT_PROCESS;
    auto controller = code_process::CodeProcessController::open(*shared, *b.world, b.root, b.dir.path, settings, &error);
    REQUIRE_MESSAGE(controller, error);
    REQUIRE(b.until([&] { return controller->host().attached(); }));
    controller->host().compile("agent_code.cpp", 0);

    std::optional<float> read;
    const bool done = b.until([&] {
        b.world->query<const DaVinciProcess, const StepRate>().each([&](Id, const DaVinciProcess&, const StepRate& exit_code) { read = exit_code.hz; });
        return read.has_value();
    });
    std::string notices;
    for (const std::string& notice : controller->host().look().notices) notices += notice + "\n";
    REQUIRE_MESSAGE(done, notices);
    CHECK(*read == 7);
}
