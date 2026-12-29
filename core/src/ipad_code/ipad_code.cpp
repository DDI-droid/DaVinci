#include "davinci/ipad_code/ipad_code.hpp"

#include <algorithm>
#include <cstring>
#include <ctime>

#include "code.hpp"
#include "davinci/agent_types.hpp"
#include "davinci/lib/order.hpp"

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
        const void* value = c.value.empty() ? nullptr : c.value.data();
        switch (c.kind) {
        case StructChange::Kind::Create: w.create_with_id(c.id, c.parent); break;
        case StructChange::Kind::Destroy: w.destroy(c.id); break;
        case StructChange::Kind::Set: c.has_value ? w.set_raw(c.id, c.type, value) : w.add_raw(c.id, c.type, value); break;
        case StructChange::Kind::Remove: w.remove_raw(c.id, c.type); break;
        case StructChange::Kind::Parent: w.set_parent(c.id, c.parent); break;
        case StructChange::Kind::Copy: w.copy_as(c.source, c.parent, c.id); break;
        case StructChange::Kind::Twin: w.copy_as(c.source, w.parent(c.source), c.id); break;
        case StructChange::Kind::ToFront: order::to_front(w, c.id); break;
        case StructChange::Kind::PlaceAbove: order::place_above(w, c.id, c.source); break;
        case StructChange::Kind::Event: w.send_raw(c.id, c.type, value, c.value.size()); break;
        // The world knew every component of the code when it was loaded, and an iPad's code has no call that asks for a system.
        case StructChange::Kind::Register:
        case StructChange::Kind::Ask: break;
        }
    }
}

void add_system(World& w, const Code::Entry& system, World::SystemFn run, const Place& place, Author author) {
    const bool before = !place.before.empty();
    w.agent_system(system.name, std::move(run), system.how_often, author, World::Place{World::Phase::Systems, before ? place.before : place.after, before});
}

} // namespace

bool Code::load(std::span<const std::byte> wasm) {
    if (wasm.empty()) {
        why = "there is no compiled code";
        return false;
    }
    const std::span<const dv_wasm_call> offered = calls();
    module_.reset(dv_wasm_load(wasm.data(), wasm.size(), offered.data(), offered.size(), this, &why));
    const uint64_t nothing = 0;
    loaded = module_ && dv_wasm_run(module_.get(), "load", &nothing, 0, kTurnSeconds, &why);
    return loaded;
}

// The agent's own local ones last: only they can change the board, and by then the others have shown that the code fits it.
bool Code::bind() {
    types_.assign(components.size(), kNoType);
    for (const uint32_t local : {uint32_t(0), uint32_t(kTypeNoSync)}) {
        for (size_t i = 0; i < components.size(); ++i) {
            if ((components[i].flags & kTypeNoSync) != local) continue;
            types_[i] = register_agent_type(world, components[i]);
            if (types_[i] != kNoType) continue;
            why = misfit(world.store(), components[i]);
            return false;
        }
    }
    return true;
}

TypeId Code::type(uint32_t number) const {
    if (number >= types_.size()) throw Stop{"it used a component that it didn't describe"};
    return types_[number];
}

void Code::run(const Entry& system) {
    if (module_) turn("run", {system.run});
    if (!module_) world.set_crashed(name, true);
}

void Code::hear(const Entry& observer, Id id, const void* event) {
    if (!module_) return;
    const uint32_t size = components[*observer.heard].size;
    std::memcpy(Memory(module_.get()).at<std::byte>(observer.event, size), event, size);
    turn("hear", {observer.hear, observer.run, id.v});
}

// The world gets what the code wrote and asked for once the turn has ended. One that didn't finish is the last: the world gets only what it wrote, as on the main node, and the module goes, with its memory.
void Code::turn(const char* function, std::initializer_list<uint64_t> args) {
    world.set_deferred(true);
    const bool finished = dv_wasm_run(module_.get(), function, args.begin(), args.size(), kTurnSeconds, &why);
    copies.put_back(Memory(module_.get()));
    const std::vector<StructChange> changes = world.take_structure();
    world.set_deferred(false);
    room.start_over();
    loops.clear();
    grids.clear();
    if (finished) return make(world, changes);
    module_.reset();
    pairs = {};
    world.report("%s was switched off: %s", name.c_str(), why.c_str());
    if (ended) ended(why);
}

std::string add(World& w, const std::string& name, std::span<const std::byte> wasm, const Place& place, Author author,
                std::function<void(const std::string& why)> ended) {
    const auto code = std::make_shared<Code>(w, name);
    code->ended = std::move(ended);
    if (!code->load(wasm)) return code->why;
    const auto found = std::ranges::find(code->entries, name, &Code::Entry::name);
    if (found == code->entries.end()) return "the code has no system or observer named " + name;
    const Code::Entry& entry = *found;
    const bool observes = entry.heard.has_value();
    if (observes ? w.has_observer(name) : w.has_system(name)) return std::string(observes ? "an observer" : "a system") + " named " + name + " is already there";
    if (!code->bind()) return code->why;
    if (observes) w.observe(World::Hears::Event, code->type(*entry.heard), name, [code, &entry](World&, Id id, const void* event) { code->hear(entry, id, event); }, {Id{}, Existing::Skip, author, /*agents=*/true});
    else add_system(w, entry, [code, &entry](World&) { code->run(entry); }, place, author);
    return {};
}

} // namespace dv::ipad_code
