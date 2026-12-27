#include "compiler/compiler.hpp"

#include <utility>

#include "compiler/names.hpp"
#include "compiler/session.hpp"
#include "davinci/bytes.hpp"

namespace dv::compiler {

namespace {

// The child's answer.
std::vector<std::byte> encode(const Compiled& c) {
    Writer w;
    w.u8(c.ok);
    w.str(c.diagnostics);
    const std::vector<std::byte> code = encode(c.code);
    w.raw(code.data(), code.size());
    return std::move(w.buf());
}

bool decode(const std::vector<std::byte>& bytes, Compiled& c) {
    Reader r(bytes);
    c.ok = r.u8() != 0;
    c.diagnostics = r.str();
    const size_t code = r.left();
    return !r.failed() && decode(std::span(r.raw(code), code), c.code);
}

} // namespace

Compiler::Compiler(std::unique_ptr<Names> names, std::unique_ptr<Session> session, std::chrono::milliseconds deadline)
    : names_(std::move(names)), session_(std::move(session)), deadline_(deadline) {}

Compiler::~Compiler() = default;

std::unique_ptr<Compiler> Compiler::open(const Settings& settings, std::string* error) {
    auto names = std::make_unique<Names>();
    for (const std::string& file : settings.exports) {
        *error = names->add_exports(file);
        if (!error->empty()) return nullptr;
    }
    std::unique_ptr<Session> session = Session::open(settings, error);
    if (!session) return nullptr;
    return std::unique_ptr<Compiler>(new Compiler(std::move(names), std::move(session), settings.deadline));
}

Compiled Compiler::compile(std::string_view source, const std::vector<Component>&) {
    const uint32_t number = next_++;
    last_.reset();
    std::string problem;
    const std::vector<std::byte> answer = child_.run(
        deadline_,
        [&](const Child::Answer& tell) {
            session_->at_error_limit([&](const std::string& said) { tell(encode(Compiled{false, said, {}, {}, {}, {}, false})); });
            tell(encode(session_->compile(number, source, *names_)));
        },
        &problem);
    Compiled c;
    if (!decode(answer, c)) return {false, problem, {}, {}, {}, {}, false};
    c.code.id = number;
    if (c.ok) last_ = c.code;
    return c;
}

Again Compiler::again(std::span<const uint32_t>) { return {}; }

std::string Compiler::started(bool ok) {
    const std::optional<Code> last = std::exchange(last_, std::nullopt);
    return ok && last ? know({&*last, 1}) : std::string();
}

std::string Compiler::know(std::span<const Code> earlier) {
    for (const Code& code : earlier) {
        if (std::string problem = session_->take(code.number, code.source); !problem.empty()) return problem;
        names_->add(code.names);
        next_ = code.number + 1;
    }
    return {};
}

} // namespace dv::compiler
