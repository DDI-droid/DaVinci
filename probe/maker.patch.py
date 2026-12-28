# The small snippet also makes an entity of three components: with a set for each, or in one call, as DV_MAKER says.
p = "tests/compiler/snippets.cpp"
s = open(p, encoding="utf-8", newline="").read()
old = 'return replaced(numbered(kSmall, n), "EARLIER", earlier);'
assert s.count(old) == 1
s = s.replace(old, '''std::string text = replaced(numbered(kSmall, n), "EARLIER", earlier);
    const char* maker = std::getenv("DV_MAKER");
    if (!maker) return text;
    const std::string make = maker[0] == 's' ? "const dv::Id e = w.create(); w.set(e, dv::Placement{}); w.set(e, Drift@{}); w.set(e, Made@{});"
                                             : "w.create({}, dv::Placement{}, Drift@{}, Made@{});";
    return text + numbered("struct Made@ { int32_t a = 0; };\\ntest::system(\\"make-@\\", [](dv::World& w) { " + make + " });\\n", n);''')
s = s.replace('#include "snippets.hpp"\n', '#include "snippets.hpp"\n#include <cstdlib>\n', 1)
open(p, "w", encoding="utf-8", newline="").write(s)
