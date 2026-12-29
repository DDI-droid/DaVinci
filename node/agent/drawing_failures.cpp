#include "agent/drawing_failures.hpp"

#include <algorithm>

#include "davinci/payloads.hpp"
#include "davinci/render/shader.hpp"

namespace dv::code_process {

namespace {

// Whose newest snippet brought a shader the description names; 0, which every agent hears, when none did.
uint16_t author_of(World& w, Hash128 description, const SessionState& session) {
    const auto* bytes = w.payloads().fetch(description, w.step_number());
    const std::vector<Hash128> shaders = bytes ? render::named_payloads(*bytes) : std::vector<Hash128>();
    const auto brought = [&](const compiler::Shader& s) {
        return std::find(shaders.begin(), shaders.end(), content_hash(s.payloads.back().data(), s.payloads.back().size())) != shaders.end();
    };
    for (auto snippet = session.snippets.rbegin(); snippet != session.snippets.rend(); ++snippet) {
        compiler::Code code;
        if (compiler::decode(snippet->code, code) && std::any_of(code.shaders.begin(), code.shaders.end(), brought)) return snippet->agent;
    }
    return 0;
}

} // namespace

void DrawingFailures::tell_new(World& w, Host& host) {
    w.query<const RenderFailure>().each([&](Id id, const RenderFailure& failure) {
        if (!failure.description) {
            // No description says whose code it is.
            if (without_picture_.emplace(id.v, failure.why).second) host.tell(0, "entity " + std::to_string(id.v) + " gets no picture: " + failure.why);
            return;
        }
        const RenderDescription* drawn_by = w.get<RenderDescription>(id);
        if (!drawn_by || failure.description != drawn_by->description.lo || told_.count(failure.description)) return;
        // Its author shows once the description has been read from the board's files.
        if (!w.payloads().fetch(drawn_by->description, w.step_number()) && w.payloads().being_read(drawn_by->description)) return;
        told_.insert(failure.description);
        host.tell(author_of(w, drawn_by->description, host.session()),
                  "entity " + std::to_string(id.v) + " can't be drawn by its description on a machine, so it shows its plain look there: " + failure.why);
    });
}

} // namespace dv::code_process
