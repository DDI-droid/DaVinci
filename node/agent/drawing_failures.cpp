#include "agent/drawing_failures.hpp"

#include <algorithm>

#include "davinci/framework.hpp"
#include "davinci/lib/tree_sync.hpp"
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
            const std::string why = failure.why;
            const bool all = why.starts_with(kDrawsNothing);
            const auto asker = askers_.find(id.v);
            const uint16_t to = all || asker == askers_.end() ? 0 : asker->second;
            if (without_picture_.emplace(all ? 0 : id.v, to, why).second) host.tell(to, all ? why : "entity " + std::to_string(id.v) + " gets no picture: " + why);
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

void DrawingFailures::note_askers(World& w) {
    const TypeId type = w.type<RenderOn>();
    const auto note = [&](Id id, Author who) {
        if (w.has<RenderOn>(id)) askers_[id.v] = who.agent == sync::kSyncAgent ? 0 : who.agent;
        else askers_.erase(id.v);
    };
    for (const LoggedOp& o : w.step_ops())
        if (o.op.op == Op::Create || o.op.op == Op::Destroy || o.op.type == type) note(o.op.id, o.author);
    for (const Change& c : w.step_changes())
        if (c.type == type) note(c.id, c.author);
}

} // namespace dv::code_process
