#include "agent/model.hpp"

#include <utility>

#include "davinci/bytes.hpp"

// How settings and routes travel between the processes; the connections themselves are in the agent process only.
namespace dv::agents {

std::vector<std::byte> encode_model_settings(const ModelSettings& settings) {
    Writer out;
    out.u32(0x324d5644);
    out.str(settings.provider);
    out.str(settings.model);
    out.str(settings.effort);
    out.str(settings.instructions);
    out.str(settings.tools_json);
    out.str(settings.form_json);
    return std::move(out.buf());
}

std::vector<std::byte> encode_model_routes(const ModelRoutes& routes) {
    Writer out;
    out.str(routes.claude.key);
    out.str(routes.claude.base_url);
    out.str(routes.claude.error);
    out.str(routes.openai.key);
    out.str(routes.openai.base_url);
    out.str(routes.openai.error);
    out.str(routes.folder);
    return std::move(out.buf());
}

bool decode_model_routes(std::span<const std::byte> bytes, ModelRoutes& routes) {
    Reader in(bytes);
    auto read = [&](std::string& value) {
        const auto [data, size] = in.bytes();
        value.assign(size ? reinterpret_cast<const char*>(data) : "", size);
    };
    ModelRoutes parsed;
    read(parsed.claude.key);
    read(parsed.claude.base_url);
    read(parsed.claude.error);
    read(parsed.openai.key);
    read(parsed.openai.base_url);
    read(parsed.openai.error);
    read(parsed.folder);
    if (in.failed() || !in.done()) return false;
    routes = std::move(parsed);
    return true;
}

} // namespace dv::agents
