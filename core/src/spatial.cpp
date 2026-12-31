#include "davinci/spatial.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace dv {

namespace {

constexpr uint64_t kEmptyKey = 0;
constexpr uint64_t kRemovedKey = ~uint64_t(0);
constexpr size_t kFirstMapSize = 64;

float down(double v) {
    float f = float(v);
    return double(f) > v ? std::nextafter(f, -INFINITY) : f;
}

float up(double v) {
    float f = float(v);
    return double(f) < v ? std::nextafter(f, INFINITY) : f;
}

size_t mix(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    return size_t(x);
}

Box2 widened(const Box2& b, double margins) {
    double m = SpatialIndex::kMoveMargin * margins * std::max(b.max.x - b.min.x, b.max.y - b.min.y);
    return {{b.min.x - m, b.min.y - m}, {b.max.x + m, b.max.y + m}};
}

} // namespace

SpatialIndex::Fbox SpatialIndex::outward(const Box2& b) { return {{down(b.min.x), down(b.min.y)}, {up(b.max.x), up(b.max.y)}}; }

SpatialIndex::Fbox SpatialIndex::join(const Fbox& a, const Fbox& b) {
    return {{std::min(a.lo[0], b.lo[0]), std::min(a.lo[1], b.lo[1])}, {std::max(a.hi[0], b.hi[0]), std::max(a.hi[1], b.hi[1])}};
}

Box2 SpatialIndex::bounds() const {
    if (root_ < 0) return {};
    const Fbox& box = nodes_[size_t(root_)].box;
    return {{box.lo[0], box.lo[1]}, {box.hi[0], box.hi[1]}};
}

void SpatialIndex::clear() {
    nodes_.clear();
    root_ = free_ = -1;
    count_ = 0;
    keys_.clear();
    vals_.clear();
    used_ = 0;
}

int32_t SpatialIndex::alloc() {
    if (free_ >= 0) {
        int32_t n = free_;
        free_ = int32_t(nodes_[size_t(n)].link);
        nodes_[size_t(n)] = Node{};
        return n;
    }
    nodes_.push_back(Node{});
    return int32_t(nodes_.size() - 1);
}

void SpatialIndex::release(int32_t n) {
    nodes_[size_t(n)].meta = 0;
    nodes_[size_t(n)].link = uint64_t(uint32_t(free_));
    free_ = n;
}

void SpatialIndex::replace_kid(int32_t parent, int32_t from, int32_t to) {
    if (parent < 0) {
        root_ = to;
        return;
    }
    if (kid(parent, 0) == from) set_kids(parent, to, kid(parent, 1));
    else set_kids(parent, kid(parent, 0), to);
}

void SpatialIndex::place(Handle h, const Box2& box, bool ahead_of_rebuild) {
    int32_t at = find(h.id);
    if (box.empty()) {
        if (at >= 0) remove(h.id);
        return;
    }
    if (at >= 0) {
        Node& n = nodes_[size_t(at)];
        Fbox exact = outward(box);
        if (holds(n.box, exact) && holds(outward(widened(box, kShrinkMargins)), n.box)) return;
        remove_leaf(at);
        n.box = outward(widened(box, 1));
        if (!ahead_of_rebuild) insert_leaf(at, false);
        return;
    }
    int32_t leaf = alloc();
    Node& n = nodes_[size_t(leaf)];
    n.box = outward(box);
    n.meta = kLeaf;
    n.link = h.id.v;
    if (!ahead_of_rebuild) insert_leaf(leaf, true);
    map_set(h.id, leaf);
    ++count_;
}

void SpatialIndex::remove(Id id) {
    int32_t at = find(id);
    if (at < 0) return;
    remove_leaf(at);
    release(at);
    map_erase(id);
    --count_;
}

// Box2D's insertion: descend toward the cheaper child by perimeter until making a sibling here costs least.
void SpatialIndex::insert_leaf(int32_t leaf, bool rotates) {
    if (root_ < 0) {
        root_ = leaf;
        nodes_[size_t(leaf)].parent = -1;
        return;
    }
    const Fbox box = nodes_[size_t(leaf)].box;
    int32_t at = root_;
    while (!is_leaf(at)) {
        float area = perimeter(nodes_[size_t(at)].box);
        float combined = perimeter(join(nodes_[size_t(at)].box, box));
        float here = 2 * combined;
        float inherited = 2 * (combined - area);
        float cost[2];
        for (int k = 0; k < 2; ++k) {
            int32_t c = kid(at, k);
            float grown = perimeter(join(box, nodes_[size_t(c)].box));
            cost[k] = (is_leaf(c) ? grown : grown - perimeter(nodes_[size_t(c)].box)) + inherited;
        }
        if (here < cost[0] && here < cost[1]) break;
        at = cost[0] < cost[1] ? kid(at, 0) : kid(at, 1);
    }
    int32_t sibling = at;
    int32_t old_parent = nodes_[size_t(sibling)].parent;
    int32_t parent = alloc();
    nodes_[size_t(parent)].parent = old_parent;
    set_kids(parent, sibling, leaf);
    replace_kid(old_parent, sibling, parent);
    nodes_[size_t(sibling)].parent = parent;
    nodes_[size_t(leaf)].parent = parent;
    refit_up(parent, rotates);
}

void SpatialIndex::remove_leaf(int32_t leaf) {
    if (leaf == root_) {
        root_ = -1;
        return;
    }
    int32_t parent = std::exchange(nodes_[size_t(leaf)].parent, -1);
    // It is in no tree before the rebuild.
    if (parent < 0) return;
    int32_t grand = nodes_[size_t(parent)].parent;
    int32_t sibling = kid(parent, 0) == leaf ? kid(parent, 1) : kid(parent, 0);
    replace_kid(grand, parent, sibling);
    nodes_[size_t(sibling)].parent = grand;
    release(parent);
    if (grand >= 0) refit_up(grand, false);
}

// Balances and refits from here up until a node stays as it was; what is new also rotates them, as in Box2D 3, and a move doesn't, which keeps it cheap.
void SpatialIndex::refit_up(int32_t from, bool rotates) {
    for (int32_t at = from; at >= 0; at = nodes_[size_t(at)].parent) {
        const Fbox box = nodes_[size_t(at)].box;
        const int32_t height = node_height(at);
        at = balance(at);
        if (rotates) rotate(at);
        int32_t a = kid(at, 0), b = kid(at, 1);
        set_height(at, 1 + std::max(node_height(a), node_height(b)));
        nodes_[size_t(at)].box = join(nodes_[size_t(a)].box, nodes_[size_t(b)].box);
        if (node_height(at) == height && holds(box, nodes_[size_t(at)].box) && holds(nodes_[size_t(at)].box, box)) return;
    }
}

// Box2D's AVL rotation: lifts the taller grandchild pair when one side is too many levels deeper.
int32_t SpatialIndex::balance(int32_t ia) {
    if (is_leaf(ia)) return ia;
    int32_t ib = kid(ia, 0), ic = kid(ia, 1);
    int32_t diff = node_height(ic) - node_height(ib);
    if (std::abs(diff) > kUneven) {
        bool lift_c = diff > 0;
        int32_t up = lift_c ? ic : ib, stay = lift_c ? ib : ic;
        int32_t f = kid(up, 0), g = kid(up, 1);
        int32_t parent = nodes_[size_t(ia)].parent;
        nodes_[size_t(up)].parent = parent;
        replace_kid(parent, ia, up);
        nodes_[size_t(ia)].parent = up;
        int32_t taller = node_height(f) > node_height(g) ? f : g;
        int32_t shorter = taller == f ? g : f;
        set_kids(up, ia, taller);
        if (lift_c) set_kids(ia, stay, shorter);
        else set_kids(ia, shorter, stay);
        nodes_[size_t(shorter)].parent = ia;
        nodes_[size_t(ia)].box = join(nodes_[size_t(stay)].box, nodes_[size_t(shorter)].box);
        set_height(ia, 1 + std::max(node_height(stay), node_height(shorter)));
        nodes_[size_t(up)].box = join(nodes_[size_t(ia)].box, nodes_[size_t(taller)].box);
        set_height(up, 1 + std::max(node_height(ia), node_height(taller)));
        return up;
    }
    return ia;
}

// Box2D 3's rotation: one child changes places with a grandchild under the other where that makes the other's box smaller.
void SpatialIndex::rotate(int32_t a) {
    float most = 0;
    int32_t rises = -1, sinks = -1, stays = -1, under = -1;
    for (int k = 0; k < 2; ++k) {
        const int32_t inner = kid(a, k), other = kid(a, 1 - k);
        if (is_leaf(inner)) continue;
        for (int g = 0; g < 2; ++g) {
            const int32_t up = kid(inner, g), rest = kid(inner, 1 - g);
            const int below = 1 + std::max(node_height(other), node_height(rest));
            if (std::abs(node_height(other) - node_height(rest)) > kUneven || std::abs(node_height(up) - below) > kUneven) continue;
            const float saved = perimeter(nodes_[size_t(inner)].box) - perimeter(join(nodes_[size_t(other)].box, nodes_[size_t(rest)].box));
            if (saved > most) most = saved, rises = up, sinks = other, stays = rest, under = inner;
        }
    }
    if (under < 0) return;
    set_kids(under, sinks, stays);
    set_height(under, 1 + std::max(node_height(sinks), node_height(stays)));
    nodes_[size_t(under)].box = join(nodes_[size_t(sinks)].box, nodes_[size_t(stays)].box);
    nodes_[size_t(sinks)].parent = under;
    set_kids(a, rises, under);
    nodes_[size_t(rises)].parent = a;
}

void SpatialIndex::rebuild() {
    std::vector<int32_t> leaves;
    for (size_t i = 0; i < nodes_.size(); ++i)
        if (nodes_[i].meta & kLeaf) leaves.push_back(int32_t(i));
        else if (nodes_[i].meta) release(int32_t(i));
    if (leaves.empty()) {
        root_ = -1;
        return;
    }
    root_ = build(leaves, 0, leaves.size());
    nodes_[size_t(root_)].parent = -1;
}

// Splits at the median of box centres along the longer side, top down.
int32_t SpatialIndex::build(std::vector<int32_t>& leaves, size_t from, size_t to) {
    if (to - from == 1) return leaves[from];
    Fbox span = nodes_[size_t(leaves[from])].box;
    for (size_t i = from + 1; i < to; ++i) span = join(span, nodes_[size_t(leaves[i])].box);
    int axis = span.hi[0] - span.lo[0] >= span.hi[1] - span.lo[1] ? 0 : 1;
    size_t mid = from + (to - from) / 2;
    std::nth_element(leaves.begin() + std::ptrdiff_t(from), leaves.begin() + std::ptrdiff_t(mid), leaves.begin() + std::ptrdiff_t(to),
                     [&](int32_t a, int32_t b) {
                         const Fbox &x = nodes_[size_t(a)].box, &y = nodes_[size_t(b)].box;
                         return x.lo[axis] + x.hi[axis] < y.lo[axis] + y.hi[axis];
                     });
    int32_t a = build(leaves, from, mid), b = build(leaves, mid, to);
    int32_t n = alloc();
    set_kids(n, a, b);
    set_height(n, 1 + std::max(node_height(a), node_height(b)));
    nodes_[size_t(n)].box = join(nodes_[size_t(a)].box, nodes_[size_t(b)].box);
    nodes_[size_t(a)].parent = n;
    nodes_[size_t(b)].parent = n;
    return n;
}

bool SpatialIndex::valid() const {
    size_t leaves = 0;
    if (root_ >= 0 && (nodes_[size_t(root_)].parent != -1 || check(root_, -1, leaves) < 0)) return false;
    return leaves == count_;
}

// The node's height, or -1 where a box, a parent link, a height or the id map is wrong.
int32_t SpatialIndex::check(int32_t n, int32_t parent, size_t& leaves) const {
    const Node& node = nodes_[size_t(n)];
    if (node.parent != parent) return -1;
    if (node.meta & kLeaf) {
        ++leaves;
        return find(Id(node.link)) == n ? 0 : -1;
    }
    int32_t a = kid(n, 0), b = kid(n, 1);
    if (!holds(node.box, nodes_[size_t(a)].box) || !holds(node.box, nodes_[size_t(b)].box)) return -1;
    int32_t ha = check(a, n, leaves), hb = check(b, n, leaves);
    if (ha < 0 || hb < 0 || node_height(n) != 1 + std::max(ha, hb)) return -1;
    return node_height(n);
}

int32_t SpatialIndex::find(Id id) const {
    if (keys_.empty() || !id) return -1;
    size_t mask = keys_.size() - 1;
    for (size_t i = mix(id.v) & mask;; i = (i + 1) & mask) {
        if (keys_[i] == id.v) return vals_[i];
        if (keys_[i] == kEmptyKey) return -1;
    }
}

void SpatialIndex::map_set(Id id, int32_t leaf) {
    if ((used_ + 1) * 2 > keys_.size()) map_grow();
    size_t mask = keys_.size() - 1;
    size_t i = mix(id.v) & mask;
    while (keys_[i] != kEmptyKey && keys_[i] != kRemovedKey) i = (i + 1) & mask;
    if (keys_[i] == kEmptyKey) ++used_;
    keys_[i] = id.v;
    vals_[i] = leaf;
}

void SpatialIndex::map_erase(Id id) {
    size_t mask = keys_.size() - 1;
    for (size_t i = mix(id.v) & mask;; i = (i + 1) & mask) {
        if (keys_[i] == kEmptyKey) return;
        if (keys_[i] == id.v) {
            keys_[i] = kRemovedKey;
            return;
        }
    }
}

// Rehashes the live keys into a table twice their count, at least.
void SpatialIndex::map_grow() {
    std::vector<uint64_t> keys;
    std::vector<int32_t> vals;
    keys.swap(keys_);
    vals.swap(vals_);
    size_t size = kFirstMapSize;
    while (size < (count_ + 1) * 4) size *= 2;
    keys_.assign(size, kEmptyKey);
    vals_.assign(size, -1);
    used_ = 0;
    for (size_t i = 0; i < keys.size(); ++i)
        if (keys[i] != kEmptyKey && keys[i] != kRemovedKey) map_set(Id(keys[i]), vals[i]);
}

} // namespace dv
