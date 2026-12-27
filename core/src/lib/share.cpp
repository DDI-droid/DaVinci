#include "davinci/lib/share.hpp"

namespace dv::share {

void keep_own(World&, Id, std::span<const TypeId>) {}

Id in_tree(World&, Id, Id) { return {}; }

} // namespace dv::share
