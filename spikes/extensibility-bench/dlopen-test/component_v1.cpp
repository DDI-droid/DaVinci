#include "element.h"
extern "C" void apply(Element* e) {
    e->x += 1.0f;
    e->tagCount += 1;
}
