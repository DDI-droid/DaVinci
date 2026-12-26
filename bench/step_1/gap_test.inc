
namespace quic_test {
namespace {
void say(const char* when, World& w, World& xw, Id changed, Id made, Id deleted, Id late) {
    std::printf("%-34s changed: main %d, iPad %d | made: main %d, iPad %d | deleted: main %s, iPad %s | made after: main %d, iPad %d\n", when, note_of(w, changed), note_of(xw, changed),
                note_of(w, made), note_of(xw, made), w.alive(deleted) ? "there" : "gone", xw.alive(deleted) ? "there" : "gone", note_of(w, late), note_of(xw, late));
}

// Changes one side makes while its dv.sync.send is off, between steps or by a system after dv.sync, and what each side has of them later.
void gap(const char* name, bool main_side, bool by_system, bool busy = false) {
    std::printf("== %s\n", name);
    Two t;
    Machine& from = main_side ? t.main : t.x;
    World& f = *from.world;
    const Id changed = make(f, t.xe, 1), deleted = make(f, t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(t.w(), changed) == 1 && note_of(t.xw(), changed) == 1 && note_of(t.w(), deleted) == 1 && note_of(t.xw(), deleted) == 1; }));
    const Id ticking = make(f, t.xe, 1);
    t.forest.run(200);
    f.enable_system("dv.sync.send", false);
    Id made, late;
    const auto change = [&](World& world) {
        if (made) return;
        world.set(changed, Note{2});
        made = world.create(t.xe);
        world.set(made, Note{2});
        world.destroy(deleted);
    };
    // Busy: another entity changes before every step, and the changes come in the fifth.
    if (busy) {
        for (int32_t i = 0; i < 10; ++i) {
            f.set(ticking, Note{10 + i});
            if (i == 4) change(f);
            t.forest.step();
        }
    } else if (by_system) f.system("probe.change", change);
    else change(f);
    t.forest.run(100);
    say("while off", t.w(), t.xw(), changed, made, deleted, late);
    f.enable_system("dv.sync.send", true);
    late = make(f, t.xe, 5);
    t.forest.run(100);
    say("100 steps after on", t.w(), t.xw(), changed, made, deleted, late);
    t.forest.run(500);
    say("600 steps after on", t.w(), t.xw(), changed, made, deleted, late);
    f.set(changed, Note{3});
    if (f.alive(made)) f.set(made, Note{3});
    t.forest.run(200);
    say("changed again", t.w(), t.xw(), changed, made, deleted, late);
    std::printf("repairs: main %llu, iPad %llu\n", (unsigned long long)t.main.sync->repairs(), (unsigned long long)t.x.sync->repairs());
}

TEST_CASE("probe: what becomes of what changed while dv.sync.send was off") {
    gap("the main node, between steps", true, false);
    gap("the main node, by a system", true, true);
    gap("an iPad, between steps", false, false);
    gap("an iPad, by a system", false, true);
    gap("the main node, between steps, busy", true, false, true);
    gap("an iPad, between steps, busy", false, false, true);
}
} // namespace
} // namespace quic_test
