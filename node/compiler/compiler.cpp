#include "compiler/compiler.hpp"

#include <algorithm>
#include <utility>

#include "compiler/ipad.hpp"
#include "compiler/names.hpp"
#include "compiler/session.hpp"
#include "davinci/bytes.hpp"

namespace dv::compiler {

namespace {

// The child's answer.
std::vector<std::byte> encode(const Compiled& c) {
    Writer w;
    w.u8(c.ok);
    w.u8(c.lost);
    w.str(c.diagnostics);
    const std::vector<std::byte> code = encode(c.code);
    w.raw(code.data(), code.size());
    return std::move(w.buf());
}

bool decode(const std::vector<std::byte>& bytes, Compiled& c) {
    Reader r(bytes);
    c.ok = r.u8() != 0;
    c.lost = r.u8() != 0;
    c.diagnostics = r.str();
    const size_t code = r.left();
    return !r.failed() && decode(std::span(r.raw(code), code), c.code);
}

const Record* definition_in(const Code& code, const std::string& component) {
    const auto r = std::find_if(code.records.begin(), code.records.end(), [&](const Record& each) { return each.desc.name == component; });
    return r == code.records.end() ? nullptr : &*r;
}

bool has_c_names(const Code& code) {
    return std::any_of(code.names.begin(), code.names.end(), [&](const std::string& name) { return !name.starts_with("_Z") && name != code.start; });
}

} // namespace

struct Compiler::Known {
    // Without its library, which is only of use where it's loaded.
    Code code;
    bool loads = false;
};

Compiler::Compiler(Settings settings, std::unique_ptr<Names> names, std::unique_ptr<Session> session)
    : settings_(std::move(settings)), names_(std::move(names)), session_(std::move(session)), next_number_(settings_.first_number) {}

Compiler::~Compiler() = default;

std::unique_ptr<Compiler> Compiler::open(const Settings& settings, std::string* error) {
    auto names = std::make_unique<Names>();
    for (const std::string& file : settings.exports) {
        *error = names->add_exports(file);
        if (!error->empty()) return nullptr;
    }
    std::unique_ptr<Session> session = Session::open(settings, error);
    if (!session) return nullptr;
    return std::unique_ptr<Compiler>(new Compiler(settings, std::move(names), std::move(session)));
}

Compiled Compiler::compile(std::string_view source, const std::vector<Component>& components, bool native_only_allowed) {
    native_only_allowed_ = native_only_allowed;
    next_ = known_;
    components_.clear();
    for (const Component& c : components) components_[c.name] = c.layout;
    looked_at_.clear();
    made_.clear();
    unfit_.clear();
    changed_.clear();
    Code code;
    code.id = next_number_;
    code.processor = processor_of(settings_.processor);
    code.source = source;
    Compiled c = make(code);

    // Where the snippet also uses code that stands with an old definition, neither could come first if the new one stayed here.
    const std::vector<Record> changed = take_changes(c.code);
    const std::set<uint32_t> used = used_by(c.code.uses);
    std::map<uint32_t, std::vector<Record>> homes;
    for (const Record& r : changed) {
        const auto home = std::find_if(used.begin(), used.end(), [&](uint32_t id) { return definition_in(next_.at(id)->code, r.desc.name) != nullptr; });
        if (home != used.end()) homes[*home].push_back(r);
    }
    const bool fits = std::all_of(homes.begin(), homes.end(), [&](const auto& home) { return move_definitions(home.first, home.second, c.code); });
    if (fits && !homes.empty()) {
        c = make(Code(c.code));
        take_changes(c.code);
    }

    c.ok = c.ok && fits;
    if (!c.ok) {
        c.code = {};
        c.unfit = std::exchange(unfit_, {});
        return c;
    }
    c.changed = std::exchange(changed_, {});
    keep(c.code, true);
    c.first = std::exchange(made_, {});
    return c;
}

Again Compiler::again(std::span<const uint32_t> ids) {
    looked_at_.clear();
    unfit_.clear();
    changed_.clear();
    for (uint32_t id : ids) {
        if (const auto why = absent_.find(id); why != absent_.end()) unfit_.push_back({id, why->second});
        else freshen(id, true);
    }
    rest_outdated();
    return {std::exchange(made_, {}), std::exchange(changed_, {}), std::exchange(unfit_, {})};
}

// Loaded code that uses what changed and wasn't compiled again would load no more, so until something uses it, it's out.
void Compiler::rest_outdated() {
    const auto outdated = [&](uint32_t id) { return stale(next_.at(id)->code); };
    for (const auto& [id, k] : Codes(next_)) {
        const std::set<uint32_t> used = used_by(k->code.uses);
        if (!k->loads || !(outdated(id) || std::any_of(used.begin(), used.end(), outdated))) continue;
        Code code = k->code;
        put_to_rest(code);
        keep(code, false);
        made_.push_back(std::move(code));
    }
}

std::string Compiler::started(bool ok) {
    std::string problem;
    if (ok) std::swap(known_, next_);
    for (const auto& [id, k] : ok ? known_ : Codes()) {
        if (const auto had = next_.find(id); had != next_.end() && had->second == k) continue;
        problem += read_headers(k->code);
        if (k->loads) cold_.insert(id);
    }
    next_ = known_;
    take_used();
    return problem;
}

std::string Compiler::know(std::span<const Code> earlier) {
    std::string problems;
    next_ = known_;
    for (const Code& code : earlier) {
        const std::string problem = library_processor_problem(code);
        if (code.processor != processor_of(settings_.processor) || !problem.empty()) {
            problems += problem.empty() ? "code processor does not match compiler processor\n" : problem + "\n";
            continue;
        }
        next_number_ = std::max({next_number_, code.id + 1, code.number + 1});
        if (const std::string problem = read_headers(code); !problem.empty()) {
            problems += absent_[code.id] = problem;
            renew();
            continue;
        }
        keep(code, !code.library.empty());
        if (!code.library.empty()) cold_.insert(code.id);
    }
    known_ = next_;
    take_used();
    return problems;
}

std::string Compiler::read_headers(const Code& code) { return session_->has_headers(code) ? std::string() : session_->read_headers(code, lines_before(code.id)); }

void Compiler::keep(Code code, bool loads) {
    const auto k = std::make_shared<Known>();
    k->code = std::move(code);
    k->code.library = {};
    k->loads = loads;
    next_[k->code.id] = k;
}

// Compiles a snippet once all it uses is up to date and has a library where it needs one.
Compiled Compiler::make(const Code& snippet) {
    for (;;) {
        Code code = snippet;
        follow_components(code);
        for (const auto& [name, use] : outside_of(code).names) freshen(use.id, false);
        Compiled c = build(std::move(code));
        const auto absent = [&](uint32_t id) { return !next_.at(id)->loads; };
        if (!c.ok || std::none_of(c.code.needs.begin(), c.code.needs.end(), absent)) return c;
        for (uint32_t id : c.code.needs)
            if (absent(id) && !freshen(id, true)) return {false, unfit_.back().diagnostics, std::move(c.code), {}, {}, {}, false};
    }
}

Compiled Compiler::build(Code code) {
    on_compile();
    code.number = next_number_++;
    const Outside outside = outside_of(code);
    make_room_for(code, outside);
    std::string problem;
    const std::vector<std::byte> answer = child_.run(
        settings_.deadline,
        [&](const Child::Answer& tell) {
            session_->at_error_limit([&](const std::string& said) { tell(encode(Compiled{false, said, code, {}, {}, {}, false})); });
            tell(encode(build_here(code, outside)));
        },
        &problem);
    Compiled c;
    if (!decode(answer, c)) return {false, problem, {}, {}, {}, {}, false};
    return c;
}

// In the forked child.
Compiled Compiler::build_here(Code& code, const Outside& outside) {
    for (const auto& [name, use] : outside.names)
        if (std::string problem = take(use.id); !problem.empty()) return {false, problem, {}, {}, {}, {}, true};
    for (const auto& [id, k] : next_) {
        if (!k->loads) continue;
        session_->made(k->code.names);
        names_->add_loaded(k->code.names);
    }
    if (const auto had = known_.find(code.id); had != known_.end() && had->second->loads) names_->set_mark(kMark + std::to_string(code.number));
    Session::Modules parts;
    bool ok = session_->parse(code, outside, &parts);
    if (ok) {
        const std::set<uint32_t> used = used_by(code.uses);
        code.used_records.clear();
        code.used_shaders.clear();
        for (uint32_t id : used) {
            const Known& k = *next_.at(id);
            if (k.loads) names_->add(k.code.names);
            code.used_records.insert(code.used_records.end(), k.code.records.begin(), k.code.records.end());
            code.used_shaders.insert(code.used_shaders.end(), k.code.shaders.begin(), k.code.shaders.end());
        }
        ok = session_->link(code, std::move(parts), *names_, [&](const std::string& name) { return owner_of(name, used); });
    }
    const bool allow_native = native_only_allowed_ || !code.ipad.error.empty();
    const std::string problem = ok ? compile_for_ipads(code) : std::string();
    if (ok && allow_native && !problem.empty()) {
        code.ipad.error = problem;
        for (const IPadCall& call : session_->ipad_calls()) code.ipad.systems.push_back({call.name, call.symbol});
        return {true, session_->messages(), std::move(code), {}, {}, {}, false};
    }
    return {ok && problem.empty(), session_->messages() + problem, std::move(code), {}, {}, {}, false};
}

// The problem, or empty.
std::string Compiler::compile_for_ipads(Code& code) const {
    code.ipad = {};
    if (session_->ipad_calls().empty()) return {};
    std::vector<const Code*> all;
    add_used(code, all);
    all.push_back(&code);
    std::vector<IPadPart> parts;
    for (const Code* each : all) parts.push_back({each->number, &session_->ipad_text(each->number), &each->records});
    return make_ipad_code(settings_, parts, session_->ipad_calls(), code.ipad);
}

// The snippets this one uses, each after those that it uses itself.
void Compiler::add_used(const Code& code, std::vector<const Code*>& all) const {
    for (const Use& u : code.uses) {
        const auto used = next_.find(u.id);
        if (u.id == code.id || used == next_.end() || std::find(all.begin(), all.end(), &used->second->code) != all.end()) continue;
        add_used(used->second->code, all);
        all.push_back(&used->second->code);
    }
}

// Brings a snippet up to date with what it uses, and gives it a library if it's to be loaded. False when it, or what it uses, doesn't fit any more.
bool Compiler::freshen(uint32_t id, bool load) {
    if (unfits(id) || !next_.contains(id)) return false;
    const std::set<uint32_t> used = used_by(next_.at(id)->code.uses);
    if (looked_at_.insert(id).second)
        for (uint32_t each : used) freshen(each, false);
    if (const auto misfit = std::find_if(unfit_.begin(), unfit_.end(), [&](const Unfit& u) { return used.contains(u.id); }); misfit != unfit_.end()) {
        unfit_.push_back({id, std::string(misfit->diagnostics)});
        return false;
    }
    const std::shared_ptr<const Known> now = next_.at(id);
    return stale(now->code) || (load && !now->loads) ? remake(now->code, load) : true;
}

bool Compiler::remake(Code code, bool load) {
    const uint32_t id = code.id;
    const bool loads = load || next_.at(id)->loads;
    Compiled c = make(code);
    const auto old = std::find_if(c.code.records.begin(), c.code.records.end(), [&](const Record& r) { return !r.size && moved(r, id); });
    if (c.ok && old != c.code.records.end()) {
        c.ok = false;
        c.diagnostics = "error: a macro defines '" + old->desc.name + "' here, so it can't take the component's new fields\n";
    }
    if (!c.ok) {
        unfit_.push_back({id, c.diagnostics});
        return false;
    }
    take_changes(c.code);
    if (!loads) put_to_rest(c.code);
    keep(c.code, loads);
    std::erase_if(made_, [&](const Code& had) { return had.id == id; });
    made_.push_back(std::move(c.code));
    return true;
}

// The definitions of the board's components that lay them out anew, also by a component in them; from now on that is their layout.
std::vector<Record> Compiler::take_changes(const Code& code) {
    std::vector<Record> changed;
    for (const Record& r : code.records) {
        const auto had = components_.find(r.desc.name);
        if (had == components_.end() || std::exchange(had->second, layout_hash(r.desc)) == layout_hash(r.desc)) continue;
        changed.push_back(r);
        std::erase_if(changed_, [&](const TypeDesc& before) { return before.name == r.desc.name; });
        changed_.push_back(r.desc);
    }
    return changed;
}

// Puts new definitions where the old ones stand, with what they use of other snippets; `from`, which brought them, takes them from there.
bool Compiler::move_definitions(uint32_t home, const std::vector<Record>& definitions, Code& from) {
    looked_at_.clear();
    Code code = next_.at(home)->code;
    for (const Record& r : definitions) {
        replace_definition(code, *definition_in(code, r.desc.name), 0, r.desc.source);
        replace_definition(from, r, home, "");
    }
    for (const Use& u : from.uses)
        if (u.id != home && !used_by({u}).contains(home)) code.uses.push_back(u);
    return remake(std::move(code), false);
}

// The board's components that this code defined and another snippet defines now are that one's here too.
void Compiler::follow_components(Code& code) const {
    for (const Record& r : code.records)
        if (moved(r, code.id) && r.size) replace_definition(code, r, home_of(r.desc.name), "");
    const std::vector<Edit> edits = code.edits;
    for (const Edit& e : edits) {
        if (!e.home) continue;
        const uint32_t now = home_of(e.name), home = now ? now : e.home;
        const auto there = next_.find(home);
        const Record* definition = there == next_.end() ? nullptr : definition_in(there->second->code, e.name);
        if (!definition) continue;
        Record here{"", {}, e.begin, e.size};
        here.desc.name = e.name;
        replace_definition(code, here, home, alias_of(*definition));
    }
}

bool Compiler::unfits(uint32_t id) const {
    return std::any_of(unfit_.begin(), unfit_.end(), [&](const Unfit& u) { return u.id == id; });
}

// Whether a component this snippet defines is laid out otherwise on the board, by a definition in another one.
bool Compiler::moved(const Record& definition, uint32_t id) const {
    const auto now = components_.find(definition.desc.name);
    if (now == components_.end() || now->second == layout_hash(definition.desc)) return false;
    const uint32_t home = home_of(definition.desc.name);
    return home && home != id;
}

// Whether something it uses is another compile than the one it was compiled with.
bool Compiler::stale(const Code& code) const {
    const auto changed = [&](const Use& u) {
        const auto used = next_.find(u.id);
        return used == next_.end() || used->second->code.number != u.number;
    };
    return std::any_of(code.uses.begin(), code.uses.end(), changed) ||
           std::any_of(code.records.begin(), code.records.end(), [&](const Record& r) { return moved(r, code.id); });
}

// The snippet compiled last of those that define a component as it is on the board; 0 when none does.
uint32_t Compiler::home_of(const std::string& component) const {
    const auto c = components_.find(component);
    if (c == components_.end()) return 0;
    uint32_t home = 0, number = 0;
    for (const auto& [id, k] : next_) {
        const Record* r = k->code.number > number ? definition_in(k->code, component) : nullptr;
        if (!r || layout_hash(r->desc) != c->second) continue;
        home = id;
        number = k->code.number;
    }
    return home;
}

// All snippets that these uses reach, also through other snippets.
std::set<uint32_t> Compiler::used_by(const std::vector<Use>& uses) const {
    std::set<uint32_t> all;
    std::vector<Use> left = uses;
    while (!left.empty()) {
        const uint32_t id = left.back().id;
        left.pop_back();
        const auto used = next_.find(id);
        if (used == next_.end() || !all.insert(id).second) continue;
        left.insert(left.end(), used->second->code.uses.begin(), used->second->code.uses.end());
    }
    return all;
}

// The macros and using-directives of all earlier snippets, each as the last one left it.
std::vector<Line> Compiler::lines_before(uint32_t id) const {
    std::map<std::string, std::string> last;
    for (auto k = next_.begin(); k != next_.lower_bound(id); ++k)
        for (const Line& l : k->second->code.lines) last[l.name] = l.text;
    std::vector<Line> lines;
    for (auto& [name, text] : last) lines.push_back({name, std::move(text)});
    return lines;
}

// What a snippet used when it was compiled before.
Outside Compiler::outside_before(const Code& code) const {
    Outside outside{{}, lines_before(code.id)};
    for (const Edit& e : code.edits)
        if (e.home) add_use(outside, e.name, e.home);
    for (const Use& u : code.uses) add_use(outside, u.name, u.id);
    return outside;
}

// That, and else of each name in its text the newest earlier snippet that declares it.
Outside Compiler::outside_of(const Code& code) const {
    Outside outside = outside_before(code);
    std::unordered_set<std::string> said = session_->names_in(text_of(code).body);
    // A macro says more, and so may the ones in it.
    std::vector<Line> macros = outside.lines;
    const auto expand = [&](const Line& l) {
        if (!said.contains(l.name)) return false;
        said.merge(session_->names_in(l.text));
        return true;
    };
    while (std::erase_if(macros, expand)) {}
    for (auto k = std::make_reverse_iterator(next_.lower_bound(code.id)); k != next_.rend(); ++k)
        for (const std::string& name : k->second->code.declares)
            if (said.contains(name)) add_use(outside, name, k->first);
    return outside;
}

// Unless the name means something already.
void Compiler::add_use(Outside& outside, const std::string& name, uint32_t id) const {
    const auto k = next_.find(id);
    if (k != next_.end() && !unfits(id)) outside.names.emplace(name, Use{name, id, k->second->code.number});
}

// Which snippet's library defines this: rather one that the code uses anyway.
uint32_t Compiler::owner_of(const std::string& name, const std::set<uint32_t>& used) const {
    const auto defines = [&](uint32_t id) {
        const std::vector<std::string>& names = next_.at(id)->code.names;
        return std::find(names.begin(), names.end(), name) != names.end();
    };
    if (const auto id = std::find_if(used.begin(), used.end(), defines); id != used.end()) return *id;
    const auto k = std::find_if(next_.begin(), next_.end(), [&](const auto& each) { return defines(each.first); });
    return k == next_.end() ? 0 : k->first;
}

// Into the session, after all it uses. The problem, or empty.
std::string Compiler::take(uint32_t id) {
    const Code& code = next_.at(id)->code;
    if (session_->has(code.number)) return {};
    for (const Use& u : code.uses)
        if (next_.contains(u.id))
            if (std::string problem = take(u.id); !problem.empty()) return problem;
    taken_[id] = code.number;
    return session_->take(code, outside_before(code));
}

// Later code tends to use what loaded code uses, so the session takes that in for all to come.
void Compiler::take_used() {
    std::string problem;
    const auto all_there = [&](const std::vector<Use>& uses) { return std::all_of(uses.begin(), uses.end(), [&](const Use& u) { return known_.contains(u.id); }); };
    std::erase_if(cold_, [&](uint32_t id) {
        const std::vector<Use>& uses = known_.at(id)->code.uses;
        const std::set<uint32_t> used = used_by(uses);
        if (!all_there(uses) || !std::all_of(used.begin(), used.end(), [&](uint32_t u) { return all_there(known_.at(u)->code.uses); })) return false;
        for (uint32_t u : used)
            if (problem.empty()) problem = take(u);
        return true;
    });
    // The next snippet that uses it finds out.
    if (!problem.empty()) renew();
}

// A C name is one for the whole session, so an earlier compile that defines it has to be out of it.
void Compiler::make_room_for(const Code& code, const Outside& outside) {
    std::vector<Use> uses;
    for (const auto& [name, use] : outside.names) uses.push_back(use);
    std::set<uint32_t> coming = used_by(uses);
    coming.insert(code.id);
    const bool taken_before = std::any_of(coming.begin(), coming.end(), [&](uint32_t id) {
        const auto had = taken_.find(id);
        const auto k = next_.find(id);
        return had != taken_.end() && k != next_.end() && (id == code.id || had->second != k->second->code.number) && has_c_names(k->second->code);
    });
    if (taken_before) renew();
}

// A session without the snippets of the last one; it takes in what comes up.
void Compiler::renew() {
    std::string error;
    std::unique_ptr<Session> session = Session::open(settings_, &error);
    if (!session) return;
    session_ = std::move(session);
    taken_.clear();
    for (const auto& [id, k] : next_) read_headers(k->code);
}

} // namespace dv::compiler
