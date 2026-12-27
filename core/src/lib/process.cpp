#include "davinci/lib/process.hpp"

#include "davinci/payloads.hpp"

namespace dv::process {

Hash128 store(World& w, const LaunchSpec&) { return w.payloads().put("", 1, w.step_number()); }

std::optional<LaunchSpec> launch_spec(std::span<const std::byte>) { return std::nullopt; }

void register_types(World& w) {
    w.component<DaVinciProcess>(Storage::Sparse);
    // A copy of a program's entity has no program yet.
    w.component<ProcessState>(Storage::Sparse, kTypeNoCopy);
}

} // namespace dv::process
