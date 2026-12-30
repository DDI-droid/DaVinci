#include "davinci/lib/video_file.hpp"

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <numeric>
#include <utility>

#include "davinci/bytes.hpp"

// The boxes of ISO/IEC 14496-12 and 14496-15, and of QuickTime, whose files are the same but for what is skipped here.
namespace dv::video {

namespace {

// More than nineteen hours at 60 a second, so that no file claims memory it doesn't fill.
constexpr uint32_t kMostPictures = 1u << 22;
// A step's time and a picture's may differ by this much in seconds and still be the same.
constexpr double kSame = 1e-6;
constexpr const char* kConvert = ": ffmpeg -i <the file> -pix_fmt yuv420p out.mp4 makes one that plays";

using Name = uint32_t;

constexpr Name name(const char (&n)[5]) { return Name(uint8_t(n[0])) << 24 | Name(uint8_t(n[1])) << 16 | Name(uint8_t(n[2])) << 8 | uint8_t(n[3]); }

// The files' numbers have their highest byte first.
uint16_t u16(Reader& r) { return __builtin_bswap16(r.u16()); }
uint32_t u32(Reader& r) { return __builtin_bswap32(r.u32()); }
uint64_t u64(Reader& r) { return __builtin_bswap64(r.u64()); }

struct Box {
    Name name = 0;
    Reader in;
};

// The next box, or none when what is left holds no whole one.
std::optional<Box> next(Reader& in) {
    if (in.left() < 8) return {};
    uint64_t size = u32(in);
    const Name kind = u32(in);
    uint64_t head = 8;
    if (size == 1) {
        size = u64(in);
        head = 16;
    }
    if (size == 0) size = head + in.left();
    if (in.failed() || size < head || size - head > in.left()) return {};
    const size_t n = size_t(size - head);
    return Box{kind, Reader(in.raw(n), n)};
}

// The first box down this path of names.
std::optional<Reader> inside(Reader in, std::initializer_list<Name> path) {
    for (const Name wanted : path) {
        std::optional<Box> box = next(in);
        while (box && box->name != wanted) box = next(in);
        if (!box) return {};
        in = box->in;
    }
    return in;
}

// A table's entries, after its version and as many bytes more; none when its count says more than it holds.
struct Table {
    uint32_t version = 0;
    uint32_t count = 0;
    Reader rows;
};

std::optional<Table> table(const std::optional<Reader>& box, size_t row_bytes) {
    if (!box) return {};
    Reader in = *box;
    const uint32_t version = u32(in) >> 24, count = u32(in);
    if (in.failed() || uint64_t(count) * row_bytes > in.left()) return {};
    return Table{version, count, in};
}

bool looks_like_a_movie(Reader in) {
    u32(in);
    const Name first = u32(in), known[] = {name("ftyp"), name("moov"), name("mdat"), name("wide"), name("free"), name("skip")};
    return std::ranges::find(known, first) != std::end(known);
}

bool looks_like_matroska(Reader in) { return u32(in) == 0x1A45DFA3; }

// The movie's first track of pictures.
std::optional<Reader> picture_track(Reader movie) {
    while (const std::optional<Box> box = next(movie)) {
        if (box->name != name("trak")) continue;
        std::optional<Reader> handler = inside(box->in, {name("mdia"), name("hdlr")});
        if (!handler) continue;
        handler->raw(8);
        if (u32(*handler) == name("vide")) return box->in;
    }
    return {};
}

// Ticks a second, from a movie's or a track's head.
uint32_t ticks_of(const std::optional<Reader>& head) {
    if (!head) return 0;
    Reader in = *head;
    const uint32_t version = u32(in) >> 24;
    in.raw(version == 1 ? 16 : 8);
    return u32(in);
}

// The quarter turns that a track's matrix makes; that it mirrors too is left out.
uint32_t turns_of(const std::optional<Reader>& head) {
    if (!head) return 0;
    Reader in = *head;
    const uint32_t version = u32(in) >> 24;
    in.raw(version == 1 ? 48 : 36);
    const int32_t a = int32_t(u32(in)), b = int32_t(u32(in));
    u32(in);
    const int32_t c = int32_t(u32(in)), d = int32_t(u32(in));
    if (a == 0 && d == 0 && b) return b > 0 ? 1 : 3;
    return b == 0 && c == 0 && d < 0 ? 2 : 0;
}

void add_sets(Reader& in, uint32_t count, bool wanted, File& f) {
    for (uint32_t i = 0; i < count && !in.failed(); ++i) {
        const uint16_t n = u16(in);
        const std::byte* set = in.raw(n);
        if (set && wanted) f.sets.emplace_back(set, set + n);
    }
}

bool read_avc_setup(Reader in, File& f) {
    in.raw(4);
    f.length_bytes = (in.u8() & 3u) + 1;
    add_sets(in, in.u8() & 31u, true, f);
    add_sets(in, in.u8(), true, f);
    return !in.failed() && f.sets.size() >= 2;
}

bool read_hevc_setup(Reader in, File& f) {
    in.raw(21);
    f.length_bytes = (in.u8() & 3u) + 1;
    const uint32_t kinds = in.u8();
    for (uint32_t i = 0; i < kinds && !in.failed(); ++i) {
        const uint32_t kind = in.u8() & 63u;
        add_sets(in, u16(in), kind >= 32 && kind <= 34, f);
    }
    return !in.failed() && f.sets.size() >= 3;
}

std::string printed(Name n) {
    std::string out;
    for (int shift = 24; shift >= 0; shift -= 8) {
        const char c = char(n >> shift);
        out += c > ' ' && c < 127 ? c : '?';
    }
    return out;
}

// The codec, the pictures' size and what a decoder starts with; the problem if there is one.
std::string read_codec(const std::optional<Reader>& descriptions, File& f) {
    std::optional<Table> all = table(descriptions, 8);
    std::optional<Box> first = all ? next(all->rows) : std::nullopt;
    if (!first) return "is damaged";
    const bool avc = first->name == name("avc1") || first->name == name("avc3"), hevc = first->name == name("hvc1") || first->name == name("hev1");
    if (!avc && !hevc) return "holds " + printed(first->name) + " video, and an iPad plays H.264 and HEVC" + kConvert;
    f.codec = avc ? Codec::H264 : Codec::Hevc;
    Reader& in = first->in;
    in.raw(24);
    f.width = u16(in);
    f.height = u16(in);
    in.raw(50);
    const std::optional<Reader> setup = inside(in, {avc ? name("avcC") : name("hvcC")});
    const bool whole = setup && f.width && f.height && (avc ? read_avc_setup(*setup, f) : read_hevc_setup(*setup, f));
    return whole ? "" : "is damaged";
}

bool read_sizes(const std::optional<Reader>& sizes, uint64_t file_bytes, File& f) {
    if (!sizes) return false;
    Reader in = *sizes;
    u32(in);
    const uint32_t each = u32(in), count = u32(in);
    if (in.failed() || count > kMostPictures || (each ? uint64_t(count) * each > file_bytes : uint64_t(count) * 4 > in.left())) return false;
    f.pictures.resize(count);
    for (Picture& p : f.pictures) p.bytes = each ? each : u32(in);
    return true;
}

// Where each picture lies: they stand one after another in chunks, and a row says how many from its chunk on.
bool read_places(const std::optional<Reader>& runs, const std::optional<Reader>& places, bool wide, uint64_t file_bytes, File& f) {
    std::optional<Table> run = table(runs, 12), chunk = table(places, wide ? 8 : 4);
    if (!run || !chunk || !run->count) return false;
    size_t next_picture = 0;
    uint32_t begins = u32(run->rows), each = 0, rows_left = run->count;
    for (uint32_t c = 1; c <= chunk->count && next_picture < f.pictures.size(); ++c) {
        while (rows_left && begins <= c) {
            each = u32(run->rows);
            u32(run->rows);
            begins = --rows_left ? u32(run->rows) : 0;
        }
        uint64_t at = wide ? u64(chunk->rows) : u32(chunk->rows);
        for (uint32_t i = 0; i < each && next_picture < f.pictures.size(); ++i) {
            Picture& p = f.pictures[next_picture++];
            if (at > file_bytes || p.bytes > file_bytes - at) return false;
            p.at = at;
            at += p.bytes;
        }
    }
    return next_picture == f.pictures.size();
}

// All are key pictures unless a table names them.
bool read_keys(const std::optional<Reader>& keys, File& f) {
    if (!keys) {
        for (Picture& p : f.pictures) p.key = true;
        return true;
    }
    std::optional<Table> named = table(keys, 4);
    if (!named) return false;
    for (uint32_t i = 0; i < named->count; ++i)
        if (const uint32_t number = u32(named->rows); number && number <= f.pictures.size()) f.pictures[number - 1].key = true;
    return true;
}

// When each picture is shown and when the last one ends, in the track's ticks.
struct Times {
    std::vector<int64_t> shown;
    int64_t end = 0;
};

std::optional<Times> read_times(const std::optional<Reader>& lengths, const std::optional<Reader>& delays, size_t pictures) {
    std::optional<Table> length = table(lengths, 8), delay = table(delays, 8);
    if (!length || (delays && !delay)) return {};
    Times out;
    out.shown.reserve(pictures);
    int64_t now = 0, late = 0;
    uint32_t delayed = 0;
    for (uint32_t row = 0; row < length->count; ++row) {
        const uint32_t count = u32(length->rows), ticks = u32(length->rows);
        for (uint32_t i = 0; i < count && out.shown.size() < pictures; ++i) {
            while (delay && !delayed && delay->count) {
                --delay->count;
                delayed = u32(delay->rows);
                late = int32_t(u32(delay->rows));
            }
            if (delayed) --delayed;
            out.shown.push_back(now + late);
            out.end = std::max(out.end, now + late + ticks);
            now += ticks;
        }
    }
    if (out.shown.size() != pictures) return {};
    return out;
}

// The part of a track that is shown, from its edit list: where it starts in the track's ticks, and its seconds, 0 for all.
struct Part {
    int64_t start = 0;
    double seconds = 0;
};

Part read_part(const std::optional<Reader>& edits, uint32_t movie_ticks) {
    std::optional<Table> list = table(edits, 12);
    Part out;
    uint32_t parts = 0;
    for (uint32_t i = 0; list && i < list->count; ++i) {
        const uint64_t ticks = list->version == 1 ? u64(list->rows) : u32(list->rows);
        const int64_t start = list->version == 1 ? int64_t(u64(list->rows)) : int32_t(u32(list->rows));
        u32(list->rows);
        // Nothing is shown before the video starts, which only matters beside sound.
        if (start < 0 || list->rows.failed()) continue;
        if (++parts == 1) out = {start, movie_ticks ? double(ticks) / movie_ticks : 0};
    }
    if (parts > 1) out.seconds = 0;
    return out;
}

// Leaves out those that are over when the video starts, and those that would come after its end.
void put_in_time(File& f) {
    std::vector<uint32_t>& all = f.in_time;
    const auto from = [&](uint32_t p) { return f.pictures[p].from; };
    all.resize(f.pictures.size());
    std::iota(all.begin(), all.end(), 0u);
    std::ranges::stable_sort(all, {}, from);
    const auto end = std::max(all.begin() + 1, std::ranges::lower_bound(all, f.duration - kSame, {}, from));
    all.erase(end, all.end());
    const auto after = std::ranges::upper_bound(all, kSame, {}, from);
    if (after != all.begin()) all.erase(all.begin(), after - 1);
}

} // namespace

std::optional<File> read(std::span<const std::byte> bytes, std::string& problem) {
    const Reader whole(bytes);
    const auto refuse = [&](std::string why) -> std::optional<File> {
        problem = std::move(why);
        return {};
    };
    const std::optional<Reader> movie = inside(whole, {name("moov")});
    if (!movie) {
        if (looks_like_matroska(whole)) return refuse(std::string("is WebM or Matroska, and an iPad plays MP4 and MOV") + kConvert);
        return refuse(looks_like_a_movie(whole) ? "is cut short or damaged" : std::string("is no MP4 or MOV file") + kConvert);
    }
    if (inside(*movie, {name("mvex")})) return refuse(std::string("is in fragments, and an iPad plays files that are in one piece") + kConvert);
    const std::optional<Reader> track = picture_track(*movie);
    if (!track) return refuse("holds no pictures");
    const auto in_track = [&](Name table) { return inside(*track, {name("mdia"), name("minf"), name("stbl"), table}); };

    File f;
    if (std::string wrong = read_codec(in_track(name("stsd")), f); !wrong.empty()) return refuse(std::move(wrong));
    if (!read_sizes(in_track(name("stsz")), bytes.size(), f)) return refuse("is damaged");
    if (f.pictures.empty()) return refuse("holds no pictures");
    const std::optional<Reader> places = in_track(name("stco")), wide = in_track(name("co64"));
    if (!read_places(in_track(name("stsc")), places ? places : wide, !places, bytes.size(), f)) return refuse("is cut short or damaged");
    const std::optional<Times> times = read_times(in_track(name("stts")), in_track(name("ctts")), f.pictures.size());
    const uint32_t ticks = ticks_of(inside(*track, {name("mdia"), name("mdhd")}));
    if (!read_keys(in_track(name("stss")), f) || !times || !ticks) return refuse("is damaged");

    const Part part = read_part(inside(*track, {name("edts"), name("elst")}), ticks_of(inside(*movie, {name("mvhd")})));
    f.duration = double(times->end - part.start) / ticks;
    if (part.seconds > 0) f.duration = std::min(f.duration, part.seconds);
    if (!(f.duration > 0)) return refuse("is damaged");
    f.turns = turns_of(inside(*track, {name("tkhd")}));
    for (size_t i = 0; i < f.pictures.size(); ++i) f.pictures[i].from = double(times->shown[i] - part.start) / ticks;
    put_in_time(f);
    return f;
}

size_t File::place_at(double seconds) const {
    const auto after = std::ranges::upper_bound(in_time, seconds + kSame, {}, [&](uint32_t p) { return pictures[p].from; });
    return after == in_time.begin() ? 0 : size_t(after - in_time.begin()) - 1;
}

size_t File::start_for(size_t picture) const {
    const auto key_at = [&](size_t p) {
        while (p && !pictures[p].key) --p;
        return p;
    };
    const size_t key = key_at(picture);
    // One that is shown before its key picture builds on those before that one too.
    return key && pictures[picture].from < pictures[key].from ? key_at(key - 1) : key;
}

} // namespace dv::video
