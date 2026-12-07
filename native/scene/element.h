#pragma once
// Element: the hierarchical, board-facing node every board is made of.
// Fixed fields only -- no generic component registry, because Clang-REPL
// is the one extension point and a registry would just duplicate it.

#include <cstdint>
#include <memory>
#include <vector>

#include "davinci_element.h"

namespace davinci::scene {

enum class Lifetime { Persistent, Timed, Continuous };

// Which of the five rendering methods currently fills this Element's
// DaVinciElement texture slot. Mutable at runtime. Native -> hooked is a
// free swap (same Element, same DaVinciElement, new texture source);
// hooked -> native is structurally blocked by what the source actually is,
// not by anything this enum or Element enforces -- that constraint lives
// in whatever system manages the transition, not here.
enum class RenderMethod { RenderToEncode, VulkanHook, PipeWireCapture, OwnDesktopHook, IOSNative };

struct Transform {
    float x = 0, y = 0, z = 0;
    float rotation = 0;
    float scaleX = 1, scaleY = 1;
};

class Element;

// DaVinci's one extensibility mechanism: a Clang-REPL-backed tick function
// plus whatever private state it defines for itself (velocity, mass,
// whatever a given behavior needs -- the core never knows these concepts
// exist). The actual Clang-REPL embedding is a separate, not-yet-built
// piece; this is the seam Element exposes for it.
class Behavior {
public:
    virtual ~Behavior() = default;
    virtual void tick(Element& self, double dtSeconds) = 0;
};

using ElementId = uint64_t;

class Element {
public:
    explicit Element(ElementId id);

    ElementId id() const { return id_; }

    Element* parent() const { return parent_; }
    const std::vector<Element*>& children() const { return children_; }
    void addChild(Element* child);
    void removeChild(Element* child);

    Transform& transform() { return transform_; }
    const Transform& transform() const { return transform_; }

    Lifetime lifetime() const { return lifetime_; }
    void setLifetime(Lifetime lifetime) { lifetime_ = lifetime; }

    RenderMethod renderedBy() const { return renderedBy_; }
    void setRenderedBy(RenderMethod method) { renderedBy_ = method; }

    // Null for a pure group/container Element -- only an Element with
    // actual visual output owns one.
    DaVinciElement* drawable() const { return drawable_.get(); }
    void setDrawable(std::unique_ptr<DaVinciElement> drawable);

    Behavior* behavior() const { return behavior_.get(); }
    void setBehavior(std::unique_ptr<Behavior> behavior) { behavior_ = std::move(behavior); }

private:
    ElementId id_;
    Element* parent_ = nullptr;
    std::vector<Element*> children_;

    Transform transform_;
    Lifetime lifetime_ = Lifetime::Persistent;
    RenderMethod renderedBy_ = RenderMethod::RenderToEncode;

    std::unique_ptr<DaVinciElement> drawable_;
    std::unique_ptr<Behavior> behavior_;
};

} // namespace davinci::scene
