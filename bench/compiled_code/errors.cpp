// What happens after a snippet that fails: what the next one can count on, and what each way to get there costs.
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <thread>

#include "board.hpp"
#include "other_threads.hpp"
#include "snippets.hpp"

namespace {

using namespace code;
using Codes = std::vector<CompiledCode>;

// A snippet that fails, and what the one after it can still count on.
struct Need {
    const char* what;
    std::string failing;
    // What the error has to say.
    const char* said;
    std::string later;
    // What the later snippet's dv_after returns; none when it has to be refused.
    std::optional<int64_t> value;
};

std::string after(const std::string& body, const std::string& includes = "") {
    return "#include <cstdint>\n" + includes + "extern \"C\" int64_t dv_after() {\n" + body + "\n}\n";
}

// Uses what earlier snippets of the proofs defined.
std::string uses_earlier() { return after("    return twice(1) * 100 + sides_of(Hexagon{}) * 10 + count_up();"); }
constexpr int64_t kEarlier = 361;

std::vector<Need> needs() {
    const std::string broken = "int broken = no_such_name;\n";
    const std::string matches = "    return std::regex_match(\"aaa\", std::regex(\"a+\"));";
    return {
        {"earlier names, after a name that doesn't exist", "#include <set>\n" + broken, "no_such_name", uses_earlier(), kEarlier},
        {"earlier names, after a brace too many", "int shut() { return 1; }\n}\nint outside = 2;\n", "extraneous closing brace", uses_earlier(), kEarlier},
        {"earlier names, after a header that doesn't exist", "#include <no_such_header.h>\nint fine = 1;\n", "file not found", uses_earlier(), kEarlier},
        {"earlier names, after std::sort over a list",
         "#include <algorithm>\n#include <list>\nvoid in_order(std::list<int>& l) { std::sort(l.begin(), l.end()); }\n", "invalid operands", uses_earlier(), kEarlier},
        {"earlier names, after a function defined nowhere", snippets::missing(), "never_defined", uses_earlier(), kEarlier},
        {"earlier names, after a function that exists already", "#include <cstdint>\nextern \"C\" int64_t dv_function() { return 0; }\n", "dv_function",
         uses_earlier(), kEarlier},
        {"the failed snippet's macro is gone", "#define CELL 10\n" + broken, "no_such_name", after("#ifdef CELL\n    return 1;\n#else\n    return 0;\n#endif"), 0},
        {"a template the failed snippet was the first to use", "#include <cstdint>\nextern \"C\" int64_t dv_first() { return larger<short>(1, 2); }\n" + broken,
         "no_such_name", after("    return larger<short>(3, 4);"), 4},
        {"a header the failed snippet was the first to include", "#include <regex>\n" + broken, "no_such_name", after(matches, "#include <regex>\n"), 1},
        {"code that leans on the failed snippet's header is refused", "#include <regex>\n" + broken, "no_such_name", after(matches), std::nullopt},
    };
}

// Clang 18 never comes back from these.
std::vector<Need> endless() {
    return {
        {"earlier names, after a brace too few", "int unclosed() {\n    if (true) {\n        return 1;\n}\n", "error", uses_earlier(), kEarlier},
        {"earlier names, after a parenthesis too few", "int broken( {\n", "error", uses_earlier(), kEarlier},
    };
}

// The compiler itself fails on these, or takes hours.
std::vector<Need> beyond_it() {
    const std::string paths = "template <int Depth, long Path> struct Paths {\n"
                              "    static constexpr long value = Paths<Depth - 1, Path * 2>::value + Paths<Depth - 1, Path * 2 + 1>::value;\n};\n"
                              "template <long Path> struct Paths<0, Path> {\n    static constexpr long value = 1;\n};\nlong all_paths = Paths<40, 0>::value;\n";
    return {
        {"earlier names, after a million million templates", paths, "didn't finish within", uses_earlier(), kEarlier},
        {"earlier names, after code that crashes Clang", "#pragma clang __debug crash\nint fine = 1;\n", "the compiler crashed", uses_earlier(), kEarlier},
        {"earlier names, after a fatal error in LLVM", "#pragma clang __debug llvm_fatal_error\nint fine = 1;\n", "the compiler crashed", uses_earlier(), kEarlier},
    };
}

// The first line that says what is wrong, without the files it was included from.
std::string first_line(const std::string& s) {
    size_t error = s.find("error:"), from = error == std::string::npos ? 0 : s.rfind('\n', error) + 1;
    return s.substr(from, s.find('\n', from) - from).substr(0, 200);
}

// The library a session makes of a snippet when none before it failed; `skipped` numbers were used by others.
const Bytes& made_without_errors(const std::string& source, uint32_t skipped, const Codes& board) {
    static std::map<std::pair<std::string, uint32_t>, Bytes> made;
    auto [it, fresh] = made.try_emplace({source, skipped});
    if (fresh) {
        Compiler compiler("nothing");
        compiler.take(board);
        compiler.skip(skipped);
        it->second = compiler.compile(source).library;
    }
    return it->second;
}

struct Next {
    // What went wrong; nothing when the later snippet did what it should.
    std::string wrong;
    // Its code is byte for byte what a session that saw no error makes.
    bool same = false;
};

Next after_failing(const std::string& way, const std::vector<std::string>& failing, const Need& n, const Codes& board) try {
    Compiler compiler(way, {"--deadline", "5000"});
    compiler.child().give_up_after(20);
    compiler.take(board);
    for (const std::string& source : failing) {
        uint64_t sent = now_ns();
        CompiledCode c = compiler.compile(source);
        std::printf("          %.0f ms: %s\n", double(now_ns() - sent) / 1e6, first_line(c.diagnostics).c_str());
        if (c.ok) return {"the failing snippet compiled"};
        if (c.diagnostics.find(n.said) == std::string::npos) return {"the error only says: " + first_line(c.diagnostics)};
    }
    CompiledCode later = compiler.compile(n.later);
    if (!n.value) return {later.ok ? "it compiles" : "", !later.ok};
    if (!later.ok) return {first_line(later.diagnostics)};
    Next next{"", later.library == made_without_errors(n.later, uint32_t(failing.size()), board)};
    Board b(1);
    CodeProcess p(Way::Library, b);
    std::string error = p.load(board).error;
    if (error.empty()) error = p.load(later).error;
    CodeProcess::Called called = p.call("dv_after");
    if (!error.empty() || !called.threw.empty()) next.wrong = error + called.threw;
    else if (called.value != *n.value) next.wrong = "it returns " + std::to_string(called.value) + ", not " + std::to_string(*n.value);
    return next;
} catch (const std::runtime_error& e) {
    return {e.what()};
}

void prove_next(const std::string& way, const std::vector<Need>& all, bool needed, const Codes& board) {
    size_t same = 0;
    for (const Need& n : all) {
        Next next = after_failing(way, {n.failing}, n, board);
        same += next.same;
        check(next.wrong.empty(), n.what + (next.wrong.empty() ? "" : ": " + next.wrong), needed);
    }
    check(same == all.size(), "the code is byte for byte that of a session without the error, " + std::to_string(same) + " of " + std::to_string(all.size()),
          way == "child");
}

void prove_errors(const std::string& way, bool needed, const Codes& board) {
    std::printf("\n%s: what the snippet after an error can count on\n", way.c_str());
    prove_next(way, needs(), needed, board);
    std::vector<std::string> five;
    for (const Need& n : needs())
        if (five.size() < 5) five.push_back(n.failing);
    Next next = after_failing(way, five, {"", "", "", uses_earlier(), kEarlier}, board);
    check(next.wrong.empty(), "earlier names, after five errors in a row" + (next.wrong.empty() ? "" : ": " + next.wrong), needed);
}

// Hides an earlier function, defines one others will want to define, and then doesn't start.
std::string fails_to_start(bool crashes) {
    return "#include <cstdint>\n#include <stdexcept>\n#define CELL 10\nint twice(int x) { return 1000 * x; }\nextern \"C\" int64_t dv_late() { return 1; }\n" +
           std::string(crashes ? "__builtin_trap();\n" : "throw std::runtime_error(\"thrown at start\");\n");
}

void prove_starts(const std::string& way, const Codes& board) {
    for (bool crashes : {false, true}) {
        std::printf("\n%s: a snippet that compiles and %s as it starts\n", way.c_str(), crashes ? "crashes" : "throws");
        Board b(1);
        auto p = std::make_unique<CodeProcess>(Way::Library, b);
        p->load(board);
        Compiler compiler(way);
        compiler.take(board);
        CompiledCode bad = compiler.compile(fails_to_start(crashes));
        check(bad.ok, "it compiles " + first_line(bad.diagnostics));
        std::string said;
        try {
            said = p->load(bad).error;
        } catch (const std::runtime_error& e) {
            said = e.what();
            p.reset();
            p = std::make_unique<CodeProcess>(Way::Library, b);
            p->load(board);
        }
        check(said.find(crashes ? "died" : "thrown at start") != std::string::npos, "it doesn't start: " + said);
        compiler.started(false);

        auto runs = [&](const char* what, const std::string& source, const char* function, int64_t want) {
            CompiledCode c = compiler.compile(source);
            std::string error = c.ok ? p->load(c).error : c.diagnostics;
            compiler.started(error.empty());
            CodeProcess::Called called;
            if (error.empty()) called = p->call(function);
            check(error.empty() && called.value == want,
                  std::string(what) + " (" + function + " = " + std::to_string(called.value) + ", wanted " + std::to_string(want) + ") " + first_line(error));
        };
        runs("the next one gets the earlier function, no macro, and may define the same name",
             "#include <cstdint>\nextern \"C\" int64_t dv_late() {\n#ifdef CELL\n    return 0;\n#endif\n    return twice(1) * 10 + sides_of(Square{});\n}\n", "dv_late", 34);
        runs("the one after that calls the new function, not the failed one's",
             "#include <cstdint>\nextern \"C\" int64_t dv_late();\nextern \"C\" int64_t dv_later() { return dv_late() + 1; }\n", "dv_later", 35);
    }
}

// Compiles good snippets with an error before each.
struct Made {
    std::vector<Bytes> libraries;
    std::vector<double> ms;
    uint32_t least_threads = UINT32_MAX, most_threads = 0;
    OtherThreads::Seen seen;
};
Made make_beside(const std::vector<std::string>& more, const Codes& board) {
    constexpr int kSnippets = 30;
    Compiler compiler("child", more);
    compiler.take(board);
    Made m;
    for (int i = 0; i < kSnippets; ++i) {
        const CompiledCode bad = compiler.compile(snippets::damaging());
        if (bad.ok) fail("the failing snippet compiled");
        uint64_t from = now_ns();
        CompiledCode c = compiler.compile(snippets::small(i));
        m.ms.push_back(double(now_ns() - from) / 1e6);
        if (!c.ok) fail(c.diagnostics);
        compiler.started(true);
        m.libraries.push_back(c.library);
        m.least_threads = std::min({m.least_threads, bad.threads, c.threads});
        m.most_threads = std::max({m.most_threads, bad.threads, c.threads});
    }
    if (!more.empty()) {
        Frame f = compiler.child().ask(kOthers);
        m.seen = Reader(f.body).get<OtherThreads::Seen>();
    }
    return m;
}

void prove_beside_threads(const Codes& board) {
    std::printf("\nchild: forking a process whose other threads wait in system calls or read a reply\n");
    constexpr double kSoon = 100;
    Made alone = make_beside({}, board), beside = make_beside({"--others"}, board), kept = make_beside({"--others", "--keep-files"}, board);
    check(alone.most_threads == 1, "without them the process has one thread at each of 60 forks, so LLVM starts none");
    check(beside.least_threads >= 19, "with them it has " + std::to_string(beside.least_threads) + " to " + std::to_string(beside.most_threads));
    check(beside.libraries == alone.libraries, "30 snippets give the same bytes either way");
    check(beside.seen.lines > 0 && beside.seen.wrong == 0, "the other threads read " + std::to_string(beside.seen.lines) + " lines, none lost or mixed up");
    char closes[200];
    std::snprintf(closes, sizeof(closes), "the other end of a closed connection knows within %.1f ms, over %llu; %.1f ms if the child keeps its files open",
                  beside.seen.slowest_close_ms, static_cast<unsigned long long>(beside.seen.closed), kept.seen.slowest_close_ms);
    check(beside.seen.closed > 0 && beside.seen.slowest_close_ms < kSoon && kept.seen.slowest_close_ms > kSoon, closes);
    std::printf("RESULT beside_threads alone_ms=%s beside_ms=%s\n", text(alone.ms).c_str(), text(beside.ms).c_str());
}

Codes compile_board(const std::vector<std::string>& sources) {
    Compiler compiler("child");
    Codes codes;
    for (const std::string& s : sources) codes.push_back(compiler.must_compile(s));
    return codes;
}

int prove() {
    const Codes board = compile_board(snippets::proofs());
    prove_errors("child", true, board);
    prove_next("child", endless(), true, board);
    prove_next("child", beyond_it(), true, board);
    prove_starts("child", board);
    prove_beside_threads(board);
    for (const char* way : {"parse_first", "spare", "renew"}) prove_errors(way, true, board);
    prove_starts("spare", board);
    std::printf("\nspare: what Clang never comes back from\n");
    prove_next("spare", endless(), false, board);
    for (const char* way : {"nothing", "undo", "mend"}) prove_errors(way, false, board);
    return g_failed;
}

// One way's processes, with the board loaded, and what was measured.
struct Served {
    std::string way;
    std::unique_ptr<Compiler> compiler;
    std::unique_ptr<CodeProcess> process;
    std::map<std::string, std::vector<double>> numbers = {};

    void add(const std::string& what, double value) { numbers[what].push_back(value); }
    void add(const std::string& what, uint64_t from, uint64_t to) { add(what, double(to - from) / 1e6); }
    pid_t pid() const { return compiler->child().pid(); }
    double at_rest() const { return mb(memory_of(std::to_string(pid())).resident); }
    void print(const std::string& where) {
        for (const auto& [what, all] : numbers) std::printf("RESULT %s way=%s rounds=%zu %s=%s\n", where.c_str(), way.c_str(), all.size(), what.c_str(), text(all, 2).c_str());
        std::fflush(stdout);
        numbers.clear();
    }
};

// The most a process and its children hold at once: all of its pages, and those only the children have.
class Peak {
public:
    explicit Peak(pid_t pid)
        : thread_([this, pid] {
              while (!done_) {
                  most_ = std::max(most_, held(pid));
                  std::this_thread::sleep_for(std::chrono::milliseconds(3));
              }
          }) {}
    double stop() {
        done_ = true;
        thread_.join();
        return mb(most_);
    }

private:
    static uint64_t held(pid_t pid) {
        const std::string process = std::to_string(pid);
        uint64_t all = memory_of(process).resident;
        std::ifstream children("/proc/" + process + "/task/" + process + "/children");
        for (std::string child; children >> child;) all += memory_of(child).own;
        return all;
    }

    std::atomic<bool> done_{false};
    uint64_t most_ = 0;
    std::thread thread_;
};

// Every way gets the same snippets under the same numbers, so their code can be compared.
struct SameCode {
    std::map<uint32_t, Bytes> first;
    std::map<std::string, std::pair<int, int>> same_of;
    void add(const std::string& way, const CompiledCode& c) {
        const Bytes& other = first.try_emplace(c.number, c.library).first->second;
        same_of[way].first += other == c.library;
        ++same_of[way].second;
    }
} g_code;

// A good snippet from source to its first run; when that was, and when the next one could be compiled.
struct Ran {
    uint64_t sent = 0, began = 0, ready = 0;
    Stamps stamps;
};
Ran run_good(Served& s, const std::string& source) {
    Ran r;
    r.sent = now_ns();
    CompiledCode c = s.compiler->compile(source);
    if (!c.ok) fail(s.way + ": " + c.diagnostics);
    CodeProcess::Loaded l = s.process->load(c);
    if (!l.error.empty()) fail(s.way + ": " + l.error);
    s.process->run(l.systems.front().behavior, &r.began);
    s.compiler->started(true);
    r.ready = now_ns();
    r.stamps = c.stamps;
    g_code.add(s.way, c);
    return r;
}

// A slip an agent makes: a field that isn't there.
std::string with_typo(std::string source) {
    const std::string field = "++d.steps";
    return source.replace(source.find(field), field.size(), "++d.stepz");
}

// The answer about a snippet that fails.
void run_bad(Served& s, const std::string& source) {
    CompiledCode c = s.compiler->compile(source);
    if (c.ok || c.diagnostics.find("stepz") == std::string::npos) fail(s.way + ": the failing snippet's error is: " + c.diagnostics);
}

constexpr int kRounds = 9;
// Each small snippet uses the one before.
constexpr int kFirstSmall = 1000, kFirstLarge = 2000;
int g_small, g_large;

// Every way's processes with exactly this board.
std::vector<Served> start(Board& b, const Codes& codes) {
    std::vector<Served> all;
    for (const char* way : {"renew", "parse_first", "child", "spare"})
        all.push_back({way, std::make_unique<Compiler>(way), std::make_unique<CodeProcess>(Way::Library, b)});
    std::vector<std::thread> loading;
    for (Served& s : all)
        loading.emplace_back([&s, &codes] {
            s.compiler->take(codes);
            s.compiler->wait_until_idle();
            if (std::string error = s.process->load(codes).error; !error.empty()) fail(error);
        });
    for (std::thread& t : loading) t.join();
    g_small = kFirstSmall;
    g_large = kFirstLarge;
    g_code.first.clear();
    return all;
}

void measure_good(std::vector<Served>& all, const std::string& where, const char* size) {
    constexpr int kWarm = 2;
    for (int i = 0; i < kWarm + kRounds; ++i) {
        const std::string source = *size == 's' ? snippets::small(g_small++) : snippets::large(g_large++);
        for (Served& s : all) {
            Ran r = run_good(s, source);
            s.compiler->wait_until_idle();
            uint64_t idle = now_ns();
            if (i < kWarm) continue;
            s.add("1_before_parsing", r.stamps.received, r.stamps.began);
            s.add("2_parse", r.stamps.began, r.stamps.parsed);
            s.add("3_optimize", r.stamps.parsed, r.stamps.optimized);
            s.add("4_machine_code_to_library", r.stamps.optimized, r.stamps.linked);
            s.add("5_library_to_first_run", r.stamps.linked, r.began);
            s.add("6_source_to_first_run", r.sent, r.began);
            s.add("7_source_to_ready_for_next", r.sent, r.ready);
            s.add("8_source_to_idle", r.sent, idle);
        }
    }
    for (Served& s : all) s.print("good_" + std::string(size) + " " + where);
}

void measure_errors(std::vector<Served>& all, const std::string& where, int errors) {
    for (int i = 0; i < kRounds; ++i) {
        const std::string source = snippets::small(g_small++), typo = with_typo(source);
        for (Served& s : all) {
            // Every error would cost it the same again.
            if (errors > 1 && s.way == "renew") {
                s.compiler->skip(uint32_t(errors));
                run_good(s, source);
                continue;
            }
            uint64_t sent = now_ns();
            run_bad(s, typo);
            uint64_t told = now_ns();
            for (int e = 1; e < errors; ++e) run_bad(s, typo);
            Ran r = run_good(s, source);
            s.compiler->wait_until_idle();
            s.add("1_source_to_error", sent, told);
            s.add("2_error_to_next_first_run", told, r.began);
            s.add("3_error_to_idle", told, now_ns());
        }
    }
    for (Served& s : all) s.print("errors_" + std::to_string(errors) + " " + where);
}

void measure_memory(std::vector<Served>& all, const std::string& where) {
    for (int i = 0; i < kRounds; ++i) {
        const std::string big = snippets::large(g_large++), small = snippets::small(g_small++);
        for (Served& s : all) {
            s.add("1_at_rest_mb", s.at_rest());
            Peak good(s.pid());
            run_good(s, big);
            s.compiler->wait_until_idle();
            s.add("2_peak_of_a_large_snippet_mb", good.stop());
            Peak error(s.pid());
            run_bad(s, with_typo(small));
            run_good(s, small);
            s.compiler->wait_until_idle();
            s.add("3_peak_of_an_error_and_a_small_snippet_mb", error.stop());
        }
    }
    for (Served& s : all) s.print("memory " + where);
}

// What a fork costs when the process also holds a gigabyte that has nothing to do with compiling.
void measure_fork_beside_memory(Served& s, const std::string& where) {
    constexpr uint64_t kGigabyte = uint64_t(1) << 30;
    auto rounds = [&](const std::string& with) {
        for (int i = 0; i < kRounds; ++i) {
            Ran r = run_good(s, snippets::small(g_small++));
            s.add("1_before_parsing", r.stamps.received, r.stamps.began);
            s.add("2_source_to_first_run", r.sent, r.began);
        }
        s.print("fork_beside " + with + " " + where);
    };
    rounds("nothing");
    s.compiler->fill(kGigabyte, false);
    rounds("1_gb_kept_from_the_child");
    s.compiler->fill(kGigabyte, true);
    rounds("1_gb");
}

void measure_board(const Codes& codes, bool beside_memory) {
    using All = std::vector<Served>;
    const std::string where = "snippets=" + std::to_string(codes.size());
    Board b(3);
    std::vector<std::function<void(All&)>> phases = {
        [&](All& all) { measure_good(all, where, "small"); }, [&](All& all) { measure_good(all, where, "large"); },
        [&](All& all) { measure_errors(all, where, 1); },     [&](All& all) { measure_errors(all, where, 5); },
        [&](All& all) { measure_memory(all, where); },
    };
    if (beside_memory) phases.push_back([&](All& all) { measure_fork_beside_memory(all[2], where); });
    for (const auto& phase : phases) {
        All all = start(b, codes);
        phase(all);
    }
}

int measure(const std::vector<int>& sizes) {
    std::vector<std::string> sources;
    for (int i = 0; i < sizes.back(); ++i) sources.push_back(snippets::board(i));
    const Codes codes = compile_board(sources);
    for (int n : sizes) measure_board({codes.begin(), codes.begin() + n}, n == 100);
    for (const auto& [way, same] : g_code.same_of) std::printf("RESULT same_code way=%s %d of %d\n", way.c_str(), same.first, same.second);
    return 0;
}

} // namespace

int main(int argc, char** argv) try {
    std::vector<std::string> args(argv + 1, argv + argc);
    int result = 1;
    if (args.size() == 1 && args[0] == "prove") {
        result = prove();
    } else if (args.size() >= 2 && args[0] == "measure") {
        std::vector<int> sizes;
        for (size_t i = 1; i < args.size(); ++i) sizes.push_back(std::stoi(args[i]));
        result = measure(sizes);
    } else {
        fail("usage: errors prove | measure SNIPPETS...");
    }
    std::printf(result ? "\n%d checks failed\n" : "\ndone\n", result);
    return result != 0;
} catch (const std::exception& e) {
    std::fflush(stdout);
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
