#pragma once
#include <cmath>
#include <type_traits>
#include <vector>

#include "davinci/store.hpp"

namespace dv {

// An axis-aligned box on the board; empty while min > max.
struct Box2 {
    Vec2d min{INFINITY, INFINITY};
    Vec2d max{-INFINITY, -INFINITY};
    bool empty() const { return !(min.x <= max.x && min.y <= max.y); }
    bool overlaps(const Box2& o) const { return min.x <= o.max.x && o.min.x <= max.x && min.y <= o.max.y && o.min.y <= max.y; }
    static Box2 around(Vec2d p, double r) { return {{p.x - r, p.y - r}, {p.x + r, p.y + r}}; }
};

// Element boxes on the board as a dynamic AABB tree (Box2D, Godot); float boxes rounded outward give candidates only.
class SpatialIndex {
public:
    // A moved element's box is kept this share of its size wider, so small moves do not reinsert it.
    static constexpr double kMoveMargin = 0.25;
    // A kept box this many margins wider than needed is shrunk, e.g. after an element stops growing.
    static constexpr double kShrinkMargins = 4;

    // Adds the entity or moves it to box; an empty box removes it. Ahead of a rebuild it goes into no tree, so that queries find it after that.
    void place(Handle h, const Box2& box, bool ahead_of_rebuild = false);
    void remove(Id id);
    size_t size() const { return count_; }
    Box2 bounds() const;
    void clear();
    // f(Handle) for every entity whose kept box overlaps box; returns how many of the tree's boxes it looked at.
    template <class F> size_t query(const Box2& box, F&& f) const;
    // Rebuilds the whole tree by median splits, after many elements arrived at once.
    void rebuild();
    int height() const { return root_ < 0 ? 0 : int(nodes_[size_t(root_)].meta & kHeightMask); }
    // Every parent's box holds its children's, heights are right, and every element is found by its id.
    bool valid() const;

private:
    // How many levels two halves of the tree may differ by: fewer make their boxes overlap, no limit makes a pile of boxes a list.
    static constexpr int kUneven = 4;
    // A tree of 2^32 boxes would be about 80 deep if every part kept to it; 32 is the deepest seen with a million. A query keeps at most one more entry than the depth.
    static constexpr int kMaxStack = 96;
    static constexpr uint32_t kLeaf = 1u << 31;
    static constexpr uint32_t kHeightMask = kLeaf - 1;
    struct Fbox {
        float lo[2], hi[2];
    };
    // A leaf's link is its entity's id; an inner node's holds both children, and its meta its height.
    struct Node {
        Fbox box;
        int32_t parent = -1;
        uint32_t meta = 0;
        uint64_t link = 0;
    };
    static Fbox outward(const Box2& b);
    static Fbox join(const Fbox& a, const Fbox& b);
    static float perimeter(const Fbox& b) { return 2 * ((b.hi[0] - b.lo[0]) + (b.hi[1] - b.lo[1])); }
    static bool holds(const Fbox& a, const Fbox& b) {
        return a.lo[0] <= b.lo[0] && a.lo[1] <= b.lo[1] && a.hi[0] >= b.hi[0] && a.hi[1] >= b.hi[1];
    }
    static bool touches(const Fbox& a, const Fbox& b) {
        return a.lo[0] <= b.hi[0] && b.lo[0] <= a.hi[0] && a.lo[1] <= b.hi[1] && b.lo[1] <= a.hi[1];
    }
    bool is_leaf(int32_t n) const { return nodes_[size_t(n)].meta & kLeaf; }
    int32_t kid(int32_t n, int k) const { return int32_t(uint32_t(nodes_[size_t(n)].link >> (32 * k))); }
    void set_kids(int32_t n, int32_t a, int32_t b) { nodes_[size_t(n)].link = uint64_t(uint32_t(a)) | (uint64_t(uint32_t(b)) << 32); }
    int32_t node_height(int32_t n) const { return is_leaf(n) ? 0 : int32_t(nodes_[size_t(n)].meta & kHeightMask); }
    void set_height(int32_t n, int32_t h) { nodes_[size_t(n)].meta = uint32_t(h); }
    void replace_kid(int32_t parent, int32_t from, int32_t to);
    int32_t alloc();
    void release(int32_t n);
    void insert_leaf(int32_t leaf, bool rotates);
    void remove_leaf(int32_t leaf);
    void refit_up(int32_t from, bool rotates);
    int32_t balance(int32_t a);
    void rotate(int32_t a);
    int32_t build(std::vector<int32_t>& leaves, size_t from, size_t to);
    int32_t check(int32_t n, int32_t parent, size_t& leaves) const;

    // Id to leaf: open addressing, at most half full counting removed keys.
    int32_t find(Id id) const;
    void map_set(Id id, int32_t leaf);
    void map_erase(Id id);
    void map_grow();

    std::vector<Node> nodes_;
    int32_t root_ = -1, free_ = -1;
    size_t count_ = 0;
    std::vector<uint64_t> keys_;
    std::vector<int32_t> vals_;
    size_t used_ = 0;
};

template <class F> size_t SpatialIndex::query(const Box2& box, F&& f) const {
    if (root_ < 0 || box.empty()) return 0;
    size_t looked_at = 0;
    const Fbox q = outward(box);
    int32_t stack[kMaxStack];
    int depth = 0;
    stack[depth++] = root_;
    while (depth) {
        int32_t n = stack[--depth];
        const Node& node = nodes_[size_t(n)];
        ++looked_at;
        if (!touches(node.box, q)) continue;
        if (node.meta & kLeaf) {
            const Handle h{Id(node.link)};
            if constexpr (std::is_same_v<std::invoke_result_t<F&, Handle>, bool>) {
                if (!f(h)) break;
            } else f(h);
            continue;
        }
        DV_CHECK(depth + 2 <= kMaxStack, "spatial index deeper than its query stack");
        stack[depth++] = kid(n, 0);
        stack[depth++] = kid(n, 1);
    }
    return looked_at;
}

} // namespace dv
