// What a person circles with the lasso, as agents' code reads and changes it.
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "agent_board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/lasso.hpp"

using namespace agent_board;
using dv::input::Selected;

namespace {

Id line(World& w, Id parent) {
    const std::vector<ink::Sample> samples = {{0, 0, -1, 0}, {20, 0, -1, 8}, {40, 0, -1, 16}};
    return ink::create(w, samples, ink::Brush{}, {}, Placement{}, parent);
}

} // namespace

TEST_CASE("agent lasso: agents' code finds what an iPad has selected and makes it red, and selects something itself") {
    AgentBoard b;
    REQUIRE(b.attach());
    World& w = *b.world;
    const Id view = w.create(b.root), circled = line(w, b.root), other = line(w, b.root);
    w.set(circled, Selected{view});
    b.step();
    const CompileResult r = b.compile(std::string(kHeaders) + "#include \"davinci/lib/ink.hpp\"\n#include \"davinci/lib/lasso.hpp\"\n" +
                                      "dv::code_process::once([](dv::World& w) {\n"
                                      "    w.query<dv::ink::Stroke, const dv::input::Selected>().each([](dv::Id, dv::ink::Stroke& s, const dv::input::Selected& in) {\n"
                                      "        if (in.viewer == " + id_of(view) + ") s.brush.color = {1, 0, 0, 1};\n"
                                      "    });\n"
                                      "    w.set(" + id_of(other) + ", dv::input::Selected{" + id_of(view) + "});\n"
                                      "});\n");
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    REQUIRE(b.step_until([&] { return w.has<Selected>(other); }));
    CHECK(w.get<ink::Stroke>(circled)->brush.color.x == 1);
    CHECK(w.get<ink::Stroke>(other)->brush.color.x == 0);
    CHECK(w.get<Selected>(other)->viewer == view);
}

TEST_CASE("agent lasso: agents' code changes how an iPad's lasso looks, on its tool entity") {
    AgentBoard b;
    REQUIRE(b.attach());
    World& w = *b.world;
    const Id tool = w.create(w.create(b.root));
    w.set(tool, dv::input::Lasso{});
    b.step();
    const CompileResult r = b.compile(std::string(kHeaders) + "#include \"davinci/lib/lasso.hpp\"\n" +
                                      "dv::code_process::once([](dv::World& w) {\n"
                                      "    w.query<dv::input::Lasso>().each([](dv::Id, dv::input::Lasso& l) {\n"
                                      "        l.color = {1, 0, 0, 1};\n"
                                      "        l.margin = 20;\n"
                                      "    });\n"
                                      "});\n");
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    REQUIRE(b.step_until([&] { return w.get<dv::input::Lasso>(tool)->margin == 20; }));
    CHECK(w.get<dv::input::Lasso>(tool)->color.x == 1);
    CHECK(w.get<dv::input::Lasso>(tool)->dash == 6);
}
