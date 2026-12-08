#include <algorithm>

#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

namespace dv {

Access default_access() {
    Access a;
    a.grants[size_t(Right::AddChild)] |= kToEveryone;
    return a;
}

Access open_access(std::initializer_list<Right> rights) {
    Access a = default_access();
    for (Right r : rights) a.grants[size_t(r)] |= kToEveryone;
    return a;
}

Hash128 device_list(World& w, std::span<const uint16_t> devices) { return sorted_list(w, std::vector<uint64_t>(devices.begin(), devices.end())); }

Id access_source(World& w, Id id) { return w.access_source(id); }

Access effective_access(World& w, Id id) {
    Id from = w.access_source(id);
    const Access* a = from ? w.get<Access>(from) : nullptr;
    return a ? *a : default_access();
}

bool may(World& w, Id id, Right right, uint16_t device) { return w.may_device(id, right, device); }

} // namespace dv
