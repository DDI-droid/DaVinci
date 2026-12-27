#include "davinci/lib/order.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace dv::order {

namespace {

constexpr int kKeyBytes = 16;
static_assert(sizeof(Placement::order) == kKeyBytes);
// Salts and room: a second jitter word from the id, and the least room between keys that holds one more.
constexpr uint64_t kJitterSalt = 0x5bd1e995ull;
constexpr Key kLeastRoom = 2;

uint64_t mix(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

Key jitter_of(Id id) { return (Key(mix(id.v)) << 64) | Key(mix(id.v ^ kJitterSalt)); }
Key small_jitter(Id id) { return jitter_of(id) & ((Key(1) << kJitterBits) - 1); }

Key key_at(const std::vector<Entry>& s, long i) { return i < 0 ? 0 : i >= long(s.size()) ? kMaxKey : s[size_t(i)].key; }

void write_key(World& w, Index* index, Id id, Key k) {
    Placement p = *w.get<Placement>(id);
    set_key(p, k);
    w.set(id, p);
    if (index) index->update(w, id);
}

// A key a step above lo when there is room, so keys stay short, else halfway to the top.
std::optional<Key> above(Key lo, Id id) {
    if (kMaxKey - lo > kStep + small_jitter(id)) return lo + kStep + small_jitter(id);
    return between(lo, kMaxKey, id);
}

// A key for an entity on top of the one that has `last`; the first of a parent's children starts in the middle.
Key on_top(Key last, Id id) {
    if (last == 0) return kMiddle + small_jitter(id);
    return above(last, id).value_or(kMaxKey);
}

// A key a step below hi when there is room, else halfway to the bottom.
std::optional<Key> below(Key hi, Id id) {
    if (hi > kStep + small_jitter(id)) return hi - kStep - small_jitter(id);
    return between(0, hi, id);
}

// Spreads keys evenly over the open interval (lo, hi) for `count` elements; false when it is too narrow.
bool spread(Key lo, Key hi, size_t count, std::vector<Key>& out) {
    if (hi <= lo) return false;
    Key room = hi - lo;
    if (room <= Key(count)) return false;
    Key step = room / Key(count + 1);
    out.clear();
    for (size_t i = 1; i <= count; ++i) out.push_back(lo + step * Key(i));
    return true;
}

// Siblings s[a+1 .. b-1] plus the moved element take `keys`; a and b bound the window and are never written.
struct Window {
    bool ok = false;
    long a = 0, b = 0;
    std::vector<Key> keys;
    long blocked_above = -1, blocked_below = -1;
};

// Widens a window around q over siblings this device may change until it holds them all, or says what blocks it.
Window grow(World& w, const std::vector<Entry>& s, long q, const MayChange& may_change) {
    long n = long(s.size());
    Window win{false, q - 1, q, {}, -1, -1};
    for (bool down = true;; down = !down) {
        if (spread(key_at(s, win.a), key_at(s, win.b), size_t(win.b - win.a), win.keys)) {
            win.ok = true;
            return win;
        }
        bool can_down = win.a >= 0 && may_change(w, s[size_t(win.a)].id);
        bool can_up = win.b < n && may_change(w, s[size_t(win.b)].id);
        if (!can_down && !can_up) {
            win.blocked_above = win.b < n ? win.b : -1;
            win.blocked_below = win.a >= 0 ? win.a : -1;
            return win;
        }
        if ((down && can_down) || !can_up) --win.a;
        else ++win.b;
    }
}

void apply(World& w, Index* index, const std::vector<Entry>& s, const Window& win, long q, Id id) {
    size_t i = 0;
    for (long j = win.a + 1; j < q; ++j) write_key(w, index, s[size_t(j)].id, win.keys[i++]);
    write_key(w, index, id, win.keys[i++]);
    for (long j = q; j < win.b; ++j) write_key(w, index, s[size_t(j)].id, win.keys[i++]);
}

// A key for id at position p among its other siblings s: directly when there is room, so a move writes one key.
std::optional<Key> direct(const std::vector<Entry>& s, long p, Id id) {
    if (s.empty()) return kMiddle + small_jitter(id);
    if (p == long(s.size())) return above(key_at(s, p - 1), id);
    if (p == 0) return below(key_at(s, 0), id);
    return between(key_at(s, p - 1), key_at(s, p), id);
}

// Puts id at position p, else at the nearest position the blocking siblings leave, above first, then below.
bool settle(World& w, Index* index, const std::vector<Entry>& s, long p, Id id, const MayChange& may_change) {
    if (std::optional<Key> k = direct(s, p, id)) {
        write_key(w, index, id, *k);
        return true;
    }
    long n = long(s.size());
    for (long q = p; q <= n;) {
        Window win = grow(w, s, q, may_change);
        if (win.ok) {
            apply(w, index, s, win, q, id);
            return true;
        }
        if (win.blocked_above < 0) break;
        q = win.blocked_above + 1;
    }
    for (long q = p - 1; q >= 0;) {
        Window win = grow(w, s, q, may_change);
        if (win.ok) {
            apply(w, index, s, win, q, id);
            return true;
        }
        if (win.blocked_below < 0) break;
        q = win.blocked_below;
    }
    return false;
}

// The element's siblings without it.
std::vector<Entry> others(const Index& index, Id parent, Id id) {
    std::vector<Entry> s;
    if (const std::set<Entry>* kids = index.children(parent))
        for (const Entry& e : *kids)
            if (e.id != id) s.push_back(e);
    return s;
}

// A parent's children from their Placements: by key, then new ones that have none yet, which go on top in id order.
std::vector<Entry> in_order(World& w, Id parent) {
    std::vector<Entry> s;
    for (Id kid : w.kids(parent))
        if (const Placement* p = w.get<Placement>(kid)) s.push_back({key_of(*p), kid});
    std::sort(s.begin(), s.end(), [](const Entry& a, const Entry& b) { return !a.key != !b.key ? a.key != 0 : a < b; });
    return s;
}

// Moves id right above `below` among its other siblings s, or to the bottom; false when `below` isn't one of them.
bool place_among(World& w, Index* index, const std::vector<Entry>& s, Id id, Id below, const MayChange& may_change) {
    long p = 0;
    if (below) {
        auto at = std::find_if(s.begin(), s.end(), [&](const Entry& e) { return e.id == below; });
        if (at == s.end()) return false;
        p = long(at - s.begin()) + 1;
    }
    return settle(w, index, s, p, id, may_change);
}

// Keys new siblings in id order, on top of the one that has `last`.
void key_new(World& w, std::vector<Id> siblings, Key last) {
    std::sort(siblings.begin(), siblings.end());
    for (Id id : siblings) write_key(w, nullptr, id, last = on_top(last, id));
}

// Above every sibling.
constexpr Entry kTop{kMaxKey, Id(UINT64_MAX)};

// Puts id right above `below`, in one pass over its siblings, which can be nearly the whole board; they are sorted only when there is no room.
bool put(World& w, Id id, Id below) {
    const Entry place = below == kTop.id ? kTop : Entry{below ? key_of(*w.get<Placement>(below)) : 0, below};
    Entry under, over = kTop;
    Key last = 0;
    std::vector<Id> unkeyed;
    for (Id kid : w.kids(w.parent(id))) {
        const Placement* p = kid == id ? nullptr : w.get<Placement>(kid);
        if (!p) continue;
        const Entry e{key_of(*p), kid};
        if (!e.key) unkeyed.push_back(kid);
        else if (place < e) over = std::min(over, e);
        else under = std::max(under, e);
        last = std::max(last, e.key);
    }
    if (!unkeyed.empty()) {
        key_new(w, std::move(unkeyed), last);
        return put(w, id, below);
    }
    std::vector<Entry> beside;
    if (under.key) beside.push_back(under);
    const long at = long(beside.size());
    if (over.id != kTop.id) beside.push_back(over);
    if (const std::optional<Key> key = direct(beside, at, id)) {
        write_key(w, nullptr, id, *key);
        return true;
    }
    std::vector<Entry> all = in_order(w, w.parent(id));
    std::erase_if(all, [&](const Entry& e) { return e.id == id; });
    return settle(w, nullptr, all, std::upper_bound(all.begin(), all.end(), place) - all.begin(), id, any_may_change);
}

bool has_place(World& w, Id id) {
    if (w.get<Placement>(id)) return true;
    w.report("entity %llu has no Placement, so it has no place among its siblings", (unsigned long long)id.v);
    return false;
}

} // namespace

Key key_of(const Placement& p) {
    uint64_t high, low;
    std::memcpy(&high, p.order, sizeof(high));
    std::memcpy(&low, p.order + sizeof(high), sizeof(low));
    return Key(__builtin_bswap64(high)) << 64 | __builtin_bswap64(low);
}

void set_key(Placement& p, Key k) {
    for (int i = kKeyBytes - 1; i >= 0; --i) {
        p.order[i] = uint8_t(k);
        k >>= 8;
    }
}

bool any_may_change(World&, Id) { return true; }

// The board's root is the board itself, not an element drawn over others, so it has no place among siblings.
void Index::update(World& w, Id id) {
    const Placement* p = w.alive(id) && !w.has<Root>(id) ? w.get<Placement>(id) : nullptr;
    if (!p) {
        erase(id);
        return;
    }
    std::pair<uint64_t, Key> now{w.parent(id).v, key_of(*p)};
    auto it = at_.find(id.v);
    if (it != at_.end()) {
        if (it->second == now) return;
        children_[it->second.first].erase({it->second.second, id});
    }
    children_[now.first].insert({now.second, id});
    at_[id.v] = now;
    ++version_;
}

void Index::erase(Id id) {
    auto it = at_.find(id.v);
    if (it == at_.end()) return;
    auto kids = children_.find(it->second.first);
    kids->second.erase({it->second.second, id});
    if (kids->second.empty()) children_.erase(kids);
    at_.erase(it);
    ++version_;
}

void Index::rebuild(World& w) {
    children_.clear();
    at_.clear();
    ++version_;
    w.query<const Placement>().each([&](Id id, const Placement&) { update(w, id); });
}

const std::set<Entry>* Index::children(Id parent) const {
    auto it = children_.find(parent.v);
    return it == children_.end() ? nullptr : &it->second;
}

std::optional<std::pair<Id, Entry>> Index::find(Id id) const {
    auto it = at_.find(id.v);
    if (it == at_.end()) return std::nullopt;
    return std::make_pair(Id(it->second.first), Entry{it->second.second, id});
}

uint32_t Index::rank(Id id) const {
    if (ranked_ != version_) rank_all();
    auto it = ranks_.find(id.v);
    return it == ranks_.end() ? UINT32_MAX : it->second;
}

// Depth first from each parent the index does not hold, in id order: a parent, then its children in key order.
void Index::rank_all() const {
    ranks_.clear();
    ranks_.reserve(at_.size());
    std::vector<uint64_t> tops;
    for (const auto& [parent, kids] : children_)
        if (!at_.count(parent)) tops.push_back(parent);
    std::sort(tops.begin(), tops.end());
    uint32_t next = 0;
    std::vector<uint64_t> stack;
    auto push_children = [&](uint64_t parent) {
        auto it = children_.find(parent);
        if (it == children_.end()) return;
        for (auto e = it->second.rbegin(); e != it->second.rend(); ++e) stack.push_back(e->id.v);
    };
    for (uint64_t top : tops) {
        push_children(top);
        while (!stack.empty()) {
            uint64_t id = stack.back();
            stack.pop_back();
            ranks_[id] = next++;
            push_children(id);
        }
    }
    ranked_ = version_;
}

Key after_last(const Index& index, Id parent, Id id) {
    const std::set<Entry>* kids = index.children(parent);
    return on_top(kids && !kids->empty() ? kids->rbegin()->key : 0, id);
}

std::optional<Key> between(Key lo, Key hi, Id id) {
    if (hi <= lo || hi - lo < kLeastRoom) return std::nullopt;
    Key quarter = (hi - lo) / 4;
    if (quarter == 0) return lo + 1;
    return lo + quarter + jitter_of(id) % (2 * quarter);
}

bool place_above(World& w, Index& index, Id id, Id below_id, const MayChange& may_change) {
    if (!w.get<Placement>(id) || !may_change(w, id)) return false;
    return place_among(w, &index, others(index, w.parent(id), id), id, below_id, may_change);
}

bool to_front(World& w, Index& index, Id id, const MayChange& may_change) {
    if (!w.get<Placement>(id)) return false;
    std::vector<Entry> s = others(index, w.parent(id), id);
    return place_above(w, index, id, s.empty() ? Id{} : s.back().id, may_change);
}

bool to_back(World& w, Index& index, Id id, const MayChange& may_change) { return place_above(w, index, id, Id{}, may_change); }

bool to_front(World& w, Id id) {
    if (w.deferred()) return w.reorder(StructChange::Kind::ToFront, id);
    return has_place(w, id) && put(w, id, kTop.id);
}

bool to_back(World& w, Id id) { return place_above(w, id, Id{}); }

bool place_above(World& w, Id id, Id below) {
    if (w.deferred()) return w.reorder(StructChange::Kind::PlaceAbove, id, below);
    if (!has_place(w, id)) return false;
    const Id parent = w.parent(id);
    const bool siblings = parent && below != id && w.parent(below) == parent && w.get<Placement>(below);
    if (!below || siblings) return put(w, id, below);
    w.report("entity %llu is not placed above %llu: they aren't siblings that both have a Placement", (unsigned long long)id.v, (unsigned long long)below.v);
    return false;
}

void children(World& w, Id parent, const std::function<void(Id)>& f) {
    for (const Entry& e : in_order(w, parent)) f(e.id);
}

// Under each parent holding unkeyed children, they spread in id order below the first keyed sibling.
void key_unkeyed(World& w, Index& index, const MayChange& may_change) {
    std::set<uint64_t> parents;
    w.query<const Placement>().each([&](Id id, const Placement& p) {
        if (key_of(p) != 0) return;
        if (std::optional<std::pair<Id, Entry>> at = index.find(id)) parents.insert(at->first.v);
    });
    for (uint64_t v : parents) {
        Id parent(v);
        const std::set<Entry>* kids = index.children(parent);
        if (!kids) continue;
        std::vector<Id> unkeyed;
        Key ceiling = 0;
        for (const Entry& e : *kids) {
            if (e.key == 0) {
                if (may_change(w, e.id)) unkeyed.push_back(e.id);
            } else if (!ceiling) {
                ceiling = e.key;
            }
        }
        std::vector<Key> keys;
        if (unkeyed.empty() || !spread(0, ceiling ? ceiling : kMaxKey, unkeyed.size(), keys)) continue;
        for (size_t i = 0; i < unkeyed.size(); ++i) write_key(w, &index, unkeyed[i], keys[i]);
    }
}

} // namespace dv::order
