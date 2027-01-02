#pragma once
#include <algorithm>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/store.hpp"
#include "davinci/sync.hpp"

// How a copy of the ECS and a trial read two stores beside each other.
namespace dv {

// Calls f(number, offset, size) for each field of a type; one that names none counts as one field.
template <class F> void each_field(const TypeInfo& t, F&& f) {
    if (!t.fields.n && t.size) f(0u, 0u, t.size);
    for (uint32_t k = 0; k < t.fields.n; ++k) f(k, t.fields[k].offset, t.fields[k].size * t.fields[k].count);
}

inline std::vector<TypeId> components_of(const Store& s, Id id) {
    const Table& t = s.tables[s.loc(id)->table];
    std::vector<TypeId> out(t.types, t.types + t.ntypes);
    if (s.may_have_sparse(id))
        for (size_t i = 0; i < s.pools.n; ++i)
            if (s.pool_get(s.pools[i], id)) out.push_back(s.pools[i].type);
    return out;
}

// What another store registers to have the same type.
inline TypeDesc desc_of(const Store& s, TypeId t) {
    Writer out;
    sync::write_typedef(s, t, out);
    Reader in(out.buf());
    TypeId number;
    return sync::read_typedef(in, number);
}

inline void forget_marks(Store& s) {
    s.drain_changes([](Id, TypeId, const void*) {});
    s.drain_log([](const StructOp&) {});
    s.drain_orphans([](const Orphan&) {});
}

} // namespace dv
