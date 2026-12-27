// A snippet's variable is made exactly once, with its own body and before its statements, or a template's by its first user; all else only refers to it.
#include <doctest/doctest.h>

#include <stdexcept>

#include "two_processes.hpp"

using namespace test;

namespace {

// What every snippet of a kind of type starts with: `counted` counts what is made, and `change` is called after the first use.
constexpr const char* kNumbers = "namespace { struct Hidden {}; }\nint made = 0;\nint seven() { return 7; }\n"
                                 "int number = seven(), target = 7;\nint* pointer = &target;\n"
                                 "int counted(int n) { ++made; return n; }\nint& counted(int* n) { ++made; return *n; }\n"
                                 "long seen(int n) { return n; }\nvoid change() { number = 100; pointer = &made; }\n";
constexpr const char* kTexts = "#include <string>\nnamespace { struct Hidden {}; }\nint made = 0;\n"
                               "std::string seven() { return \"seven\"; }\nstd::string text = seven();\n"
                               "std::string counted(const char* s) { ++made; return s; }\n"
                               "long seen(const std::string& s) { return s == \"seven\" ? 7 : 0; }\nvoid change() { text = \"changed\"; }\n";

// Its value known as it compiles, made by a call, and read from a variable before it.
struct Type {
    std::string name, before, known, called, read;
};
const std::vector<Type> kTypes = {
    {"int", kNumbers, "7", "counted(7)", "number"},
    {"std::string", kTexts, "\"seven\"", "counted(\"seven\")", "text"},
    {"int&", kNumbers, "target", "counted(&target)", "*pointer"},
    // A reference to a temporary that lives as long as it.
    {"int&&", kNumbers, "7", "counted(7)", "number + 0"},
};
// How it is declared, and what other code calls it. A template's variables have no order, so they leave out the value that is read.
struct Kind {
    std::string declared, named = "$name";
    bool in_order = true;
};
const std::vector<Kind> kKinds = {
    {"$type $name = $value;"},
    {"static $type $name = $value;"},
    {"const $type $name = $value;"},
    {"inline $type $name = $value;"},
    {"namespace { $type $name = $value; }"},
    {"struct In_$name { static inline $type $name = $value; };", "In_$name::$name"},
    {"template <class> static $type $name = $value;", "$name<int>", false},
    {"template <class> struct Of_$name { static inline $type $name = $value; };", "Of_$name<Hidden>::$name", false},
};

// One variable for each place that can be the first to use it.
const std::string kOwnFunction = "own_function", kOwnStatement = "own_statement", kLaterFunction = "later_function", kLaterStatement = "later_statement",
                  kNewCompiler = "new_compiler";
const std::vector<std::string> kPlaces = {kOwnFunction, kOwnStatement, kLaterFunction, kLaterStatement, kNewCompiler};

std::string filled(std::string text, const std::string& place, const std::string& with) {
    for (size_t at; (at = text.find(place)) != std::string::npos;) text.replace(at, place.size(), with);
    return text;
}

// The value and the address of a variable, as a function of its own finds them.
std::string in_function(const std::string& v, const std::string& named) {
    return "extern \"C\" long dv_" + v + "() { return seen(" + named + "); }\nextern \"C\" long dv_at_" + v + "() { return long(&" + named + "); }\n";
}

// The same as a statement found them.
std::string in_statement(const std::string& v, const std::string& named) {
    return "long seen_" + v + " = 0, at_" + v + " = 0;\nextern \"C\" long dv_" + v + "() { return seen_" + v + "; }\n" +
           "extern \"C\" long dv_at_" + v + "() { return at_" + v + "; }\nseen_" + v + " = seen(" + named + ");\nat_" + v + " = long(&" + named + ");\n";
}

void must(const std::string& problem) {
    if (!problem.empty()) throw std::runtime_error(problem);
}

void check_made_once(const Type& type, const Kind& kind, const std::string& value) {
    const auto function = [&](const std::string& v) { return in_function(v, filled(kind.named, "$name", v)); };
    const auto statement = [&](const std::string& v) { return in_statement(v, filled(kind.named, "$name", v)); };
    std::string own = type.before, again;
    for (const std::string& v : kPlaces) {
        own += filled(filled(filled(kind.declared, "$type", type.name), "$value", value), "$name", v) + "\n";
        again += "extern \"C\" long dv_again_" + v + "() { return long(&" + filled(kind.named, "$name", v) + "); }\n";
    }
    TwoProcesses both;
    must(both.add(own + "extern \"C\" long dv_made() { return made; }\n" + function(kOwnFunction) + statement(kOwnStatement) + "change();\n"));
    must(both.add(function(kLaterFunction) + statement(kLaterStatement)));
    both.compiler = open_compiler();
    must(both.compiler->know(both.kept));
    must(both.add(function(kNewCompiler) + again));
    for (const std::string& v : kPlaces) {
        INFO("first used by: " << v);
        CHECK(both.code->call("dv_" + v) == 7);
        CHECK(both.code->call("dv_at_" + v) == both.code->call("dv_again_" + v));
    }
    CHECK(both.code->call("dv_made") == (value == type.called ? long(kPlaces.size()) : 0));
}

constexpr const char* kGame = R"cpp(#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>
struct Board {
    static const int kSize = 8;
    static constexpr int kFullHp = 100;
    static inline int boards = 0;
    std::vector<int> cells = std::vector<int>(kSize * kSize);
    Board() { ++boards; }
};
enum class Team { Red, Blue };
const std::map<Team, std::string> kTeamNames = {{Team::Red, "red"}, {Team::Blue, "blue"}};
constexpr int kPrices[] = {5, 10, 25};
const std::string& red = kTeamNames.at(Team::Red);
static Board board;
static std::map<std::string, int> gold;
namespace {
struct Unit { std::string name; int hp = Board::kFullHp; };
int spawned = 0;
}
template <class T> struct Store { static inline std::vector<T> all; };
struct Behavior { virtual ~Behavior() = default; virtual int tick(int dt) = 0; };
struct Patrol : Behavior { int walked = 0; int tick(int dt) override; };
int Patrol::tick(int dt) { return walked += dt; }
static std::vector<std::unique_ptr<Behavior>> behaviors;
auto [width, height] = std::pair(Board::kSize, Board::kSize / 2);
auto on_board = [](int x) { return std::clamp(x, 0, Board::kSize); };
void spawn(const std::string& name) { Store<Unit>::all.push_back({name}); ++spawned; }
long total() { long sum = 0; for (const auto& [team, amount] : gold) sum += amount; return sum; }
long state() { return total() * 10000 + long(Store<Unit>::all.size()) * 1000 + spawned * 100 + Board::boards * 10 + board.cells[width]; }
extern "C" long dv_state() { return state(); }
extern "C" long dv_tick() { long sum = 0; for (auto& b : behaviors) sum += b->tick(2); return sum; }
gold[red] = kPrices[2];
gold[kTeamNames.at(Team::Blue)] = on_board(50);
spawn("scout");
spawn("guard");
behaviors.push_back(std::make_unique<Patrol>());
board.cells[width] = height;
)cpp";
constexpr const char* kMoreOfIt = R"cpp(struct Chase : Behavior { int tick(int dt) override; };
int Chase::tick(int dt) { return 10 * dt; }
static const int kBonus = int(kTeamNames.size()) + kPrices[0];
extern "C" long dv_later() {
    return total() * 10000 + long(Store<Unit>::all.size()) * 1000 + spawned * 100 + Board::boards * 10 + board.cells[width];
}
gold["green"] = std::max(kBonus, Board::kSize);
spawn("archer");
behaviors.push_back(std::make_unique<Chase>());
behaviors.push_back(std::make_unique<Patrol>());
)cpp";

} // namespace

TEST_CASE("variable: each is made once, whoever is the first to use it") {
    for (const Type& type : kTypes)
        for (const Kind& kind : kKinds)
            for (const std::string& value : {type.known, type.called, type.read}) {
                if (value == type.read && !kind.in_order) continue;
                INFO(kind.declared << " with " << type.name << " and " << value);
                CHECK_NOTHROW(check_made_once(type, kind, value));
            }
}

TEST_CASE("variable: those of one snippet are made in their order") {
    TwoProcesses both;
    REQUIRE(both.add("int seven() { return 7; }\nint first = seven();\nconst int second = first + 1;\nstatic int third = second + 1;\n"
                     "inline int fourth = third + 1;\nextern \"C\" long dv_fourth() { return fourth; }\n") == "");
    CHECK(both.code->call("dv_fourth") == 10);
}

TEST_CASE("variable: a class's constant without a definition has its value, also by reference") {
    TwoProcesses both;
    REQUIRE(both.add("#include <algorithm>\n#include <string>\nstruct Board { static const int kSize = 8, kFirst = 0; };\n"
                     "int capped(int n) { return std::min(n, Board::kSize) * 10 + std::min(n, Board::kFirst); }\n"
                     "extern \"C\" long dv_own() { return capped(20); }\nlong seen = 0;\nextern \"C\" long dv_seen() { return seen; }\n"
                     "seen = std::min(20, Board::kSize);\n") == "");
    CHECK(both.code->call("dv_own") == 80);
    CHECK(both.code->call("dv_seen") == 8);
    REQUIRE(both.add("extern \"C\" long dv_later() { return std::min(20, Board::kSize) * 10 + std::min(5, Board::kFirst); }\n"
                     "extern \"C\" long dv_npos() { return long(std::min(size_t(3), std::string::npos)); }\n") == "");
    CHECK(both.code->call("dv_later") == 80);
    CHECK(both.code->call("dv_npos") == 3);
}

TEST_CASE("variable: a template's variables are made once, also for a type in an unnamed namespace") {
    TwoProcesses both;
    REQUIRE(both.add("#include <vector>\nint made = 0;\nstruct List { std::vector<int> items; List() { ++made; } };\n"
                     "namespace { struct Enemy {}; }\ntemplate <class T> static List pool;\n"
                     "template <class T> struct Registry { static inline List all; };\n"
                     "void spawn(int n) {\n    pool<int>.items.push_back(n);\n    Registry<Enemy>::all.items.push_back(n);\n"
                     "    Registry<int>::all.items.push_back(n);\n}\nextern \"C\" long dv_made() { return made; }\n"
                     "spawn(1);\npool<int>.items.push_back(2);\nRegistry<Enemy>::all.items.push_back(2);\nRegistry<int>::all.items.push_back(2);\n") == "");
    CHECK(both.code->call("dv_made") == 3);
    const auto sizes = [](const std::string& name) {
        return "extern \"C\" long " + name + "() {\n    return long(pool<int>.items.size() * 100 + Registry<Enemy>::all.items.size() * 10 + "
               "Registry<int>::all.items.size());\n}\n";
    };
    REQUIRE(both.add(sizes("dv_later")) == "");
    CHECK(both.code->call("dv_later") == 222);
    both.compiler = open_compiler();
    REQUIRE(both.compiler->know(both.kept) == "");
    REQUIRE(both.add(sizes("dv_new_compiler")) == "");
    CHECK(both.code->call("dv_new_compiler") == 222);
    CHECK(both.code->call("dv_made") == 3);
}

TEST_CASE("variable: a template's variable over a lambda's type is one variable, in its own snippet, a later one and after a new compiler") {
    TwoProcesses both;
    REQUIRE(both.add("template <class T> struct Of { static inline long all = 0; };\nauto first = [] {};\nauto second = [] {};\n"
                     "extern \"C\" long dv_first() { return ++Of<decltype(first)>::all; }\n"
                     "extern \"C\" long dv_second() { return Of<decltype(second)>::all; }\n++Of<decltype(first)>::all;\n") == "");
    CHECK(both.code->call("dv_first") == 2);
    const auto uses = [](const std::string& name) {
        return "extern \"C\" long " + name + "() { return ++Of<decltype(first)>::all * 10 + Of<decltype(second)>::all; }\n";
    };
    REQUIRE(both.add(uses("dv_later")) == "");
    CHECK(both.code->call("dv_later") == 30);
    both.compiler = open_compiler();
    REQUIRE(both.compiler->know(both.kept) == "");
    REQUIRE(both.add(uses("dv_new_compiler")) == "");
    CHECK(both.code->call("dv_new_compiler") == 40);
    CHECK(both.code->call("dv_first") == 5);
    CHECK(both.code->call("dv_second") == 0);
}

TEST_CASE("variable: a thread_local that has to be constructed is refused, with its line and why; a plain one, or one inside a function, isn't") {
    TwoProcesses both;
    for (const std::string& declared : {"thread_local std::string name;", "static thread_local std::vector<int> list{1, 2};", "thread_local int seen = std::rand();",
                                        "struct Seen { static inline thread_local std::string last; };",
                                        "template <class T> struct Of { static inline thread_local std::string last; };\nsize_t used = Of<int>::last.size();"}) {
        CAPTURE(declared);
        const std::string problem = both.add("#include <cstdlib>\n#include <string>\n#include <vector>\n" + declared + "\n");
        CHECK_MESSAGE(problem.find(":4:") != std::string::npos, problem);
        CHECK_MESSAGE(problem.find("thread_local") != std::string::npos, problem);
        CHECK_MESSAGE(problem.find("constructor") != std::string::npos, problem);
    }
    REQUIRE(both.add("#include <string>\nthread_local long counted = 3;\n"
                     "extern \"C\" long dv_counted() {\n    static thread_local std::string text;\n    text += 'x';\n    return ++counted * 10 + long(text.size());\n}\n") == "");
    CHECK(both.code->call("dv_counted") == 41);
    CHECK(both.code->call("dv_counted") == 52);
}

TEST_CASE("variable: a class with a virtual function defined outside it works in statements and later code") {
    TwoProcesses both;
    REQUIRE(both.add("#include <memory>\n#include <vector>\nstruct Behavior { virtual ~Behavior() = default; virtual int tick(int dt) = 0; };\n"
                     "struct Patrol : Behavior { int walked = 0; int tick(int dt) override; };\nint Patrol::tick(int dt) { return walked += dt; }\n"
                     "std::vector<std::unique_ptr<Behavior>> behaviors;\n"
                     "extern \"C\" long dv_tick() {\n    long sum = 0;\n    for (auto& b : behaviors) sum += b->tick(2);\n    return sum;\n}\n"
                     "behaviors.push_back(std::make_unique<Patrol>());\n") == "");
    CHECK(both.code->call("dv_tick") == 2);
    REQUIRE(both.add("behaviors.push_back(std::make_unique<Patrol>());\nextern \"C\" long dv_patrols() {\n    long n = 0;\n"
                     "    for (auto& b : behaviors) n += dynamic_cast<Patrol*>(b.get()) != nullptr;\n    return n;\n}\n") == "");
    CHECK(both.code->call("dv_patrols") == 2);
}

TEST_CASE("variable: ordinary code with many kinds of them, over two snippets and a restart") {
    TwoProcesses both;
    REQUIRE(both.add(kGame) == "");
    CHECK(both.code->call("dv_state") == 332214);
    CHECK(both.code->call("dv_tick") == 2);
    REQUIRE(both.add(kMoreOfIt) == "");
    CHECK(both.code->call("dv_state") == 413314);
    CHECK(both.code->call("dv_later") == 413314);
    CHECK(both.code->call("dv_tick") == 26);

    both.restart_code();
    both.compiler = open_compiler();
    REQUIRE(both.compiler->know(both.kept) == "");
    CHECK(both.code->call("dv_later") == 413314);
    CHECK(both.code->call("dv_tick") == 24);
    REQUIRE(both.add("spawn(\"late\");\nextern \"C\" long dv_last() {\n    return long(Store<Unit>::all.size()) * 1000 + on_board(50) * 100 + "
                     "long(kTeamNames.size()) * 10 + long(red.size());\n}\n") == "");
    CHECK(both.code->call("dv_last") == 4823);
}
