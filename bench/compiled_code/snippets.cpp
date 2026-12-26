#include "snippets.hpp"

namespace snippets {

namespace {

std::string numbered(std::string text, int n) {
    for (size_t at; (at = text.find('@')) != std::string::npos;) text.replace(at, 1, std::to_string(n));
    return text;
}

constexpr const char* kSystem = R"(#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include <vector>

struct Drift {
    float x = 0, y = 0;
    int32_t steps = 0;
};

dv::board_process::system("drift", [](dv::World& w) {
    std::vector<dv::Id> still;
    w.query<const dv::Placement>().without<Drift>().each([&](dv::Id id, const dv::Placement&) { still.push_back(id); });
    for (dv::Id id : still) w.set(id, Drift{1, 2, 0});
    w.query<dv::Placement, Drift>().each([](dv::Id, dv::Placement& p, Drift& d) {
        p.pos.x += d.x;
        p.pos.y += d.y;
        ++d.steps;
    });
});
)";

constexpr const char* kDefinitions = R"(#include <map>
#include <string>

int twice(int x) { return 2 * x; }

template <class T> T larger(T a, T b) { return a < b ? b : a; }

inline int inline_total = 5;
inline std::map<std::string, int> inline_map{{"made", 1}};

static int file_count = 100;
static std::string file_text = "first";

int count_up() {
    static int n = 0;
    return ++n;
}

inline int inline_count_up() {
    static int n = 1000;
    return ++n;
}

struct Shape {
    virtual ~Shape() = default;
    virtual int sides() const { return 0; }
};

struct Square : Shape {
    int sides() const override { return 4; }
};

int sides_of(const Shape& s) { return s.sides(); }

extern "C" int64_t dv_touch() {
    ++file_count;
    ++inline_total;
    ++inline_map["made"];
    file_text += "!";
    inline_count_up();
    return count_up();
}
)";

constexpr const char* kUses = R"(struct Hexagon : Shape {
    int sides() const override { return 6; }
};

extern "C" int64_t dv_function() { return twice(21); }
extern "C" int64_t dv_template() { return int64_t(larger(2.5, 7.5) * 10) + larger<long>(3, 4); }
extern "C" int64_t dv_virtual() { return sides_of(Hexagon{}) * 100 + sides_of(Square{}) * 10 + sides_of(Shape{}); }
extern "C" int64_t dv_dynamic_cast() {
    Square square;
    const Shape& s = square;
    return dynamic_cast<const Square*>(&s) && !dynamic_cast<const Hexagon*>(&s);
}
extern "C" int64_t dv_function_static() { return count_up(); }
extern "C" int64_t dv_inline_static() { return inline_count_up(); }
extern "C" int64_t dv_inline_variable() { return ++inline_total; }
extern "C" int64_t dv_inline_map() { return ++inline_map["made"]; }
)";

constexpr const char* kUsesStatics = R"(extern "C" int64_t dv_file_static() { return ++file_count; }
extern "C" int64_t dv_file_static_object() { return int64_t(file_text.size()); }
)";

constexpr const char* kRedefines = R"(struct Drift {
    double x, y, z;
};

int twice(int x) { return 3 * x; }

extern "C" int64_t dv_new_function() { return twice(21); }
extern "C" int64_t dv_new_size() { return int64_t(sizeof(Drift)); }
)";

constexpr const char* kThrows = R"(#include <stdexcept>
#include <string>

struct Trouble : std::runtime_error {
    using std::runtime_error::runtime_error;
    int code = 7;
};

void fail_with(const std::string& why) { throw Trouble(why); }

extern "C" int64_t dv_throws() {
    fail_with("thrown in a snippet");
    return 0;
}
)";

constexpr const char* kCatches = R"(extern "C" int64_t dv_catches() {
    std::string unwound;
    struct Leaves {
        std::string& s;
        ~Leaves() { s += "left"; }
    };
    try {
        Leaves leaves{unwound};
        fail_with("caught in another");
    } catch (const Trouble& t) {
        return unwound == "left" && std::string(t.what()) == "caught in another" ? t.code : -1;
    }
    return 0;
}

dv::board_process::system("throws", [](dv::World&) { fail_with("thrown in a system"); });
)";

constexpr const char* kLayout = R"(#include "agent/api.hpp"
#include "davinci/framework.hpp"

struct Wheel {
    int8_t turns;
    double size;
};

struct Body {
    char tag;
    double mass;
    bool on;
    int16_t small;
    int64_t big;
    float v[3];
    Wheel spare;
    Wheel wheels[2];
    dv::Id who;
    dv::Vec3 at;
};

struct Marked {};

dv::board_process::system("body", [](dv::World& w) {
    std::vector<dv::Id> bare;
    w.query<const dv::Placement>().without<Body>().each([&](dv::Id id, const dv::Placement&) { bare.push_back(id); });
    for (dv::Id id : bare) {
        w.set(id, Body{'q', 2.5, true, -3, int64_t(1) << 40, {1, 2, 3}, {8, 9.5}, {{4, 5.5}, {6, 7.5}}, dv::Id(77), {10, 11, 12}});
        w.set(id, Marked{});
    }
});
)";

constexpr const char* kSmall = R"(#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct Drift@ { float x = 0, y = 0; int32_t steps = 0; };
float speed@(float t) { return t * 1.7f + EARLIER; }
dv::board_process::system("drift-@", [](dv::World& w) {
    w.query<dv::Placement, Drift@>().each([](dv::Id, dv::Placement& p, Drift@& d) {
        p.pos.x += speed@(d.x);
        ++d.steps;
    });
});
)";

constexpr const char* kLarge = R"(#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include <algorithm>
#include <cmath>
#include <functional>
#include <numeric>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// Boids: every one steers by its neighbours, found on a grid.
struct Boid@ {
    float vx = 0, vy = 0;
    float ax = 0, ay = 0;
    int32_t flock = 0;
    uint32_t neighbours = 0;
};

struct Flock@ {
    float separation = 1.5f;
    float alignment = 1.0f;
    float cohesion = 0.8f;
    float radius = 40;
    float top_speed = 120;
    int32_t members = 0;
};

struct Leader@ {};

namespace boids@ {

struct Vec {
    float x = 0, y = 0;
    Vec operator+(Vec o) const { return {x + o.x, y + o.y}; }
    Vec operator-(Vec o) const { return {x - o.x, y - o.y}; }
    Vec operator*(float k) const { return {x * k, y * k}; }
    float length() const { return std::sqrt(x * x + y * y); }
};

inline Vec limited(Vec v, float most) {
    float n = v.length();
    return n > most && n > 0 ? v * (most / n) : v;
}

struct Seen {
    dv::Id id;
    Vec at, velocity;
    int32_t flock = 0;
};

// Cells as wide as the biggest radius, so a boid looks at nine.
class Grid {
public:
    explicit Grid(float cell) : cell_(std::max(cell, 1.0f)) {}

    void add(const Seen& s) {
        cells_[key(cell_of(s.at.x), cell_of(s.at.y))].push_back(int32_t(all_.size()));
        all_.push_back(s);
    }

    template <class F> void near(Vec at, F&& f) const {
        int64_t cx = cell_of(at.x), cy = cell_of(at.y);
        for (int64_t y = cy - 1; y <= cy + 1; ++y)
            for (int64_t x = cx - 1; x <= cx + 1; ++x) {
                auto it = cells_.find(key(x, y));
                if (it == cells_.end()) continue;
                for (int32_t i : it->second) f(all_[size_t(i)]);
            }
    }

    size_t size() const { return all_.size(); }

private:
    int64_t cell_of(float v) const { return int64_t(std::floor(v / cell_)); }
    static int64_t key(int64_t x, int64_t y) { return (x << 32) ^ (y & 0xffffffff); }

    float cell_;
    std::vector<Seen> all_;
    std::unordered_map<int64_t, std::vector<int32_t>> cells_;
};

struct Steering {
    Vec apart, along, towards;
    uint32_t seen = 0;

    void see(const Vec& at, const Seen& other, float radius) {
        Vec away = at - other.at;
        float distance = away.length();
        if (distance >= radius || distance <= 0) return;
        apart = apart + away * (1 / (distance * distance));
        along = along + other.velocity;
        towards = towards + other.at;
        ++seen;
    }

    Vec pull(const Vec& at, const Vec& velocity, const Flock@& f) const {
        if (!seen) return {};
        float share = 1 / float(seen);
        Vec align = along * share - velocity;
        Vec cohere = towards * share - at;
        return apart * (f.separation * 100) + align * f.alignment + cohere * f.cohesion;
    }
};

std::vector<Flock@> flocks(dv::World& w) {
    std::vector<Flock@> all;
    w.query<const Flock@>().each([&](dv::Id, const Flock@& f) { all.push_back(f); });
    if (all.empty()) all.push_back({});
    return all;
}

const Flock@& flock_of(const std::vector<Flock@>& all, int32_t i) {
    return all[size_t(std::clamp<int32_t>(i, 0, int32_t(all.size()) - 1))];
}

float widest(const std::vector<Flock@>& all) {
    return std::accumulate(all.begin(), all.end(), 0.0f, [](float most, const Flock@& f) { return std::max(most, f.radius); });
}

std::optional<Vec> middle(const std::vector<Seen>& seen) {
    if (seen.empty()) return std::nullopt;
    Vec sum;
    for (const Seen& s : seen) sum = sum + s.at;
    return sum * (1 / float(seen.size()));
}

std::function<float(float)> eased(float from, float to) {
    return [from, to](float t) {
        float s = t * t * (3 - 2 * t);
        return from + (to - from) * s;
    };
}

} // namespace boids@

// Steering: reads every boid's place and velocity, writes its acceleration.
dv::board_process::system("boids-steer-@", [](dv::World& w) {
    using namespace boids@;
    std::vector<Flock@> all = flocks(w);
    Grid grid(widest(all));
    w.query<const dv::Placement, const Boid@>().each([&](dv::Id id, const dv::Placement& p, const Boid@& b) {
        grid.add({id, {float(p.pos.x), float(p.pos.y)}, {b.vx, b.vy}, b.flock});
    });
    w.query<const dv::Placement, Boid@>().each([&](dv::Id id, const dv::Placement& p, Boid@& b) {
        const Flock@& f = flock_of(all, b.flock);
        Vec at{float(p.pos.x), float(p.pos.y)};
        Steering steering;
        grid.near(at, [&](const Seen& other) {
            if (other.id != id && other.flock == b.flock) steering.see(at, other, f.radius);
        });
        Vec a = steering.pull(at, {b.vx, b.vy}, f);
        b.ax = a.x;
        b.ay = a.y;
        b.neighbours = steering.seen;
    });
});

// Moving: velocity from acceleration, place from velocity, the boid turned the way it flies.
dv::board_process::system("boids-move-@", [](dv::World& w) {
    using namespace boids@;
    constexpr float kStep = 1.0f / 120;
    std::vector<Flock@> all = flocks(w);
    w.query<dv::Placement, Boid@>().each([&](dv::Id, dv::Placement& p, Boid@& b) {
        const Flock@& f = flock_of(all, b.flock);
        Vec v = limited({b.vx + b.ax * kStep, b.vy + b.ay * kStep}, f.top_speed);
        b.vx = v.x;
        b.vy = v.y;
        p.pos.x += v.x * kStep;
        p.pos.y += v.y * kStep;
        float half = std::atan2(v.y, v.x) / 2;
        p.rot = {0, 0, std::sin(half), std::cos(half)};
    });
});

// Leading: the leader is the boid nearest its flock's middle, a little bigger than the rest.
dv::board_process::system("boids-lead-@", [](dv::World& w) {
    using namespace boids@;
    std::vector<Seen> seen;
    w.query<const dv::Placement, const Boid@>().each([&](dv::Id id, const dv::Placement& p, const Boid@& b) {
        seen.push_back({id, {float(p.pos.x), float(p.pos.y)}, {b.vx, b.vy}, b.flock});
    });
    std::optional<Vec> centre = middle(seen);
    if (!centre) return;
    std::sort(seen.begin(), seen.end(), [&](const Seen& a, const Seen& b) { return (a.at - *centre).length() < (b.at - *centre).length(); });
    auto size = eased(1.4f, 1.0f);
    for (size_t i = 0; i < seen.size(); ++i) {
        float s = size(std::min(1.0f, float(i) / 10));
        w.write<dv::Placement>(seen[i].id)->scale = {s, s, 1};
        if (i == 0) w.set(seen[i].id, Leader@{});
        else if (w.has<Leader@>(seen[i].id)) w.remove<Leader@>(seen[i].id);
    }
});

// Counting: every flock knows how many fly with it.
dv::board_process::system("boids-count-@", [](dv::World& w) {
    std::unordered_map<int32_t, int32_t> members;
    w.query<const Boid@>().each([&](dv::Id, const Boid@& b) { ++members[b.flock]; });
    w.query<Flock@>().each([&, flock = 0](dv::Id, Flock@& f) mutable { f.members = members[flock++]; });
});
)";

} // namespace

std::vector<std::string> proofs() { return {kSystem, kDefinitions, kUses, kRedefines, kThrows, kCatches, kLayout, kUsesStatics}; }

std::vector<Extra> extras() {
    return {
        {"thread_local", "#include <cstdint>\nthread_local int per_thread = 3;\nextern \"C\" int64_t dv_thread_local() { return ++per_thread; }\n", "dv_thread_local", 4},
        {"std::async", "#include <cstdint>\n#include <future>\nextern \"C\" int64_t dv_async() { return std::async(std::launch::async, [] { return 5; }).get(); }\n", "dv_async", 5},
        {"std::format", "#include <cstdint>\n#include <format>\nextern \"C\" int64_t dv_format() { return int64_t(std::format(\"{:.3f} {}\", 1.0 / 3, \"x\").size()); }\n",
         "dv_format", 7},
        {"std::regex", "#include <cstdint>\n#include <regex>\nextern \"C\" int64_t dv_regex() { return std::regex_match(\"aaa\", std::regex(\"a+\")); }\n", "dv_regex", 1},
    };
}

std::string deep(int n) {
    // What each holds while it throws differs, and so do the inline functions its code brings.
    static constexpr const char* kHeld[] = {"std::map<int, std::string> held{{@, std::string(40, 'a')}}", "std::unordered_map<std::string, double> held{{\"held\", @}}",
                                            "std::vector<std::string> held(@ + 1, std::string(50, 'b'))",
                                            "std::optional<std::vector<double>> held(std::vector<double>(@ + 1))"};
    std::string before = n == 0 ? "throw std::length_error(\"\")" : numbered("deep@(from)", n - 1);
    std::string caught = n == 0 ? "std::length_error" : numbered("Deep@", n - 1);
    std::string text = R"(#include <cstring>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

struct Deep@ : std::runtime_error { using std::runtime_error::runtime_error; };

void deep@(int64_t from) {
    HELD;
    try { BEFORE; }
    catch (const CAUGHT& e) { throw Deep@(std::string(e.what()) + "."); }
}

extern "C" int64_t dv_deep@() {
    try { deep@(0); }
    catch (const std::exception& e) { return int64_t(std::strlen(e.what())); }
    return -1;
}
)";
    text.replace(text.find("HELD"), 4, kHeld[n % 4]);
    text.replace(text.find("BEFORE"), 6, before);
    text.replace(text.find("CAUGHT"), 6, caught);
    return numbered(text, n);
}

std::string after_renewal() {
    return "extern \"C\" int64_t dv_after_renewal() { return count_up() * 1000 + twice(1) * 100 + sides_of(Hexagon{}) * 10 + int64_t(speed7(0)); }\n";
}

std::string leaves_a_file() {
    return "#include <cstdio>\n#include <string>\n#include <unistd.h>\n"
           "void leave(const char* what) { std::fclose(std::fopen((std::string(\"/tmp/dv-ran-\") + what + std::to_string(getpid())).c_str(), \"w\")); }\n"
           "static int initializer = (leave(\"initializer-\"), 1);\nleave(\"statement-\");\n";
}

std::string throws_at_start() { return "#include <stdexcept>\nthrow std::runtime_error(\"thrown at start\");\n"; }

std::string missing() { return "int never_defined();\nextern \"C\" int dv_missing() { return never_defined(); }\n"; }

std::string defines_again() { return "extern \"C\" int dv_again() { return 1; }\n"; }

std::string damaging() { return "#include <set>\nint broken = no_such_name;\n"; }

std::string small(int n) {
    std::string text = numbered(kSmall, n);
    std::string earlier = n % 10 == 0 ? "0" : "speed" + std::to_string(n - 1) + "(t) * 0.5f";
    return text.replace(text.find("EARLIER"), 7, earlier);
}

std::string large(int n) { return numbered(kLarge, n); }

// Large ones keep the chain of small ones whole, so each small one still finds the function before it.
std::string board(int n) { return n % 10 == 9 ? large(n) : small(n); }

std::string loops() {
    return "#include \"compiled_code/loop.hpp\"\nstruct InSnippet;\nextern \"C\" void dv_snippet_glide(dv::World& w) { bench::glide<InSnippet>(w); }\n"
           "extern \"C\" void dv_snippet_touch(dv::World& w) { bench::touch<InSnippet>(w); }\n";
}

} // namespace snippets
