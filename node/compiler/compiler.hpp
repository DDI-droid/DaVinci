#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "compiler/child.hpp"
#include "compiler/code.hpp"

// The side that compiles agents' C++. It never runs any of it.
namespace dv::compiler {

// The Slang of a shader in agents' code, and where it starts.
struct ShaderSource {
    std::string text, file;
    uint32_t line = 0;
};

enum class TargetProcessor { Native, X64, Arm64 };
inline uint8_t processor_of(TargetProcessor target) { return target == TargetProcessor::Native ? kHostProcessor : uint8_t(target); }

struct Settings {
    TargetProcessor processor = TargetProcessor::Native;
    std::string target_root;
    // Clang's own headers, and DaVinci's.
    std::string resource_dir;
    std::vector<std::string> include_dirs;
    // The program that runs the code and the libraries it uses: agents' code may use what they export.
    std::vector<std::string> exports;
    // A compile that takes longer is given up.
    std::chrono::milliseconds deadline{30'000};
    // The first compile's; code with lower ones may be loaded, also some that this compiler never hears of.
    uint32_t first_number = 1;
    // Compiles a shader; the problem, or empty. It is called in the child that compiles the code.
    std::function<std::string(const ShaderSource&, Shader&)> shader;
};

// What compiling one snippet did.
struct Compiled {
    bool ok = false;
    // Clang's errors and warnings, as Clang prints them.
    std::string diagnostics;
    Code code;
    // Earlier snippets compiled again because it uses them, which start before it; without a library they don't start.
    std::vector<Code> first;
    // The board's components it gives other fields.
    std::vector<TypeDesc> changed;
    std::vector<Unfit> unfit;
    // The compiler can't take in code from before, so nothing compiles any more.
    bool lost = false;
};

struct Again {
    std::vector<Code> codes;
    // Components that got other fields with one that they contain.
    std::vector<TypeDesc> changed;
    std::vector<Unfit> unfit;
};

class Names;
class Session;
struct Outside;

// One Clang-REPL session at -O2, used from one thread. It knows what each snippet uses of earlier ones; later definitions hide earlier ones.
class Compiler {
public:
    // Null with the reason in `error`.
    static std::unique_ptr<Compiler> open(const Settings& settings, std::string* error);
    ~Compiler();

    // Compiles one snippet, for a board with these components. It happens in a forked child, so whatever goes wrong there leaves the session as it was.
    Compiled compile(std::string_view source, const std::vector<Component>& components = {}, bool native_only_allowed = false);
    // Compiles again those of these snippets that use what was changed last or have no library; any other loaded one that uses it loses its own.
    Again again(std::span<const uint32_t> ids);
    // Whether the code compiled last has started: only then can later code use its names. The problem, or empty.
    std::string started(bool ok);
    // Takes in code compiled before, oldest first. The problem, or empty; code with one stays out.
    std::string know(std::span<const Code> earlier);
    // Which the next compile gets.
    uint32_t next_number() const { return next_number_; }
    // Before each compile, of which one call can take many.
    std::function<void()> on_compile = [] {};

private:
    struct Known;
    // By id, which is the order they came in.
    using Codes = std::map<uint32_t, std::shared_ptr<const Known>>;

    Compiler(Settings settings, std::unique_ptr<Names> names, std::unique_ptr<Session> session);

    Compiled make(const Code& snippet);
    Compiled build(Code code);
    Compiled build_here(Code& code, const Outside& outside);
    bool freshen(uint32_t id, bool load);
    bool remake(Code code, bool load);
    void rest_outdated();
    std::vector<Record> take_changes(const Code& code);
    bool move_definitions(uint32_t home, const std::vector<Record>& definitions, Code& from);
    void follow_components(Code& code) const;
    void keep(Code code, bool loads);

    bool unfits(uint32_t id) const;
    bool moved(const Record& definition, uint32_t id) const;
    bool stale(const Code& code) const;
    uint32_t home_of(const std::string& component) const;
    std::set<uint32_t> used_by(const std::vector<Use>& uses) const;
    std::vector<Line> lines_before(uint32_t id) const;
    Outside outside_before(const Code& code) const;
    Outside outside_of(const Code& code) const;
    void add_use(Outside& outside, const std::string& name, uint32_t id) const;
    std::string compile_for_ipads(Code& code) const;
    void add_used(const Code& code, std::vector<const Code*>& all) const;
    uint32_t owner_of(const std::string& name, const std::set<uint32_t>& used) const;

    std::string read_headers(const Code& code);
    std::string take(uint32_t id);
    void take_used();
    void make_room_for(const Code& code, const Outside& outside);
    void renew();

    const Settings settings_;
    std::unique_ptr<Names> names_;
    std::unique_ptr<Session> session_;
    Child child_;
    uint32_t next_number_;
    bool native_only_allowed_ = false;
    // What has started, and the same with what was compiled last.
    Codes known_, next_;
    // Those whose headers can't be read, and why.
    std::map<uint32_t, std::string> absent_;
    // The board's components, with the layouts that the code compiled last gives them.
    std::map<std::string, uint64_t> components_;
    // Since the last snippet came: what was looked at for changes, what was compiled again, which components changed, and what doesn't fit.
    std::set<uint32_t> looked_at_;
    std::vector<Code> made_;
    std::vector<TypeDesc> changed_;
    std::vector<Unfit> unfit_;
    // Which compile of a snippet the session took in last, and the loaded ones whose uses it hasn't taken in yet.
    std::map<uint32_t, uint32_t> taken_;
    std::set<uint32_t> cold_;
};

} // namespace dv::compiler
