// scene_probe: exercises Element + DaVinciElement against the shapes the
// design doc's scenarios actually require -- tree ops, a pure group having
// no drawable, a leaf owning one, the renderedBy swap staying in place on
// the same Element/DaVinciElement (scenario 5), and the Behavior seam.

#include "davinci_element.h"
#include "element.h"

#include <cstdio>
#include <memory>

using namespace davinci::scene;

namespace {

bool check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    return ok;
}

class CountingBehavior : public Behavior {
public:
    int ticks = 0;
    void tick(Element&, double) override { ++ticks; }
};

} // namespace

int main() {
    bool allOk = true;

    Element group(1);                     // a pure container: no drawable
    Element leaf(2);
    leaf.setDrawable(std::make_unique<DaVinciElement>(/*mesh=*/10, /*shader=*/20, /*texture=*/30));

    group.addChild(&leaf);
    allOk &= check(leaf.parent() == &group, "addChild sets the child's parent");
    allOk &= check(group.children().size() == 1 && group.children()[0] == &leaf,
                   "addChild records the child on the parent");
    allOk &= check(group.drawable() == nullptr, "a pure group owns no DaVinciElement");
    allOk &= check(leaf.drawable() != nullptr, "a leaf with setDrawable owns one");

    // Scenario 5: native -> hooked is a free swap -- same Element, same
    // DaVinciElement, only renderedBy and the texture handle change.
    DaVinciElement* drawableBefore = leaf.drawable();
    leaf.setRenderedBy(RenderMethod::RenderToEncode);
    leaf.drawable()->setTexture(100);
    allOk &= check(leaf.renderedBy() == RenderMethod::RenderToEncode, "starts render-to-encode");

    leaf.setRenderedBy(RenderMethod::VulkanHook);
    leaf.drawable()->setTexture(200); // a hook frame now feeds the same slot
    allOk &= check(leaf.drawable() == drawableBefore,
                   "renderedBy swap keeps the same DaVinciElement instance");
    allOk &= check(leaf.renderedBy() == RenderMethod::VulkanHook, "renderedBy actually changed");
    allOk &= check(leaf.drawable()->texture() == 200, "the texture slot was rewritten in place");

    group.removeChild(&leaf);
    allOk &= check(leaf.parent() == nullptr, "removeChild clears the child's parent");
    allOk &= check(group.children().empty(), "removeChild drops it from the parent's list");

    auto owned = std::make_unique<CountingBehavior>();
    CountingBehavior* behaviorPtr = owned.get();
    leaf.setBehavior(std::move(owned));
    leaf.behavior()->tick(leaf, 1.0 / 60.0);
    allOk &= check(leaf.behavior() != nullptr, "an Element can carry a Behavior");
    allOk &= check(behaviorPtr->ticks == 1, "tick() ran and mutated its own private state");

    if (allOk) {
        std::printf("PASS: Element/DaVinciElement skeleton holds up\n");
        return 0;
    }
    std::printf("FAIL: see above\n");
    return 1;
}
