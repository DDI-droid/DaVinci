#include "agent/agent_components.hpp"

#include <algorithm>
#include <optional>

#include "davinci/agent_types.hpp"

namespace dv::code_process {

namespace {

// The whole numbers a kind of number holds exactly: up to so many bits, also below zero, and whether fractions too.
struct Numbers {
    int bits = 0;
    bool below_zero = false, fractions = false;
};

std::optional<Numbers> numbers(Scalar kind) {
    switch (kind) {
    case Scalar::Bool: return Numbers{1};
    case Scalar::U8: return Numbers{8};
    case Scalar::U16: return Numbers{16};
    case Scalar::U32: return Numbers{32};
    case Scalar::U64: return Numbers{64};
    case Scalar::I8: return Numbers{7, true};
    case Scalar::I16: return Numbers{15, true};
    case Scalar::I32: return Numbers{31, true};
    case Scalar::I64: return Numbers{63, true};
    case Scalar::F32: return Numbers{24, true, true};
    case Scalar::F64: return Numbers{53, true, true};
    default: return std::nullopt;
    }
}

bool keeps_all(const FieldInfo& had, const FieldDesc& now) {
    if (now.count < had.count) return false;
    if (now.kind == had.kind && now.size == had.size) return true;
    const std::optional<Numbers> from = numbers(had.kind), to = numbers(now.kind);
    return from && to && to->bits >= from->bits && to->below_zero >= from->below_zero && to->fractions >= from->fractions;
}

bool any_holds(const Store& s, TypeId t) {
    if (const int32_t pool = s.type(t).pool; pool >= 0) return s.pools[size_t(pool)].count > 0;
    for (uint32_t table = 1; table < s.tables.n; ++table)
        if (s.table_has(table, t) && s.tables[table].rows) return true;
    return false;
}

std::string against(const Store& s, const TypeDesc& now) {
    const TypeId t = s.find_type(now.name);
    if (t == kNoType || s.type(t).layout_hash == layout_hash(now)) return {};
    if (s.find_type(now.name, layout_hash(now)) != kNoType)
        return now.name + " had exactly these fields before, and the board can't go back to them; give one of them another name or place\n";
    if (!any_holds(s, t)) return {};
    std::string why;
    for (const FieldDesc& f : now.fields) {
        const auto had = std::find_if(s.type(t).fields.begin(), s.type(t).fields.end(), [&](const FieldInfo& each) { return each.name.view() == f.name; });
        if (had != s.type(t).fields.end() && !keeps_all(*had, f))
            why += now.name + "." + f.name + " has another type, which can't hold every value it had; add a field of another name, fill it from this one, then take this one away\n";
    }
    return why;
}

} // namespace

TypeId bring_type(World& w, const TypeDesc& d) {
    const TypeId had = w.store().find_type(d.name);
    const bool agents = had != kNoType && !w.store().type(had).source.view().empty();
    if (!agents || w.store().type(had).layout_hash == layout_hash(d)) return register_agent_type(w, d);
    w.report("%s has other fields on the board than in this code, so what this does with it is left out; "
             "send this again without its own struct of that name, to use the board's",
             d.name.c_str());
    return kNoType;
}

std::vector<compiler::Component> AgentComponents::all() const {
    std::vector<compiler::Component> all;
    const Store& s = w_.store();
    for (TypeId t = 0; t < s.type_count(); ++t) {
        const TypeInfo& type = s.type(t);
        if (!type.source.view().empty() && s.find_type(type.name.view()) == t) all.push_back({std::string(type.name.view()), type.layout_hash});
    }
    return all;
}

bool AgentComponents::differ(const std::vector<compiler::Record>& defined, const std::vector<TypeDesc>& changed) const {
    const std::vector<compiler::Component> had = all();
    return std::any_of(defined.begin(), defined.end(), [&](const compiler::Record& r) {
        const bool known = std::any_of(changed.begin(), changed.end(), [&](const TypeDesc& d) { return d.name == r.desc.name; });
        return !known && std::any_of(had.begin(), had.end(), [&](const compiler::Component& c) { return c.name == r.desc.name && c.layout != layout_hash(r.desc); });
    });
}

std::string AgentComponents::why_not(const std::vector<TypeDesc>& changed) const {
    std::string why;
    for (const TypeDesc& d : changed) why += against(w_.store(), d);
    return why;
}

void AgentComponents::change(const std::vector<TypeDesc>& changed) {
    for (TypeDesc d : changed) {
        const TypeId t = w_.store().find_type(d.name);
        if (t == kNoType) continue;
        const TypeInfo& had = w_.store().type(t);
        d.storage = had.storage;
        d.flags |= had.flags & ~uint32_t(kTypeTag);
        register_agent_type(w_, d);
        changed_.push_back(std::move(d));
    }
}

} // namespace dv::code_process
