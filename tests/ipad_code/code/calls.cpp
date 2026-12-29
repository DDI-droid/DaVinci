#include "agent/api.hpp"
#include "calls.hpp"

dv::code_process::system("calls", every_call);

dv::code_process::system("beginnings", beginnings);

dv::code_process::system("again", again);

dv::code_process::system("by queries", by_queries);

dv::code_process::system("once", [](dv::World& w) { dv::code_process::print("ran in step " + std::to_string(w.step_number())); }, dv::code_process::once());

dv::code_process::system("held up", [](dv::World& w) {
    dv::code_process::print("before");
    w.write<dv::Placement>(dv::root(w))->pos.x += 1;
});

dv::code_process::system("seldom", [](dv::World& w) { w.write<fight::Seen>(dv::root(w))->last = int32_t(w.step_number()); }, dv::code_process::every(0.5));

dv::code_process::system("clock", [](dv::World& w) { w.write<dv::Placement>(dv::root(w))->pos.x += w.step_seconds(); });

dv::code_process::on<fight::Hit>("hurt", [](dv::World& w, dv::Id id, const fight::Hit& hit) {
    if (auto h = w.try_write<fight::Health>(id)) h->points -= hit.force;
});
