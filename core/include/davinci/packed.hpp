#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <span>
#include <type_traits>
#include <vector>

// Lists of numeric records packed for payloads, such as ink's pen samples and outlines. Each field is quantized to its
// step, predicted from the one or two values before it in its lane, and the residuals are bit-packed in blocks of up to 16.
// Added blocks leave the old bytes a prefix, so a growing list is sent and stored as extensions.
namespace dv::packed {

constexpr uint32_t kMaxFields = 8;
constexpr uint32_t kBlock = 16;
constexpr uint32_t kLanes = 4;
// The steps a stream may carry.
constexpr float kMinStep = 1.0f / float(1 << 24);
constexpr float kMaxStep = float(1 << 10);
// Records one stream decodes to at most.
constexpr size_t kMaxRecords = size_t(1) << 22;

// A float field of the record and the step it is kept to; a step of 0 means the stream's own step.
struct Field {
    uint32_t offset = 0;
    float step = 0;
};

// A record's size and fields, and its value wherever a stream leaves a field out.
struct Schema {
    uint32_t size = 0;
    std::vector<Field> fields;
    std::vector<std::byte> blank;
};

template <class T> Schema schema_of(std::vector<Field> fields) {
    static_assert(std::is_trivially_copyable_v<T>);
    Schema s{uint32_t(sizeof(T)), std::move(fields), std::vector<std::byte>(sizeof(T))};
    T blank{};
    std::memcpy(s.blank.data(), &blank, sizeof(T));
    return s;
}

// One lane's last two values of each field, quantized.
struct Lane {
    int64_t last[kMaxFields][2] = {};
    uint64_t count = 0;
};

// Which of the schema's fields a stream holds (a bit each), its own step, each lane, and the record written last in any lane.
struct State {
    uint8_t fields = 0;
    uint8_t pad[3] = {};
    float step = 1.f / 64;
    int64_t prev[kMaxFields] = {};
    Lane lanes[kLanes];
};

// Starts a stream: its header, then blocks.
void begin(std::vector<std::byte>& out, State& s);
// Appends records to one lane, in blocks of kBlock and a last shorter one; false, writing nothing, if a value cannot be kept.
bool append(std::vector<std::byte>& out, State& s, const Schema& schema, uint32_t lane, const void* records, size_t n);
// Reads a whole stream, record by record; false if the bytes are not one, a step is out of range or a value is not finite.
bool unpack(std::span<const std::byte> in, const Schema& schema, const std::function<void(uint32_t lane, const std::byte* record)>& out,
            State* end = nullptr, size_t limit = kMaxRecords);
// A record as a stream keeps it: each field it holds rounded to its step, the others blank. False if it cannot be kept.
bool kept(const Schema& schema, const State& s, const void* in, void* out);

template <class T> bool append(std::vector<std::byte>& out, State& s, const Schema& schema, uint32_t lane, std::span<const T> records) {
    return append(out, s, schema, lane, records.data(), records.size());
}

// The same, into one list per lane; on failure every list is left empty.
template <class T> bool unpack(std::span<const std::byte> in, const Schema& schema, std::vector<T> (&lanes)[kLanes], State* end = nullptr, size_t limit = kMaxRecords) {
    for (auto& l : lanes) l.clear();
    bool ok = sizeof(T) == schema.size && unpack(in, schema, [&](uint32_t lane, const std::byte* r) {
        T t;
        std::memcpy(&t, r, sizeof(T));
        lanes[lane].push_back(t);
    }, end, limit);
    if (!ok)
        for (auto& l : lanes) l.clear();
    return ok;
}

template <class T> T kept(const Schema& schema, const State& s, const T& in, bool& ok) {
    T out;
    ok = kept(schema, s, &in, &out);
    return out;
}

// A growing list is sealed blocks plus a live end that names how many sealed records of each lane it follows.
// The end joins only onto exactly those; with other records held, the sealed part stands alone.
template <class T> bool join(std::vector<T> (&lanes)[kLanes], const std::vector<T> (&end)[kLanes], const uint32_t (&follows)[kLanes]) {
    for (uint32_t l = 0; l < kLanes; ++l)
        if (lanes[l].size() != follows[l]) return false;
    for (uint32_t l = 0; l < kLanes; ++l) lanes[l].insert(lanes[l].end(), end[l].begin(), end[l].end());
    return true;
}

// Records in whole blocks, as a growing list seals them.
constexpr size_t whole_blocks(size_t n) { return n / kBlock * kBlock; }

} // namespace dv::packed
