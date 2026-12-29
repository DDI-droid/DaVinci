#include "agent/shaders.hpp"

#include <map>
#include <mutex>
#include <stdexcept>
#include <string>

#include "agent/api.hpp"
#include "davinci/payloads.hpp"

namespace dv::code_process {

namespace {

// Kept on the load thread, found on those that take turns. An entry never changes once kept.
struct Shaders {
    std::mutex mu;
    std::map<std::string, std::vector<std::vector<std::byte>>, std::less<>> by_slang;
};

Shaders& shaders() {
    static Shaders s;
    return s;
}

const std::vector<std::vector<std::byte>>& find(const char* slang) {
    Shaders& s = shaders();
    std::lock_guard lock(s.mu);
    const auto it = s.by_slang.find(std::string_view(slang));
    if (it == s.by_slang.end()) throw std::invalid_argument("shader(): this Slang was not there when the code was compiled");
    return it->second;
}

} // namespace

void keep_shaders(std::vector<compiler::Shader> brought) {
    Shaders& s = shaders();
    std::lock_guard lock(s.mu);
    for (compiler::Shader& shader : brought) s.by_slang.try_emplace(std::move(shader.text), std::move(shader.payloads));
}

Hash128 shader(World& w, const char* slang) {
    Hash128 record;
    for (const std::vector<std::byte>& bytes : find(slang)) record = w.payloads().put(bytes.data(), bytes.size(), w.step_number());
    return record;
}

} // namespace dv::code_process
