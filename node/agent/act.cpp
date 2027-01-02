#include "agent/act.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <type_traits>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/agents.hpp"
#include "agent/show.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {
namespace {

std::string_view trim(std::string_view s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == s.npos) return {};
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

template <class T> void put(std::byte* at, T value) { std::memcpy(at, &value, sizeof(value)); }

template <class T> bool number(std::string_view s, std::byte* at) {
    if (s.empty()) return false;
    T value{};
    const auto result = std::from_chars(s.data(), s.data() + s.size(), value);
    if (result.ec != std::errc{} || result.ptr != s.data() + s.size()) return false;
    if constexpr (std::is_floating_point_v<T>) if (!std::isfinite(value)) return false;
    put(at, value);
    return true;
}

bool scalar(Scalar kind, std::string_view s, std::byte* at) {
    s = trim(s);
    switch (kind) {
    case Scalar::F32: return number<float>(s, at);
    case Scalar::F64: return number<double>(s, at);
    case Scalar::I8: return number<int8_t>(s, at);
    case Scalar::I16: return number<int16_t>(s, at);
    case Scalar::I32: return number<int32_t>(s, at);
    case Scalar::I64: return number<int64_t>(s, at);
    case Scalar::U8: return number<uint8_t>(s, at);
    case Scalar::U16: return number<uint16_t>(s, at);
    case Scalar::U32: return number<uint32_t>(s, at);
    case Scalar::U64: return number<uint64_t>(s, at);
    case Scalar::Bool:
        if (s != "true" && s != "false") return false;
        put(at, s == "true"); return true;
    case Scalar::Id: {
        if (s == "none") { put(at, Id{}); return true; }
        if (s.empty() || s.front() != '#') return false;
        uint64_t id = 0;
        s.remove_prefix(1);
        if (!number<uint64_t>(s, reinterpret_cast<std::byte*>(&id))) return false;
        put(at, Id{id}); return true;
    }
    default: return false;
    }
}

bool protected_entity(World& w, Id id) {
    return w.has<Identity>(id) || w.has<IPad>(id) || w.has<Node>(id) || w.has<MainNode>(id);
}

std::string_view whole(std::string_view name) {
    if (name.size() > 2 && name[name.size() - 2] == '.' && std::string_view("xyzw").find(name.back()) != name.npos)
        return name.substr(0, name.size() - 2);
    return name;
}

} // namespace

bool set_field(World& w, Id id, std::string_view field, std::string_view value, std::string& why) {
    const auto fail = [&](std::string_view reason) { why = std::string(reason); return false; };
    why.clear();
    if (!w.alive(id)) return fail("no such entity");
    if (protected_entity(w, id)) return fail("protected entity");
    const size_t dot = field.find('.');
    if (dot == field.npos) return fail("field needs a component name");
    std::string component(field.substr(0, dot));
    const std::string_view member = field.substr(dot + 1);
    if (component.starts_with("dv::agents::") || component.starts_with("agents::")) return fail("protected component");
    TypeId type = w.store().find_type(component);
    if (type == kNoType && component.starts_with("dv::")) type = w.store().find_type(component.substr(4));
    if (type == kNoType && !component.starts_with("dv::")) type = w.store().find_type("dv::" + component);
    if (type == kNoType) return fail("unknown component");
    const TypeInfo& info = w.store().type(type);
    if ((info.flags & kTypeNoSync) || info.name.view().starts_with("dv::agents::")) return fail("protected component");
    const auto* original = static_cast<const std::byte*>(w.store().get(id, type));
    if (!original) return fail("component not on entity");
    std::vector<std::byte> copy(original, original + info.size);
    std::vector<const FieldInfo*> fields;
    for (const FieldInfo& f : info.fields) if (f.name.view() == member || whole(f.name.view()) == member) fields.push_back(&f);
    if (fields.empty()) return fail("unknown field");
    if (fields.size() == 1 && (fields[0]->kind == Scalar::Hash128 || (fields[0]->kind == Scalar::I8 && fields[0]->count > 1))) {
        const FieldInfo& f = *fields[0];
        const auto text = nlohmann::json::parse(value.begin(), value.end(), nullptr, false);
        if (!text.is_string()) return fail("expected quoted text");
        const std::string words = text.get<std::string>();
        if (f.kind == Scalar::Hash128) {
            const Hash128 hash = w.payloads().put(words.data(), words.size(), w.step_number());
            put(copy.data() + f.offset, hash);
        } else {
            if (words.size() >= f.count) return fail("text is too long");
            std::memset(copy.data() + f.offset, 0, f.count);
            std::memcpy(copy.data() + f.offset, words.data(), words.size());
        }
    } else {
        size_t count = 0;
        for (const auto* f : fields) count += f->count;
        size_t index = 0;
        for (const auto* f : fields) for (uint32_t i = 0; i < f->count; ++i) {
            const size_t comma = value.find(',');
            if ((index + 1 < count && comma == value.npos) || (index + 1 == count && comma != value.npos)) return fail("wrong number of values");
            const auto part = value.substr(0, comma);
            if (!scalar(f->kind, part, copy.data() + f->offset + size_t(i) * f->size)) return fail("invalid value");
            if (comma != value.npos) value.remove_prefix(comma + 1);
            ++index;
        }
    }
    if (!w.set_raw(id, type, copy.data())) return fail("could not set field");
    return true;
}

bool apply_act(World& w, const work::Act& action, std::string& description) {
    const Id id = thing_named(action.id);
    std::string why;
    if (action.op == "set") {
        if (set_field(w, id, action.field, action.value, why)) {
            description = "changed " + action.id + " " + action.field + " to " + action.value;
            return true;
        }
    } else if (action.op == "delete") {
        if (!w.alive(id)) why = "no such entity";
        else if (protected_entity(w, id)) why = "protected entity";
        else if (w.destroy(id)) {
            description = "deleted " + action.id;
            return true;
        } else why = "could not delete entity";
    } else why = "unknown operation";
    description = "couldn't: " + action.op + " " + action.id + (action.field.empty() ? "" : " " + action.field) + ": " + why;
    return false;
}

} // namespace dv::agents
