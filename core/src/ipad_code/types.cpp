#include "code.hpp"

namespace dv::ipad_code {

namespace {

bool same_field(const FieldInfo& a, const FieldDesc& b) { return a.name.view() == b.name && a.offset == b.offset && a.size == b.size && a.count == b.count && a.kind == b.kind; }

std::string difference(const TypeInfo& here, const TypeDesc& code) {
    for (size_t i = 0; i < here.fields.n && i < code.fields.size(); ++i)
        if (!same_field(here.fields[i], code.fields[i])) return "the code's field " + code.fields[i].name + " isn't the same as this board's " + std::string(here.fields[i].name.view());
    return "the code has " + std::to_string(code.fields.size()) + " fields in " + std::to_string(code.size) + " bytes, this board " + std::to_string(here.fields.n) + " in " + std::to_string(here.size);
}

} // namespace

std::string misfit(const Store& s, const TypeDesc& code) {
    const TypeId here = s.find_type(code.name);
    if (here == kNoType) return "this board has no component " + code.name + ", and can't take it from this code";
    return "component " + code.name + " is laid out differently: " + difference(s.type(here), code);
}

} // namespace dv::ipad_code
