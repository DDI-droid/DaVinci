#include "element.h"
extern "C" void apply(Element* e) {
    e->y += 5.0f;
    e->tagCount += 100;
}
