#include "agent/show.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>

#include "agent/work.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {

namespace {

constexpr size_t kLongestText = 200, kLines = 60;

std::vector<TypeId> components(const Store& s, Id id) {
    const Table& t = s.tables[s.loc(id)->table];
    std::vector<TypeId> out(t.types, t.types + t.ntypes);
    if (s.may_have_sparse(id))
        for (size_t i = 0; i < s.pools.n; ++i)
            if (s.pool_get(s.pools[i], id)) out.push_back(s.pools[i].type);
    return out;
}

std::string_view short_name(const TypeInfo& type) {
    std::string_view name = type.name.view();
    return name.starts_with("dv::") ? name.substr(4) : name;
}

// Where a thing is and how it's touched says nothing about what it is.
bool says_what(const TypeInfo& type) {
    const std::string_view name = type.name.view();
    return !(type.flags & kTypeNoSync) && !name.starts_with("dv::input::") && !(name.starts_with("dv::") && name.find("::", 4) == std::string_view::npos);
}

// What DaVinci's systems work out from the rest.
bool worked_out(std::string_view field) {
    for (const std::string_view name : {"pad", "layout", "extent", "nbytes", "version", "laid_out", "layout_version", "noutline", "nsamples"})
        if (field.starts_with(name)) return true;
    return false;
}

std::string number(double v) {
    char text[32];
    const auto end = std::to_chars(text, text + sizeof(text), std::round(v * 1000) / 1000, std::chars_format::general, 9);
    return {text, end.ptr};
}

template <class T> T read(const std::byte* at) {
    T v;
    std::memcpy(&v, at, sizeof(T));
    return v;
}

std::string quoted(const PayloadBytes& bytes) {
    const std::string_view text = bytes.empty() ? std::string_view{} : std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const bool words = std::none_of(text.begin(), text.begin() + std::min(text.size(), size_t(4096)), [](unsigned char c) { return c < 0x20 && c != '\n' && c != '\t' && c != '\r'; });
    if (!words) return "a file of " + std::to_string(text.size()) + " bytes";
    size_t size = std::min(text.size(), kLongestText);
    while (size < text.size() && size > 0 && (static_cast<unsigned char>(text[size]) & 0xC0) == 0x80) --size;
    return "\"" + std::string(text.substr(0, size)) + (size < text.size() ? "…\"" : "\"");
}

bool value_text(World& w, Id owner, const FieldInfo& field, const std::byte* at, std::string& out) {
    out.clear();
    if (field.kind == Scalar::I8 && field.count > 1) {
        const char* text = reinterpret_cast<const char*>(at);
        out = "\"" + std::string(text, strnlen(text, field.count)) + "\"";
        return true;
    }
    if (field.kind == Scalar::Bytes) {
        out = std::to_string(field.size) + " bytes";
        return true;
    }
    const uint32_t shown = std::min(field.count, 16u);
    for (uint32_t i = 0; i < shown; ++i, at += field.size) {
        if (i) out += ", ";
        switch (field.kind) {
        case Scalar::F32: out += number(read<float>(at)); break;
        case Scalar::F64: out += number(read<double>(at)); break;
        case Scalar::I8: out += std::to_string(read<int8_t>(at)); break;
        case Scalar::I16: out += std::to_string(read<int16_t>(at)); break;
        case Scalar::I32: out += std::to_string(read<int32_t>(at)); break;
        case Scalar::I64: out += std::to_string(read<int64_t>(at)); break;
        case Scalar::U8: out += std::to_string(read<uint8_t>(at)); break;
        case Scalar::U16: out += std::to_string(read<uint16_t>(at)); break;
        case Scalar::U32: out += std::to_string(read<uint32_t>(at)); break;
        case Scalar::U64: out += std::to_string(read<uint64_t>(at)); break;
        case Scalar::Bool: out += read<bool>(at) ? "true" : "false"; break;
        case Scalar::Id: out += read<Id>(at) ? "#" + std::to_string(read<Id>(at).v) : "none"; break;
        case Scalar::Hash128: {
            const Hash128 hash = read<Hash128>(at);
            if (!hash) {
                out += "none";
                break;
            }
            Payloads::For needed(w.payloads(), owner);
            const PayloadBytes* const bytes = w.payloads().fetch(hash, w.step_number());
            if (!bytes) return false;
            out += quoted(*bytes);
            break;
        }
        case Scalar::Bytes: break;
        }
    }
    if (shown < field.count) out += ", … " + std::to_string(field.count) + " in all";
    return true;
}

// A vector's parts belong together.
std::string_view whole_field(std::string_view name) {
    return name.size() > 2 && name[name.size() - 2] == '.' && std::string_view("xyzw").find(name.back()) != std::string_view::npos ? name.substr(0, name.size() - 2) : name;
}

bool below(World& w, Id id, Id top) {
    for (; id; id = w.parent(id))
        if (id == top) return true;
    return false;
}

} // namespace

std::string ipad_name(Id ipad) { return "iPad " + std::to_string(ipad.device()); }

std::string thing(World& w, Id id) {
    const std::string number = "#" + std::to_string(id.v);
    if (!w.alive(id)) return number + " (gone)";
    for (const TypeId t : components(w.store(), id))
        if (says_what(w.store().type(t))) return number + " (" + std::string(short_name(w.store().type(t))) + ")";
    return number;
}

Id thing_named(std::string_view text) {
    if (const size_t at = text.find('#'); at != std::string_view::npos) text.remove_prefix(at + 1);
    uint64_t v = 0;
    const auto end = std::from_chars(text.data(), text.data() + text.size(), v);
    return end.ec == std::errc{} ? Id{v} : Id{};
}

bool field_lines(World& w, Id id, TypeId type, const std::byte* before, std::vector<FieldLine>& out) {
    const auto* const now = static_cast<const std::byte*>(w.store().get(id, type));
    if (!now) return true;
    const TypeInfo& info = w.store().type(type);
    const std::byte* const start = before ? before : info.defaults.n == info.size ? info.defaults.data : nullptr;
    bool whole = true;
    for (uint32_t i = 0; i < info.fields.n;) {
        const std::string_view name = whole_field(info.fields[i].name.view());
        uint32_t end = i;
        bool same = true;
        while (end < info.fields.n && whole_field(info.fields[end].name.view()) == name) {
            const FieldInfo& f = info.fields[end++];
            const size_t size = size_t(f.size) * f.count;
            const std::vector<std::byte> zeros(start ? 0 : size);
            same &= std::memcmp(now + f.offset, start ? start + f.offset : zeros.data(), size) == 0;
        }
        if (!same && !worked_out(name)) {
            FieldLine line{std::string(name), {}, {}};
            for (uint32_t k = i; k < end; ++k) {
                std::string one;
                whole &= value_text(w, id, info.fields[k], now + info.fields[k].offset, one);
                line.now += (k > i ? ", " : "") + one;
                if (!before) continue;
                whole &= value_text(w, id, info.fields[k], before + info.fields[k].offset, one);
                line.was += (k > i ? ", " : "") + one;
            }
            out.push_back(std::move(line));
        }
        i = end;
    }
    return whole;
}

bool board_text(World& w, Id ipad, const std::vector<Id>& first, size_t most, std::string& out) {
    const Id board = machines::own_board(w), own = ipad ? machines::board_of(w, ipad) : Id{};
    std::vector<Id> things;
    const auto add = [&](const auto& self, Id top) -> void {
        w.children(top, [&](Id id) {
            if (w.has<Identity>(id) || w.has<IPad>(id) || w.has<Node>(id)) return;
            const auto types = components(w.store(), id);
            if (std::any_of(types.begin(), types.end(), [&](TypeId t) { return says_what(w.store().type(t)) && w.store().type(t).name.view() != "dv::Choice"; })) things.push_back(id);
            self(self, id);
        });
    };
    if (board) add(add, board);
    if (own) add(add, own);
    const auto rank = [&](Id id) { return std::find(first.begin(), first.end(), id) == first.end(); };
    std::stable_sort(things.begin(), things.end(), [&](Id a, Id b) { return rank(a) != rank(b) ? rank(b) : b < a; });
    bool whole = true;
    out.clear();
    for (size_t i = 0; i < std::min(things.size(), most); ++i) {
        const Id id = things[i];
        out += thing(w, id) + (own && below(w, id, own) ? ", only on " + ipad_name(ipad) : "") + ":";
        for (const TypeId t : components(w.store(), id)) {
            const TypeInfo& type = w.store().type(t);
            if (type.flags & kTypeNoSync) continue;
            std::vector<FieldLine> fields;
            whole &= field_lines(w, id, t, nullptr, fields);
            out += " " + std::string(short_name(type));
            for (size_t k = 0; k < fields.size(); ++k) out += (k ? ", " : " {") + fields[k].field + " " + fields[k].now;
            out += fields.empty() ? ";" : "};";
        }
        out += "\n";
    }
    if (things.size() > most) out += "… and " + std::to_string(things.size() - most) + " more things\n";
    if (things.empty()) out = "nothing on it\n";
    return whole;
}

bool common_text(World& w, const Histories& histories, Id ipad, const std::vector<Id>& first, bool own, std::string& out) {
    struct Said {
        uint64_t at;
        std::string text;
    };
    std::vector<Said> said;
    std::string ipads;
    for (const auto& [id, one] : histories.all()) {
        if (!one.identity.ipad) continue;
        const std::string name = ipad_name(one.identity.ipad);
        ipads += (ipads.empty() ? "" : ", ") + name;
        for (const Line* line : one.lines) {
            if (line->kind == uint8_t(Kind::Said)) said.push_back({line->made_ms, name + ": " + line->text});
            if (line->kind == uint8_t(Kind::Heard)) said.push_back({line->made_ms, "Assistant to " + name + ": " + line->text});
            if (own && line->kind == uint8_t(Kind::Handoff)) said.push_back({line->made_ms, "[you] " + line->text});
        }
    }
    std::stable_sort(said.begin(), said.end(), [](const Said& a, const Said& b) { return a.at < b.at; });
    std::vector<work::WishLine> wishes;
    std::string board;
    bool whole = work::wish_lines(w, machines::own_board(w), wishes);
    whole &= board_text(w, ipad, first, 200, board);
    out = "CONVERSATION\n";
    for (size_t i = said.size() > kLines ? said.size() - kLines : 0; i < said.size(); ++i) out += said[i].text + "\n";
    out += "\nSTANDING WISHES\n";
    for (const work::WishLine& wish : wishes) {
        const Identity* const identity = w.get<Identity>(wish.interaction);
        out += "- " + (identity ? ipad_name(identity->ipad) : std::string("somebody")) + ": " + wish.text + "\n";
    }
    if (wishes.empty()) out += "none\n";
    out += "\nBOARD\nThe person is at " + ipad_name(ipad) + ". iPads: " + ipads + "\n" + board;
    return whole;
}

} // namespace dv::agents
