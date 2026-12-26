
TEST_CASE("probe: on main, what an agent's system and observer write keeps that agent as its author") {
    AgentBoard b;
    World& w = *b.world;
    std::vector<uint16_t> by_system, by_observer;
    w.on_publish([&](World& wd, std::span<const Change> changes, std::span<const LoggedOp>) {
        for (const Change& c : changes) {
            if (c.type != wd.type<StepRate>()) continue;
            if (c.id == b.counted) by_system.push_back(c.author.agent);
            if (c.id == b.other) by_observer.push_back(c.author.agent);
        }
    });
    REQUIRE(b.attach());
    constexpr uint16_t kAgent = 7;
    b.board_process_controller->host().compile(system_snippet("counts", b.counted, "r->hz += 1;") +
                                                   "namespace writes_test { struct Ping { int n; }; }\n"
                                                   "dv::board_process::on<writes_test::Ping>(\"hears\", [](dv::World& w, dv::Id, const writes_test::Ping&) {\n"
                                                   "    w.write<dv::StepRate>(" + id_of(b.other) + ")->hz += 1;\n"
                                                   "});\n",
                                               kAgent);
    REQUIRE(b.step_until([&] { return w.has_system("counts"); }));
    by_system.clear();
    by_observer.clear();
    w.emit(b.other, Ping{1});
    b.step();
    CHECK(by_system == std::vector<uint16_t>{kAgent});
    CHECK(by_observer == std::vector<uint16_t>{kAgent});
}
