#include "davinci/hid.hpp"

#include <algorithm>
#include <map>
#include <utility>

namespace dv::hid {

namespace {

// Item prefixes without their size bits (HID 1.11, 6.2.2).
enum Prefix : uint8_t {
    kInputItem = 0x80,
    kOutputItem = 0x90,
    kCollectionItem = 0xA0,
    kFeatureItem = 0xB0,
    kEndCollectionItem = 0xC0,
    kUsagePageItem = 0x04,
    kLogicalMinItem = 0x14,
    kLogicalMaxItem = 0x24,
    kPhysicalMinItem = 0x34,
    kPhysicalMaxItem = 0x44,
    kUnitItem = 0x64,
    kReportSizeItem = 0x74,
    kReportIdItem = 0x84,
    kReportCountItem = 0x94,
    kPushItem = 0xA4,
    kPopItem = 0xB4,
    kUsageItem = 0x08,
    kUsageMinItem = 0x18,
    kUsageMaxItem = 0x28,
};
constexpr uint8_t kSizeMask = 0x03, kSizeCode4 = 0x03, kLongItem = 0xFE;
constexpr size_t kLongItemHeader = 2;
constexpr uint32_t kByteMask = 0xFF, kWordMask = 0xFFFF;
constexpr unsigned kByteBits = 8;
// Linux's limits (hid.h): values per main item, bits per value, bytes per report.
constexpr uint32_t kMaxUsages = 12288, kMaxReportSize = 256, kMaxReportBits = 16384 * kByteBits;
constexpr uint32_t kMaxValueBits = 32;

constexpr int32_t kHatDirections = 8, kHatDegrees = 315;
constexpr uint32_t kDegrees = 0x14, kNibbleBits = 4, kAxisBits = 16, kTriggerBits = 8;

uint32_t udata(std::span<const uint8_t> d) {
    uint32_t v = 0;
    for (size_t i = 0; i < d.size(); ++i) v |= uint32_t(d[i]) << (kByteBits * i);
    return v;
}

int32_t sdata(std::span<const uint8_t> d) {
    uint32_t v = udata(d);
    if (d.size() == 1) return int8_t(v);
    if (d.size() == 2) return int16_t(v);
    return int32_t(v);
}

// The global items a main item takes its fields' places and ranges from.
struct Globals {
    uint32_t page = 0;
    int32_t logical_min = 0, logical_max = 0;
    uint32_t size = 0, count = 0;
    uint8_t report_id = 0;
};

// A local usage item's usage with its page: four bytes carry their own page.
uint32_t full_usage(const Globals& g, std::span<const uint8_t> data) {
    uint32_t v = udata(data);
    return data.size() == 4 ? v : usage(uint16_t(g.page), uint16_t(v & kWordMask));
}

bool add_field(Field::Kind kind, uint32_t flags, const Globals& g, uint32_t application, std::vector<uint32_t>& usages,
               std::map<std::pair<uint8_t, uint8_t>, uint32_t>& next_bit, std::vector<Field>& out) {
    if (g.size > kMaxReportSize || g.count > kMaxUsages) return false;
    uint32_t& next = next_bit[{uint8_t(kind), g.report_id}];
    uint64_t end = uint64_t(next) + uint64_t(g.size) * g.count;
    if (end > kMaxReportBits) return false;
    Field f;
    f.kind = kind;
    f.application = application;
    f.report_id = g.report_id;
    f.flags = flags;
    f.offset = next;
    f.size = g.size;
    f.count = g.count;
    f.logical_min = g.logical_min;
    f.logical_max = g.logical_max;
    f.usages = std::move(usages);
    usages.clear();
    next = uint32_t(end);
    out.push_back(std::move(f));
    return true;
}

// A control nobody is touching: a null value where the field has one, else zero within range; an array slot selects nothing.
int32_t rest(const Field& f) {
    if (!(f.flags & kVariable)) return 0;
    if (f.flags & kNullState) return int32_t(int64_t(f.logical_max) + 1);
    return f.logical_min <= f.logical_max ? std::clamp(0, f.logical_min, f.logical_max) : 0;
}

// A value kept in range; out of range on a null-state field means its null value.
int32_t within(const Field& f, int32_t v) {
    if (f.logical_min > f.logical_max || (v >= f.logical_min && v <= f.logical_max)) return v;
    return f.flags & kNullState ? rest(f) : std::clamp(v, f.logical_min, f.logical_max);
}

void put_bits(std::vector<uint8_t>& report, size_t base, uint32_t offset, uint32_t size, uint32_t v) {
    for (uint32_t b = 0; b < size; ++b)
        if (v >> b & 1u) report[base + (offset + b) / kByteBits] |= uint8_t(1u << ((offset + b) % kByteBits));
}

} // namespace

Builder& Builder::item(uint8_t prefix, uint32_t value, bool is_signed) {
    int32_t s = int32_t(value);
    size_t n = 4;
    if (is_signed ? (s >= INT8_MIN && s <= INT8_MAX) : value <= kByteMask) n = 1;
    else if (is_signed ? (s >= INT16_MIN && s <= INT16_MAX) : value <= kWordMask) n = 2;
    bytes_.push_back(uint8_t(prefix | (n == 4 ? kSizeCode4 : n)));
    for (size_t i = 0; i < n; ++i) bytes_.push_back(uint8_t(value >> (kByteBits * i) & kByteMask));
    return *this;
}

Builder& Builder::usage_page(uint32_t page) { return item(kUsagePageItem, page, false); }
Builder& Builder::usage(uint32_t id) { return item(kUsageItem, id, false); }
Builder& Builder::usage_min(uint32_t id) { return item(kUsageMinItem, id, false); }
Builder& Builder::usage_max(uint32_t id) { return item(kUsageMaxItem, id, false); }
Builder& Builder::logical_min(int32_t v) { return item(kLogicalMinItem, uint32_t(v), true); }
Builder& Builder::logical_max(int32_t v) { return item(kLogicalMaxItem, uint32_t(v), true); }
Builder& Builder::physical_min(int32_t v) { return item(kPhysicalMinItem, uint32_t(v), true); }
Builder& Builder::physical_max(int32_t v) { return item(kPhysicalMaxItem, uint32_t(v), true); }
Builder& Builder::unit(uint32_t unit) { return item(kUnitItem, unit, false); }
Builder& Builder::report_size(uint32_t bits) { return item(kReportSizeItem, bits, false); }
Builder& Builder::report_count(uint32_t count) { return item(kReportCountItem, count, false); }
Builder& Builder::report_id(uint8_t id) { return item(kReportIdItem, id, false); }
Builder& Builder::input(uint32_t flags) { return item(kInputItem, flags, false); }
Builder& Builder::output(uint32_t flags) { return item(kOutputItem, flags, false); }
Builder& Builder::feature(uint32_t flags) { return item(kFeatureItem, flags, false); }
Builder& Builder::collection(uint8_t kind) { return item(kCollectionItem, kind, false); }

Builder& Builder::end_collection() {
    bytes_.push_back(kEndCollectionItem);
    return *this;
}

std::vector<uint8_t> gamepad(const Gamepad& g) {
    if (g.sticks > kMaxSticks || g.triggers > kMaxTriggers || !(g.buttons || g.hat || g.sticks || g.triggers)) return {};
    Builder d;
    d.usage_page(kGenericDesktop).usage(kGamePad).collection(kApplication);
    uint32_t page = kGenericDesktop;
    auto desktop = [&] {
        if (page != kGenericDesktop) d.usage_page(kGenericDesktop);
        page = kGenericDesktop;
    };
    if (g.buttons) {
        d.usage_page(kButtonPage).usage_min(1).usage_max(g.buttons).logical_min(0).logical_max(1);
        d.report_size(1).report_count(g.buttons).input(kVariable);
        page = kButtonPage;
        if (uint32_t spare = (kByteBits - g.buttons % kByteBits) % kByteBits) d.report_size(1).report_count(spare).input(kConstant | kVariable);
    }
    if (g.hat) {
        desktop();
        d.usage(kHatSwitch).logical_min(0).logical_max(kHatDirections - 1).physical_min(0).physical_max(kHatDegrees).unit(kDegrees);
        d.report_size(kNibbleBits).report_count(1).input(kVariable | kNullState);
        d.physical_max(0).unit(0).report_size(kNibbleBits).report_count(1).input(kConstant | kVariable);
    }
    if (g.sticks) {
        desktop();
        const uint16_t axes[] = {kX, kY, kRx, kRy};
        for (uint32_t i = 0; i < 2u * g.sticks; ++i) d.usage(axes[i]);
        d.logical_min(INT16_MIN).logical_max(INT16_MAX).report_size(kAxisBits).report_count(2u * g.sticks).input(kVariable);
    }
    if (g.triggers) {
        desktop();
        const uint16_t axes[] = {kZ, kRz};
        for (uint32_t i = 0; i < g.triggers; ++i) d.usage(axes[i]);
        d.logical_min(0).logical_max(UINT8_MAX).report_size(kTriggerBits).report_count(g.triggers).input(kVariable);
    }
    d.end_collection();
    return d.bytes();
}

bool read(std::span<const uint8_t> descriptor, std::vector<Field>& out) {
    if (descriptor.size() > kMaxDescriptorBytes) return false;
    Globals g;
    std::vector<Globals> stack;
    std::vector<uint32_t> usages;
    uint32_t usage_min = 0, application = 0;
    bool have_min = false;
    int depth = 0;
    std::vector<uint32_t> applications;
    std::map<std::pair<uint8_t, uint8_t>, uint32_t> next_bit;
    auto main_item = [&](Field::Kind kind, std::span<const uint8_t> data) {
        have_min = false;
        return add_field(kind, udata(data), g, application, usages, next_bit, out);
    };
    size_t i = 0;
    while (i < descriptor.size()) {
        uint8_t prefix = descriptor[i++];
        if (prefix == kLongItem) {
            if (i + kLongItemHeader > descriptor.size()) return false;
            i += kLongItemHeader + descriptor[i];
            if (i > descriptor.size()) return false;
            continue;
        }
        size_t n = (prefix & kSizeMask) == kSizeCode4 ? 4 : prefix & kSizeMask;
        if (i + n > descriptor.size()) return false;
        std::span<const uint8_t> data = descriptor.subspan(i, n);
        i += n;
        switch (uint8_t(prefix & ~kSizeMask)) {
        case kUsagePageItem: g.page = udata(data); break;
        case kLogicalMinItem: g.logical_min = sdata(data); break;
        case kLogicalMaxItem: g.logical_max = g.logical_min < 0 ? sdata(data) : int32_t(udata(data)); break;
        case kReportSizeItem: g.size = udata(data); break;
        case kReportCountItem: g.count = udata(data); break;
        case kReportIdItem: {
            uint32_t id = udata(data);
            if (id == 0 || id > kByteMask) return false;
            g.report_id = uint8_t(id);
            break;
        }
        case kPushItem: stack.push_back(g); break;
        case kPopItem:
            if (stack.empty()) return false;
            g = stack.back();
            stack.pop_back();
            break;
        case kUsageItem:
            if (usages.size() >= kMaxUsages) return false;
            usages.push_back(full_usage(g, data));
            break;
        case kUsageMinItem:
            usage_min = full_usage(g, data);
            have_min = true;
            break;
        case kUsageMaxItem: {
            uint32_t usage_max = full_usage(g, data);
            if (!have_min || usage_max < usage_min || usage_max - usage_min >= kMaxUsages - usages.size()) return false;
            for (uint64_t u = usage_min; u <= usage_max; ++u) usages.push_back(uint32_t(u));
            have_min = false;
            break;
        }
        case kCollectionItem: {
            uint32_t kind = udata(data);
            uint32_t app = usages.empty() ? 0 : usages.front();
            applications.push_back(application);
            if (kind == kApplication) application = app;
            ++depth;
            usages.clear();
            have_min = false;
            break;
        }
        case kEndCollectionItem:
            if (depth <= 0 || applications.empty()) return false;
            --depth;
            application = applications.back();
            applications.pop_back();
            usages.clear();
            have_min = false;
            break;
        case kInputItem:
            if (!main_item(Field::Kind::Input, data)) return false;
            break;
        case kOutputItem:
            if (!main_item(Field::Kind::Output, data)) return false;
            break;
        case kFeatureItem:
            if (!main_item(Field::Kind::Feature, data)) return false;
            break;
        default: break;
        }
    }
    return depth == 0 && applications.empty();
}

size_t report_bytes(std::span<const Field> fields, Field::Kind kind, uint8_t report_id) {
    uint64_t end = 0;
    for (const Field& f : fields)
        if (f.kind == kind && f.report_id == report_id) end = std::max(end, uint64_t(f.offset) + uint64_t(f.size) * f.count);
    return size_t((end + kByteBits - 1) / kByteBits);
}

std::vector<uint8_t> pack(std::span<const Field> fields, uint8_t report_id, std::span<const Value> values) {
    size_t base = report_id ? 1 : 0;
    std::vector<uint8_t> report(base + report_bytes(fields, Field::Kind::Input, report_id), 0);
    if (report_id) report[0] = report_id;
    for (const Field& f : fields) {
        if (f.kind != Field::Kind::Input || f.report_id != report_id || (f.flags & kConstant) || f.size > kMaxValueBits) continue;
        if (f.flags & kVariable) {
            for (uint32_t k = 0; k < f.count; ++k) {
                int32_t v = rest(f);
                if (!f.usages.empty()) {
                    uint32_t u = f.usages[std::min<size_t>(k, f.usages.size() - 1)];
                    for (const Value& x : values)
                        if (x.usage == u) v = within(f, x.value);
                }
                put_bits(report, base, f.offset + k * f.size, f.size, uint32_t(v));
            }
            continue;
        }
        uint32_t slot = 0;
        for (const Value& x : values) {
            auto at = std::find(f.usages.begin(), f.usages.end(), x.usage);
            if (x.value == 0 || slot == f.count || at == f.usages.end()) continue;
            put_bits(report, base, f.offset + slot++ * f.size, f.size, uint32_t(f.logical_min + int32_t(at - f.usages.begin())));
        }
    }
    return report;
}

} // namespace dv::hid
