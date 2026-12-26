#include "compiler/compiler.hpp"

namespace dv::compiler {

class Names {};
class Session {};

Compiler::Compiler(std::unique_ptr<Names> names, std::unique_ptr<Session> session, std::chrono::milliseconds deadline)
    : names_(std::move(names)), session_(std::move(session)), deadline_(deadline) {}
Compiler::~Compiler() = default;

std::unique_ptr<Compiler> Compiler::open(const Settings& settings, std::string*) {
    return std::unique_ptr<Compiler>(new Compiler(nullptr, nullptr, settings.deadline));
}

Compiled Compiler::compile(std::string_view) { return {}; }
std::string Compiler::started(bool) { return "nothing is built yet"; }
std::string Compiler::know(std::span<const Code>) { return "nothing is built yet"; }

} // namespace dv::compiler
