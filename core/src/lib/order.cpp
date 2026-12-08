#include "davinci/lib/order.hpp"

#include <vector>

namespace dv::order {

namespace {

constexpr int kKeyBytes = 16;
static_assert(sizeof(Placement::order) == kKeyBytes);

uint64_t mix(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

Key jitter_of(Id id) { return (Key(mix(id.v)) << 64) | Key(mix(id.v ^ 0x5bd1e995ull)); }

Key key_at(const std::vector<Entry>& s, long i) { return i < 0 ? 0 : i >= long(s.size()) ? kMaxKey : s[size_t(i)].key; }

void write_key(World& w, Index& index, Id id, Key k) {
    Placement p = *w.get<Placement>(id);
    set_key(p, k);
    w.set(id, p);
    index.update(w, id);
}

// A key just above lo: a step up when there is room, so keys stay short, else halfway to the top.
std::optional<Key> above(Key lo, Id id) {
    Key jitter = jitter_of(id) & ((Key(1) << kJitterBits) - 1);
    if (kMaxKey - lo > kStep + jitter) return lo + kStep + jitter;
    return between(lo, kMaxKey, id);
}

// Spreads keys evenly over the open interval (lo, hi) for `count` elements; false when it is too narrow.
bool spread(Key lo, Key hi, size_t count, std::vector<Key>& out) {
    Key room = hi - lo;
    if (room <= Key(count)) return false;
    Key step = room / Key(count + 1);
    out.clear();
    for (size_t i = 1; i <= count; ++i) out.push_back(lo + step * Key(i));
    return true;
}

// The nearest position at or above p whose gap holds a key, so the element stays above the one it was put on;
// failing that, the nearest below. Returns the position, or -1.
long nearest_gap(const std::vector<Entry>& s, long p) {
    long n = long(s.size());
    for (long q = p; q <= n; ++q)
        if (key_at(s, q) - key_at(s, q - 1) >= 2) return q;
    for (long q = p - 1; q >= 0; --q)
        if (key_at(s, q) - key_at(s, q - 1) >= 2) return q;
    return -1;
}

} // namespace

Key key_of(const Placement& p) {
    Key k = 0;
    for (int i = 0; i < kKeyBytes; ++i) k = (k << 8) | p.order[i];
    return k;
}

void set_key(Placement& p, Key k) {
    for (int i = kKeyBytes - 1; i >= 0; --i) {
        p.order[i] = uint8_t(k);
        k >>= 8;
    }
}

bool owner_may_change(World& w, Id id) { return w.owns(id); }

// The board's root is the board itself, not an element drawn over others, so it has no place in a layer.
void Index::update(World& w, Id id) {
    const Placement* p = w.alive(id) && !w.has<Root>(id) ? w.get<Placement>(id) : nullptr;
    if (!p) {
        erase(id);
        return;
    }
    std::pair<int32_t, Key> now{p->layer, key_of(*p)};
    auto it = at_.find(id.v);
    if (it != at_.end()) {
        if (it->second == now) return;
        layers_[it->second.first].erase({it->second.second, id});
    }
    layers_[now.first].insert({now.second, id});
    at_[id.v] = now;
    ++version_;
}

void Index::erase(Id id) {
    auto it = at_.find(id.v);
    if (it == at_.end()) return;
    auto layer = layers_.find(it->second.first);
    layer->second.erase({it->second.second, id});
    if (layer->second.empty()) layers_.erase(layer);
    at_.erase(it);
    ++version_;
}

void Index::rebuild(World& w) {
    layers_.clear();
    at_.clear();
    ++version_;
    w.query<const Placement>().each([&](Id id, const Placement&) { update(w, id); });
}

const std::set<Entry>* Index::layer(int32_t layer) const {
    auto it = layers_.find(layer);
    return it == layers_.end() ? nullptr : &it->second;
}

std::optional<std::pair<int32_t, Entry>> Index::find(Id id) const {
    auto it = at_.find(id.v);
    if (it == at_.end()) return std::nullopt;
    return std::make_pair(it->second.first, Entry{it->second.second, id});
}

std::unordered_map<uint64_t, uint32_t> Index::ranks() const {
    std::unordered_map<uint64_t, uint32_t> out;
    out.reserve(at_.size());
    for (const auto& [layer, entries] : layers_) {
        uint32_t rank = 0;
        for (const Entry& e : entries) out[e.id.v] = rank++;
    }
    return out;
}

Key after_last(const Index& index, int32_t layer, Id id) {
    const std::set<Entry>* s = index.layer(layer);
    Key last = s && !s->empty() ? s->rbegin()->key : 0;
    std::optional<Key> k = above(last, id);
    return k ? *k : kMaxKey;
}

std::optional<Key> between(Key lo, Key hi, Id id) {
    if (hi <= lo || hi - lo < 2) return std::nullopt;
    Key quarter = (hi - lo) / 4;
    if (quarter == 0) return lo + 1;
    return lo + quarter + jitter_of(id) % (2 * quarter);
}

bool place_above(World& w, Index& index, Id id, Id below, const MayChange& may_change) {
    const Placement* own = w.get<Placement>(id);
    if (!own || !may_change(w, id)) return false;
    int32_t layer = own->layer;
    std::vector<Entry> s;
    if (const std::set<Entry>* entries = index.layer(layer))
        for (const Entry& e : *entries)
            if (e.id != id) s.push_back(e);
    long p = 0;
    if (below) {
        auto at = std::find_if(s.begin(), s.end(), [&](const Entry& e) { return e.id == below; });
        if (at == s.end()) return false;
        p = long(at - s.begin()) + 1;
    }
    std::optional<Key> direct = p == long(s.size()) ? above(key_at(s, p - 1), id) : between(key_at(s, p - 1), key_at(s, p), id);
    if (direct) {
        write_key(w, index, id, *direct);
        return true;
    }
    // Widen a window (a, b) over neighbours this device may change, alternately below and above, until its bounds
    // leave room for every element inside it plus id.
    long a = p - 1, b = p;
    std::vector<Key> keys;
    for (bool grow_down = true;; grow_down = !grow_down) {
        if (spread(key_at(s, a), key_at(s, b), size_t(b - a), keys)) break;
        bool down = a >= 0 && may_change(w, s[size_t(a)].id);
        bool up = b < long(s.size()) && may_change(w, s[size_t(b)].id);
        if (!down && !up) {
            long q = nearest_gap(s, p);
            if (q < 0) return false;
            std::optional<Key> k = between(key_at(s, q - 1), key_at(s, q), id);
            write_key(w, index, id, *k);
            return true;
        }
        if ((grow_down && down) || !up) --a;
        else ++b;
    }
    size_t i = 0;
    for (long j = a + 1; j < p; ++j) write_key(w, index, s[size_t(j)].id, keys[i++]);
    write_key(w, index, id, keys[i++]);
    for (long j = p; j < b; ++j) write_key(w, index, s[size_t(j)].id, keys[i++]);
    return true;
}

bool to_front(World& w, Index& index, Id id, const MayChange& may_change) {
    const Placement* own = w.get<Placement>(id);
    if (!own) return false;
    const std::set<Entry>* s = index.layer(own->layer);
    Id top;
    if (s)
        for (auto it = s->rbegin(); it != s->rend(); ++it)
            if (it->id != id) {
                top = it->id;
                break;
            }
    return place_above(w, index, id, top, may_change);
}

bool to_back(World& w, Index& index, Id id, const MayChange& may_change) { return place_above(w, index, id, Id{}, may_change); }

} // namespace dv::order
