#include "agent/compiled_types.hpp"

#include <mutex>
#include <string>
#include <unordered_map>

namespace dv::code_process {

namespace {

// Kept on the load thread, found on those that take turns. An entry never changes once kept, so its address can be handed out.
struct Layouts {
    std::mutex mu;
    std::unordered_map<std::string, TypeDesc> by_name;
};

Layouts& layouts() {
    static Layouts l;
    return l;
}

const TypeDesc* find(std::string_view cxx_name) {
    Layouts& l = layouts();
    std::lock_guard lock(l.mu);
    auto it = l.by_name.find(std::string(cxx_name));
    return it == l.by_name.end() ? nullptr : &it->second;
}

} // namespace

void keep_records(const std::vector<compiler::Record>& records) {
    Layouts& l = layouts();
    std::lock_guard lock(l.mu);
    for (const compiler::Record& r : records) l.by_name.emplace(r.cxx_name, r.desc);
}

void use_compiled_layouts() { set_compiled_layouts(find); }

} // namespace dv::code_process
