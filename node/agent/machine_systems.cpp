#include "agent/machine_systems.hpp"

#include <algorithm>
#include <cstring>
#include <xxhash.h>

#include "agent/agent_components.hpp"
#include "agent/target_metadata.hpp"
#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv::code_process {

namespace {

using tree_systems::Listed;
using List = std::vector<Listed>;

constexpr const char* kNoProcess = "an asynchronous system has a process of its own beside the steps, which an iPad doesn't have; give it to the main node";
constexpr const char* kGoesOn = "a system in an iPad's tree goes on running, so none there runs once; run it on the main node";

template <class All, class T> bool contains(const All& all, const T& value) { return std::find(all.begin(), all.end(), value) != all.end(); }

std::span<const std::byte> library_for(const compiler::Code& code, Processor processor) {
    return processor.type != ProcessorType::None && uint8_t(processor.type) == code.processor ? std::span<const std::byte>(code.library) : std::span<const std::byte>{};
}

std::vector<std::byte> native_metadata(compiler::Code code) {
    const uint64_t seed = XXH3_64bits(code.source.data(), code.source.size());
    code.source.assign(9, '\0');
    std::memcpy(code.source.data() + 1, &seed, sizeof(seed));
    code.library.clear();
    code.ipad = {};
    code.edits.clear();
    code.declares.clear();
    code.lines.clear();
    code.names.clear();
    code.shaders.clear(); code.used_shaders.clear();
    for (auto* records : {&code.records, &code.used_records})
        for (auto& r : *records) r.desc.source.clear();
    return compiler::encode(code);
}

bool is_davincis(const World& w, const std::string& name) {
    const std::vector<World::LibraryInfo> library = w.library();
    return std::any_of(library.begin(), library.end(), [&](const World::LibraryInfo& own) { return own.name == name; });
}

std::string whose(const Listed& s, uint16_t agent) {
    if (!s.code && s.why.empty()) return "DaVinci's own";
    return s.author.agent == agent ? "one of yours" : "one of agent " + std::to_string(s.author.agent) + "'s";
}

std::string not_put(const std::string& what, Id machine, const std::string& why) {
    return what + " is not put into the tree of machine " + std::to_string(machine.v) + ": " + why;
}

} // namespace

void MachineSystems::change(const Registered& asked, uint16_t agent) {
    using Ask = SystemEntry::Ask;
    for (const SystemEntry& s : asked.systems) {
        const Machine machine{s.machine};
        if (!s.machine) continue;
        if (s.ask == Ask::Start) w_.system(machine, s.name);
        else if (s.ask == Ask::SetHowOften) w_.set_how_often(machine, s.name, s.how_often);
        else if (s.ask == Ask::Enable) w_.enable_system(machine, s.name, s.on);
        else if (s.ask == Ask::Remove) w_.remove_system(machine, s.name);
        else put(s, agent);
    }
    for (const ObserverEntry& o : asked.observers) {
        if (!o.machine) continue;
        const std::string why = put(New{.machine = o.machine, .name = o.name, .behavior = o.behavior, .observer = true, .observation = &o}, agent);
        if (!why.empty()) w_.report("%s", not_put("observer " + o.name, o.machine, why).c_str());
    }
}

void MachineSystems::put(const SystemEntry& s, uint16_t agent) {
    const std::string why = s.asynchronous && !w_.has<Node>(s.machine) ? kNoProcess
                            : s.how_often.once && !w_.has<Node>(s.machine) ? kGoesOn
                            : put(New{s.machine, s.name, s.behavior, s.how_often, s.ask == SystemEntry::Ask::Replace, false, s.asynchronous}, agent);
    if (why.empty()) return;
    const std::string all = not_put("system " + s.name, s.machine, why);
    if (!s.awaited() || !host_.once_ran(s.behavior, all + "\n")) w_.report("%s", all.c_str());
}

// A name there is one system or one observer. An observer that its own agent hands in again is replaced, as on the main node.
std::string MachineSystems::put(const New& n, uint16_t agent) {
    if (!w_.alive(n.machine) || (!w_.has<IPad>(n.machine) && !w_.has<Node>(n.machine))) return "this is no iPad or node";
    std::optional<List> list = tree_systems::list(w_, n.machine);
    if (!list) return "the list of its systems is still being read; send this again";
    auto s = std::find_if(list->begin(), list->end(), [&](const Listed& each) { return each.name == n.name; });
    const bool there = s != list->end(), hears = there && s->phase == World::Phase::Observers;
    const bool replaces = n.replaces || (hears && n.observer && ((!s->code && !s->snippet && !s->crashed) || s->author.agent == agent));
    if (const char* why = tree_systems::fixed_there(n.name)) return std::string("agents' code can't change it: ") + why;
    if (const std::string why = tree_systems::not_in_tree(n.name); !there && !why.empty() && is_davincis(w_, n.name)) return why;
    if (replaces && !there) return "there is none of that name to replace";
    const std::string away = "take that one away first with w.remove_system(ipad, \"" + n.name + "\")";
    if (n.replaces && hears) return "there is no system named " + n.name + " there to replace: it is " + (s->code || !s->why.empty() ? "an observer; " + away : "one of DaVinci's observers");
    if (there && !replaces) return "the name is taken there by " + whose(*s, agent) + "; give this one another name, or " + (hears || n.observer ? away : "change that one with replace_system");
    auto code = compiled(n);
    if (!code) return "its code is a function or a lambda of a snippet, named where the call stands";
    if (w_.has<IPad>(n.machine) && !code->second.ipad.error.empty()) return code->second.ipad.error;
    Listed native;
    if (w_.has<Node>(n.machine) && n.observation) {
        TypeDesc type = n.observation->type;
        if (bring_type(w_, type) == kNoType) return "the board can't have the event it hears";
        type.source.clear();
        Writer observer;
        compiler::put_desc(observer, type);
        observer.u8(uint8_t(n.observation->hears));
        observer.id(n.observation->entity);
        observer.u8(uint8_t(n.observation->existing));
        native.observer = std::move(observer.buf());
    }
    if (w_.has<Node>(n.machine)) {
        const Processor* processor = w_.get<Processor>(n.machine);
        std::string problem;
        if (processor && processor->type != ProcessorType::None && library_for(code->second, *processor).empty()) {
            const auto* bytes = host_.target_code(uint8_t(processor->type), code->first, problem);
            if (bytes && (!compiler::decode(*bytes, code->second) || library_for(code->second, *processor).empty())) problem = "the target compiler returned no usable library";
        }
        if (!processor || processor->type == ProcessorType::None || library_for(code->second, *processor).empty()) {
            const bool waiting = problem.empty();
            const std::string why = !problem.empty() ? problem : !processor || processor->type == ProcessorType::None
                                        ? "waiting for this machine's processor" : "compiling for this machine's processor";
            if (!there) {
                native.name = n.name;
                native.phase = n.observer ? World::Phase::Observers : World::Phase::Systems;
                native.author.agent = agent;
                native.since = w_.step_number();
                native.snippet = code->first;
                native.behavior = n.behavior;
                native.asynchronous = n.asynchronous;
                native.how_often = n.how_often;
                native.why = why;
                native.crashed = !waiting;
                list->push_back(std::move(native));
            } else if (s->code || (!s->snippet && !s->crashed)) {
                if (s->native.empty()) {
                    Writer empty;
                    empty.str("");
                    s->native = std::move(empty.buf());
                }
                TargetMetadata state;
                size_t prefix = 0;
                if (!target_metadata(*s, state, prefix)) return "its existing native metadata cannot be read";
                state.pending = waiting ? code->first : 0;
                state.behavior = waiting ? n.behavior : 0;
                state.agent = waiting ? agent : 0;
                state.observer = waiting ? std::move(native.observer) : std::vector<std::byte>{};
                if (!set_target_metadata(*s, state)) return "its existing native metadata cannot be read";
                s->why = why;
            } else {
                s->snippet = code->first;
                s->behavior = n.behavior;
                s->author.agent = agent;
                s->observer = std::move(native.observer);
                s->why = why;
                s->crashed = !waiting;
            }
            tree_systems::set_list(w_, n.machine, *list);
            if (waiting) behind_.insert(n.machine.v);
            return waiting ? std::string() : why;
        }
        if (!native_bundle(code->second, n.machine, native, &problem)) return problem.empty() ? "a library that its code needs is not available" : problem;
    }
    const Hash128 stored = store(code->second, n.machine);
    if (!stored) return "the board can't have a component that it uses";
    if (!there) {
        s = list->insert(list->end(), Listed{});
        s->name = n.name;
        s->how_often = n.how_often;
        s->phase = n.observer ? World::Phase::Observers : World::Phase::Systems;
    }
    s->code = stored;
    if (w_.has<Node>(n.machine)) {
        s->native = std::move(native.native);
        s->observer = std::move(native.observer);
        s->libraries = std::move(native.libraries);
        s->behavior = n.behavior;
    }
    s->snippet = code->first;
    s->asynchronous = n.asynchronous;
    s->since = w_.step_number();
    s->author.agent = agent;
    s->author_on = w_.author_enabled(agent);
    s->why.clear();
    s->crashed = false;
    tree_systems::set_list(w_, n.machine, *list);
    return {};
}

// The newest snippet that has this function by this name; one at rest isn't compiled again for new fields. A lambda has no name of its own, and only the snippet it stands in can have handed it in.
std::optional<std::pair<uint32_t, compiler::Code>> MachineSystems::compiled(const New& n) const {
    const std::vector<KeptSnippet>& all = host_.session().snippets;
    const auto newest = [&](uint64_t behavior, auto&& also) {
        return std::find_if(all.rbegin(), all.rend(), [&](const KeptSnippet& s) { return !s.rests && !s.code.empty() && contains(s.on_ipads, std::pair(n.name, behavior)) && also(s); });
    };
    if (!n.behavior) return std::nullopt;
    auto from = newest(n.behavior, [](const KeptSnippet&) { return true; });
    if (from == all.rend()) from = newest(0, [&](const KeptSnippet& s) { return contains(s.functions, n.behavior); });
    if (from == all.rend() && w_.has<Node>(n.machine))
        from = std::find_if(all.rbegin(), all.rend(), [&](const KeptSnippet& s) { return !s.rests && !s.code.empty() && contains(s.functions, n.behavior); });
    compiler::Code code;
    if (from == all.rend() || !compiler::decode(from->code, code)) return std::nullopt;
    return std::pair(from->id, std::move(code));
}

Hash128 MachineSystems::store(const compiler::Code& code, Id machine) {
    if (w_.has<Node>(machine)) {
        const Processor* processor = w_.get<Processor>(machine);
        if (!processor) return {};
        const auto library = library_for(code, *processor);
        if (library.empty()) return {};
        for (const auto* records : {&code.records, &code.used_records})
            for (const auto& record : *records) if (bring_type(w_, record.desc) == kNoType) return {};
        return w_.payloads().put(library.data(), library.size(), w_.step_number());
    }
    for (const TypeDesc& d : code.ipad.components)
        if (bring_type(w_, d) == kNoType) return {};
    return w_.payloads().put(code.ipad.module.data(), code.ipad.module.size(), w_.step_number());
}

bool MachineSystems::native_bundle(const compiler::Code& code, Id machine, Listed& system, std::string* why) {
    Writer out;
    const std::string build = code.processor == compiler::kHostProcessor ? host_.session().build : host_.target_build(code.processor);
    if (build.empty()) { if (why) *why = "the target code process's build identity is unavailable"; return false; }
    out.str(build);
    std::set<uint32_t> seen;
    const auto& snippets = host_.session().snippets;
    const std::function<bool(const compiler::Code&)> add = [&](const compiler::Code& each) {
        if (!seen.insert(each.id).second) return true;
        for (uint32_t id : each.needs) {
            const auto found = std::find_if(snippets.begin(), snippets.end(), [&](const KeptSnippet& s) { return s.id == id && !s.rests; });
            compiler::Code needed;
            if (found == snippets.end() || !compiler::decode(found->code, needed)) {
                if (why) *why = "a library that this system needs is unavailable";
                return false;
            }
            if (needed.processor != each.processor) {
                std::string problem;
                const auto* bytes = host_.target_code(each.processor, id, problem);
                if (!bytes || !compiler::decode(*bytes, needed)) {
                    if (why) *why = problem;
                    return false;
                }
            }
            if (!add(needed)) return false;
        }
        const Hash128 stored = store(each, machine);
        if (!stored) { if (why) *why = "the board can't have a component that the target code uses"; return false; }
        system.libraries.push_back(stored);
        const auto metadata = native_metadata(each);
        out.bytes(metadata.data(), metadata.size());
        return true;
    };
    if (!add(code)) return false;
    system.native = std::move(out.buf());
    if (code.processor != compiler::kHostProcessor) {
        const auto original = std::find_if(snippets.begin(), snippets.end(), [&](const KeptSnippet& s) { return s.id == code.id; });
        compiler::Code host;
        if (original == snippets.end() || !compiler::decode(original->code, host) || !set_target_metadata(system, TargetMetadata{.revision = host.number})) return false;
    }
    return true;
}

// What is refused replaces nothing, so a system goes only by replace_system. Until a list is here, all that a snippet puts into trees may be in it.
std::set<uint32_t> MachineSystems::snippets(const Registered& asked, uint16_t agent) const {
    std::set<uint32_t> ids;
    w_.query<const TreeSystems>().each([&](Id machine, const TreeSystems& systems) {
        const auto replaced = [&](const Listed& s) {
            const auto by = [&](const SystemEntry& e) { return e.ask == SystemEntry::Ask::Replace && e.machine == machine && e.name == s.name; };
            const auto heard_by = [&](const ObserverEntry& e) { return s.phase == World::Phase::Observers && s.author.agent == agent && e.machine == machine && e.name == s.name; };
            return std::any_of(asked.systems.begin(), asked.systems.end(), by) || std::any_of(asked.observers.begin(), asked.observers.end(), heard_by);
        };
        const std::optional<List> list = tree_systems::read(w_, systems.list);
        for (const KeptSnippet& s : host_.session().snippets)
            if (!list && !s.on_ipads.empty()) ids.insert(s.id);
        for (const Listed& s : list.value_or(List{})) {
            if ((s.code || s.snippet) && !s.crashed && !replaced(s)) ids.insert(s.snippet);
            if (!s.native.empty() && w_.has<Node>(machine)) {
                TargetMetadata state;
                size_t prefix = 0;
                if (target_metadata(s, state, prefix) && state.pending) ids.insert(state.pending);
            }
        }
    });
    return ids;
}

void MachineSystems::all_behind() {
    w_.query<const TreeSystems>().each([&](Id machine, const TreeSystems&) { behind_.insert(machine.v); });
}

void MachineSystems::follow() {
    if (authors_off_ != w_.authors_off()) {
        authors_off_ = w_.authors_off();
        all_behind();
    }
    std::erase_if(behind_, [&](uint64_t machine) { return follow(Id(machine)); });
}

// Each of agents' own gets the code that its snippet has now, and is off while its agent is. False while the list is on its way.
bool MachineSystems::follow(Id machine) {
    const TreeSystems* systems = w_.alive(machine) ? w_.get<TreeSystems>(machine) : nullptr;
    if (!systems) return true;
    const std::optional<List> had = tree_systems::read(w_, systems->list);
    if (!had) return false;
    const std::vector<KeptSnippet>& all = host_.session().snippets;
    List now = *had;
    bool ready = true;
    for (Listed& s : now) {
        const bool node = w_.has<Node>(machine);
        TargetMetadata target;
        size_t prefix = 0;
        if (node && (s.code || !s.native.empty()) && !target_metadata(s, target, prefix)) {
            s.why = "its existing native metadata cannot be read";
            s.crashed = true;
            continue;
        }
        if (!s.code && ((!s.snippet && !target.pending) || s.crashed)) continue;
        const Processor* processor = node ? w_.get<Processor>(machine) : nullptr;
        if (node && (!processor || processor->type == ProcessorType::None)) { ready = false; continue; }
        s.author_on = w_.author_enabled(s.author.agent);
        const auto failed = [&](const std::string& why) {
            s.why = why;
            if (target.pending) {
                target.pending = 0;
                target.behavior = 0;
                target.agent = 0;
                target.observer.clear();
                set_target_metadata(s, target);
            } else if (!s.code) s.crashed = true;
        };
        const uint32_t wanted = target.pending ? target.pending : s.snippet;
        const auto from = std::find_if(all.begin(), all.end(), [&](const KeptSnippet& each) { return each.id == wanted; });
        compiler::Code code;
        if (from == all.end() || !compiler::decode(from->code, code)) continue;
        if (processor && library_for(code, *processor).empty()) {
            if (s.code && !target.pending && target.revision == code.number) continue;
            std::string problem;
            const auto* bytes = host_.target_code(uint8_t(processor->type), wanted, problem);
            if (!bytes && problem.empty()) { ready = false; continue; }
            if (bytes && (!compiler::decode(*bytes, code) || library_for(code, *processor).empty())) problem = "the target compiler returned no usable library";
            if (!problem.empty()) { failed(problem); continue; }
        }
        if (const Hash128 stored = store(code, machine)) {
            if (node) {
                Listed native;
                std::string problem;
                if (!native_bundle(code, machine, native, &problem)) {
                    if (problem.empty()) ready = false;
                    else failed(problem);
                    continue;
                }
                s.native = std::move(native.native);
                s.libraries = std::move(native.libraries);
                if (target.pending) {
                    s.snippet = target.pending;
                    s.behavior = target.behavior;
                    s.author.agent = target.agent;
                    s.author_on = w_.author_enabled(target.agent);
                    if (!target.observer.empty()) s.observer = std::move(target.observer);
                    s.since = w_.step_number();
                    s.crashed = false;
                } else {
                    const auto behavior = std::find_if(from->on_ipads.begin(), from->on_ipads.end(), [&](const auto& one) { return one.first == s.name; });
                    if (behavior != from->on_ipads.end() && behavior->second) s.behavior = behavior->second;
                }
            }
            if (!s.code || target.pending) s.why.clear();
            s.code = stored;
        } else if (node) failed("the board can't have a component that the target code uses");
    }
    if (now != *had) tree_systems::set_list(w_, machine, now);
    return ready;
}

// What had ended before this board opened was told then.
void MachineSystems::tell_ended() {
    w_.query<const TreeSystems>().each([&](Id machine, const TreeSystems& systems) {
        const auto had = seen_.find(machine.v);
        if (had != seen_.end() && had->second.list == systems.list) return;
        const std::optional<List> list = tree_systems::read(w_, systems.list);
        if (!list) return;
        Seen now{systems.list, {}};
        for (const Listed& s : *list) {
            if (!s.crashed) continue;
            now.ended.emplace(s.name, s.since);
            if (had == seen_.end() || had->second.ended.contains({s.name, s.since})) continue;
            host_.tell(s.author.agent, s.name + (w_.has<Node>(machine) ? " is off on node " : " is off on iPad ") + std::to_string(machine.v) + " until corrected code is handed in for it: " + s.why);
        }
        seen_[machine.v] = std::move(now);
    });
}

} // namespace dv::code_process
