#include "element.h"

#include <algorithm>

namespace davinci::scene {

Element::Element(ElementId id) : id_(id) {}

void Element::addChild(Element* child) {
    child->parent_ = this;
    children_.push_back(child);
}

void Element::removeChild(Element* child) {
    auto it = std::find(children_.begin(), children_.end(), child);
    if (it != children_.end()) {
        (*it)->parent_ = nullptr;
        children_.erase(it);
    }
}

void Element::setDrawable(std::unique_ptr<DaVinciElement> drawable) {
    drawable_ = std::move(drawable);
}

} // namespace davinci::scene
