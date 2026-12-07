#pragma once
// Modeled on native/scene: what a behavior snippet would include.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace dv {

struct Transform {
    float x = 0, y = 0, z = 0;
    float rotation = 0;
    float scaleX = 1, scaleY = 1;
};

class Element {
public:
    explicit Element(uint64_t id) : id_(id) {}
    virtual ~Element() = default;

    uint64_t id() const { return id_; }
    Transform& transform() { return transform_; }
    virtual int kind() const { return 0; }

    void addTag(int tag) { tags_.push_back(tag); }
    size_t tagCount() const { return tags_.size(); }
    std::vector<Element*>& children() { return children_; }

private:
    uint64_t id_;
    Transform transform_;
    std::vector<int> tags_;
    std::vector<Element*> children_;
};

class Behavior {
public:
    virtual ~Behavior() = default;
    virtual void tick(Element& self, double dt) = 0;
};

// Defined out of line in the host, so snippets must resolve mangled host symbols.
class World {
public:
    Element* create(int kind);
    Element* find(uint64_t id);
    void attach(Element* e, Behavior* b);
    void tickAll(double dt);
    void report(long value);
    size_t behaviorCount() const;

    std::vector<Element*> elements;
    std::unordered_map<Element*, Behavior*> behaviors;
    std::vector<long> reports;
};

World* world();

} // namespace dv
