#include "davinci/ipad_code/ipad_code.hpp"

#include <algorithm>
#include <cstring>
#include <ctime>

#include "code.hpp"

void dv_wasm_say(std::string* why, const char* text, size_t size) { why->assign(text, size); }

double dv_wasm_thread_seconds() {
    timespec ran{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ran);
    return double(ran.tv_sec) + double(ran.tv_nsec) * 1e-9;
}

namespace dv::ipad_code {

namespace {

// What a turn asked for, made in that order.
void make(World& w, const std::vector<StructChange>& changes) {
    for (const StructChange& c : changes) {
        const void* value = c.has_value ? c.value.data() : nullptr;
        switch (c.kind) {
        case StructChange::Kind::Create: w.create_with_id(c.id, c.parent); break;
        case StructChange::Kind::Destroy: w.destroy(c.id); break;
        case StructChange::Kind::Set: w.set_raw(c.id, c.type, value); break;
        case StructChange::Kind::Remove: w.remove_raw(c.id, c.type); break;
        case StructChange::Kind::Parent: w.set_parent(c.id, c.parent); break;
        case StructChange::Kind::Copy: w.copy_as(c.source, c.parent, c.id); break;
        case StructChange::Kind::Event: w.send_raw(c.id, c.type, value, c.value.size()); break;
        // The world knew every component of the code when it was loaded.
        case StructChange::Kind::Register: break;
        }
    }
}

void add_system(World& w, const Code::Entry& system, World::SystemFn run, const Place& place, Author author) {
    if (!place.before.empty()) w.system_before(place.before, system.name, std::move(run), system.how_often, author);
    else if (!place.after.empty()) w.system_after(place.after, system.name, std::move(run), system.how_often, author);
    else w.agent_system(system.name, std::move(run), system.how_often, author);
}

} // namespace

bool Code::load(std::span<const std::byte> wasm) {
    const std::span<const dv_wasm_call> offered = calls();
    module_ = dv_wasm_load(wasm.data(), wasm.size(), offered.data(), offered.size(), this, &why);
    const uint64_t nothing = 0;
    loaded = module_ && dv_wasm_run(module_, "load", &nothing, 0, kTurnSeconds, &why);
    return loaded;
}

TypeId Code::type(uint32_t number) const {
    if (number >= types.size()) throw Stop{"it used a component before its code was loaded"};
    return types[number];
}

void Code::run(const Entry& system) {
    if (!turn("run", {system.run})) world.set_crashed(name, true);
}

void Code::hear(const Entry& observer, Id id, const void* event) {
    if (crashed_) return;
    const uint32_t size = world.store().meta[observer.heard].size;
    std::memcpy(Memory(module_).at<std::byte>(observer.event, size), event, size);
    crashed_ = !turn("hear", {observer.hear, observer.run, id.v});
}

// The world gets what the code wrote and asked for once the turn has ended; of one that didn't finish, only what it wrote, as on the main node.
bool Code::turn(const char* function, std::initializer_list<uint64_t> args) {
    world.set_deferred(true);
    const bool finished = dv_wasm_run(module_, function, args.begin(), args.size(), kTurnSeconds, &why);
    copies.put_back(Memory(module_));
    const std::vector<StructChange> changes = world.take_structure();
    world.set_deferred(false);
    room.start_over();
    loops.clear();
    grids.clear();
    if (finished) make(world, changes);
    else world.report("%s was switched off: %s", name.c_str(), why.c_str());
    return finished;
}

std::string add(World& w, const std::string& name, std::span<const std::byte> wasm, const Place& place, Author author) {
    const auto code = std::make_shared<Code>(w, name);
    if (!code->load(wasm)) return code->why;
    const auto found = std::ranges::find(code->entries, name, &Code::Entry::name);
    if (found == code->entries.end()) return "the code has no system or observer named " + name;
    const Code::Entry& entry = *found;
    const bool observes = entry.heard != kNoType;
    if (observes ? w.has_observer(name) : w.has_system(name)) return std::string(observes ? "an observer" : "a system") + " named " + name + " is already there";
    if (observes) w.observe(World::Hears::Event, entry.heard, name, [code, &entry](World&, Id id, const void* event) { code->hear(entry, id, event); }, {Id{}, Existing::Skip, author});
    else add_system(w, entry, [code, &entry](World&) { code->run(entry); }, place, author);
    return {};
}

} // namespace dv::ipad_code
