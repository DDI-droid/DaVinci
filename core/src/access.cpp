#include "davinci/access.hpp"

#include <algorithm>
#include <unordered_set>
#include <vector>

#include "davinci/payloads.hpp"

namespace dv {

namespace {

const Access* access_at(World& w, Id id, TypeId t) { return t == kNoType ? nullptr : static_cast<const Access*>(w.store().get(id, t)); }

TypeId access_type(World& w) { return w.store().find_type(Reflect<Access>::name); }

bool listed(World& w, Hash128 list, uint16_t device) {
    const auto* data = list ? w.payloads().fetch(list, w.step_number()) : nullptr;
    if (!data) return false;
    const auto* v = reinterpret_cast<const uint64_t*>(data->data());
    return std::binary_search(v, v + data->size() / sizeof(uint64_t), uint64_t(device));
}

bool holds(World& w, const Access& a, Right right, Id id, uint16_t device) {
    uint8_t g = a.grants[size_t(right)];
    if (g & kToEveryone) return true;
    if ((g & kToOwner) && authority_of(w, id).device == device) return true;
    return (g & kToListed) && listed(w, a.listed, device);
}

} // namespace

Access default_access() {
    Access a;
    a.grants[size_t(Right::AddChild)] |= kToEveryone;
    return a;
}

Access open_access(std::initializer_list<Right> rights) {
    Access a = default_access();
    for (Right r : rights) a.grants[size_t(r)] |= kToEveryone;
    return a;
}

Hash128 device_list(World& w, std::span<const uint16_t> devices) { return sorted_list(w, std::vector<uint64_t>(devices.begin(), devices.end())); }

Id access_source(World& w, Id id) {
    TypeId t = access_type(w);
    if (t == kNoType || !w.alive(id)) return Id{};
    Id nearest, enforced, top;
    auto look = [&](Id e) {
        const Access* a = access_at(w, e, t);
        if (!a) return;
        if (!nearest) nearest = e;
        if (a->enforced) enforced = e;
    };
    for (Id e = id; e; e = w.parent(e)) {
        look(e);
        top = e;
    }
    if (Id r = root(w); r && r != top) look(r);
    return enforced ? enforced : nearest;
}

Access effective_access(World& w, Id id) {
    const Access* a = access_at(w, access_source(w, id), access_type(w));
    return a ? *a : default_access();
}

bool may(World& w, Id id, Right right, uint16_t device) { return device == kNodeDevice || holds(w, effective_access(w, id), right, id, device); }

bool may_add_child(World& w, Id parent, uint16_t device) {
    if (device == kNodeDevice) return true;
    return may(w, parent && w.alive(parent) ? parent : root(w), Right::AddChild, device);
}

bool access_allows(World& w, ReqOp op, Id target, TypeId t, Id parent, uint16_t device) {
    if (device == kNodeDevice) return true;
    switch (op) {
    case ReqOp::Set:
    case ReqOp::Remove: return may(w, target, t != kNoType && t == access_type(w) ? Right::ChangeAccess : Right::Change, device);
    case ReqOp::Event: return may(w, target, Right::Change, device);
    case ReqOp::Destroy: return may(w, target, Right::Remove, device);
    case ReqOp::Parent: return may(w, target, Right::Change, device) && may_add_child(w, parent, device);
    case ReqOp::Create: return may_add_child(w, parent, device);
    case ReqOp::Move: return may(w, target, Right::Move, device);
    }
    return false;
}

AccessTags::AccessTags(World& w) : w_(w) { t_tag_ = w_.type<Changeable>(); }

void AccessTags::bind() {
    t_access_ = access_type(w_);
    t_auth_ = w_.store().find_type(Reflect<Authority>::name);
}

void AccessTags::mark(Id id, bool subtree) {
    bool& m = marked_[id.v];
    m = m || subtree;
}

void AccessTags::note(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    bind();
    auto is = [](TypeId t, TypeId want) { return want != kNoType && t == want; };
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        bool add_remove = op.op == Op::Add || op.op == Op::Remove;
        if (op.op == Op::Create) mark(op.id, false);
        else if (op.op == Op::Parent || (add_remove && is(op.type, t_access_))) mark(op.id, true);
        else if (add_remove && is(op.type, t_auth_)) mark(op.id, false);
    }
    for (const Change& c : changes) {
        if (is(c.type, t_access_)) mark(c.id, true);
        else if (is(c.type, t_auth_)) mark(c.id, false);
    }
}

void AccessTags::refresh() {
    if ((!all_ && marked_.empty()) || w_.iterating()) return;
    bind();
    Id r = root(w_);
    if (r && marked_.count(r.v) && marked_[r.v]) all_ = true;
    std::vector<Id> todo;
    if (all_) {
        Store& s = w_.store();
        for (uint32_t ti = 1; ti < s.tables.n; ++ti) todo.insert(todo.end(), s.tables[ti].ids, s.tables[ti].ids + s.tables[ti].rows);
    } else {
        std::unordered_set<uint64_t> seen;
        for (auto [v, subtree] : marked_) {
            std::vector<Id> stack{Id(v)};
            while (!stack.empty()) {
                Id e = stack.back();
                stack.pop_back();
                if (!w_.alive(e) || !seen.insert(e.v).second) continue;
                todo.push_back(e);
                if (subtree)
                    for (Id k : w_.kids(e)) stack.push_back(k);
            }
        }
    }
    all_ = false;
    marked_.clear();
    for (Id e : todo) retag(e);
}

void AccessTags::retag(Id id) {
    Store& s = w_.store();
    bool allowed = may(w_, id, Right::Change, w_.device());
    if (s.has(id, t_tag_) == allowed) return;
    if (allowed) s.add(id, t_tag_, nullptr);
    else s.remove(id, t_tag_);
}

} // namespace dv
