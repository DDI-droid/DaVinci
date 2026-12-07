struct Element { float x = 0.f, y = 0.f; int tagCount = 0; };
extern "C" void apply(Element* e) {
    e->x += 1.0f;
    e->tagCount += 1;
}
int main() { Element e; apply(&e); return e.tagCount == 1 ? 0 : 1; }
