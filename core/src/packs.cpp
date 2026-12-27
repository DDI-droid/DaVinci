#include "davinci/packs.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <climits>
#include <cstring>
#include <filesystem>
#include <set>
#include <string_view>

#include "davinci/bytes.hpp"
#include "davinci/step_reads.hpp"

namespace dv::save {

namespace {

constexpr uint32_t kPackMagic = 0x4B505644;
constexpr uint32_t kIndexMagic = 0x49505644;
constexpr uint32_t kPackFormat = 1;
// Index formats: the first had no filter; it still reads, and is always searched.
constexpr uint32_t kIndexUnfiltered = 1, kIndexFormat = 2;
constexpr size_t kPackHeader = 16;
// A record: CRC32C of the rest, length of the rest, hash, base (zero for a whole payload), then its bytes.
constexpr size_t kRecordHeader = 40;
// The CRC32C and the length, which counts the rest of the record.
constexpr size_t kRecordPrefix = 8;
constexpr size_t kCrcBytes = sizeof(uint32_t), kLengthAt = kCrcBytes;
constexpr mode_t kFileMode = 0644, kDirMode = 0755;
constexpr size_t kRecordFields = kRecordHeader - kRecordPrefix;
// The most bytes a record's length field can count.
constexpr size_t kMaxRecordData = UINT32_MAX - kRecordFields;
// Bases followed when reading, whatever chain length the writer used.
constexpr uint32_t kMaxChainRead = 4096;
constexpr size_t kHexName = 32;
// A file not yet given its name; open deletes these.
constexpr std::string_view kTemp = ".tmp";
// A file that fails its check, kept for inspection and never read.
constexpr std::string_view kSetAside = ".bad";

std::string temp_name(const std::string& path) { return path + std::string(kTemp); }
std::string set_aside_name(const std::string& path) { return path + std::string(kSetAside); }

// A sealed pack's index entry, sorted by hash.
struct IndexEntry {
    uint64_t hi, lo, base_hi, base_lo, offset;
    uint32_t len, depth;
};
static_assert(sizeof(IndexEntry) == 48);

struct IndexHeader {
    uint32_t magic, format, id, count;
    uint64_t data_len;
    uint32_t nsources, filter_blocks;
};
static_assert(sizeof(IndexHeader) == 32);

bool before(const IndexEntry& e, Hash128 h) { return e.hi < h.hi || (e.hi == h.hi && e.lo < h.lo); }

// A sealed pack's Bloom filter, one cache line per hash, so a miss reads no index.
constexpr uint32_t kFilterBitsPerKey = 10, kFilterProbes = 6;
constexpr uint32_t kFilterBlockBits = 512, kProbeBits = 9;
constexpr size_t kFilterBlockWords = kFilterBlockBits / 64;
static_assert(kFilterBlockBits == 1u << kProbeBits && kFilterProbes * kProbeBits <= 64);

size_t filter_blocks(size_t keys) { return (keys * kFilterBitsPerKey + kFilterBlockBits - 1) / kFilterBlockBits + 1; }

template <class F> void each_probe(Hash128 h, size_t blocks, F&& f) {
    size_t block = size_t(h.lo % blocks);
    for (uint32_t k = 0; k < kFilterProbes; ++k) {
        uint32_t bit = uint32_t(h.hi >> (k * kProbeBits)) & (kFilterBlockBits - 1);
        f(block * kFilterBlockWords + bit / 64, uint64_t(1) << (bit % 64));
    }
}

int sync_data(int fd) {
#if defined(__APPLE__)
    return fsync(fd);
#else
    return fdatasync(fd);
#endif
}

bool sync_dir(const std::string& dir) {
    int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = fsync(fd) == 0;
    ::close(fd);
    return ok;
}

bool write_at(int fd, const void* p, size_t n, uint64_t at) {
    auto* b = static_cast<const std::byte*>(p);
    while (n) {
        ssize_t put = ::pwrite(fd, b, n, off_t(at));
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return false;
        b += put, at += uint64_t(put), n -= size_t(put);
    }
    return true;
}

bool read_at(int fd, void* p, size_t n, uint64_t at) {
    reads_file("a payload file");
    auto* b = static_cast<std::byte*>(p);
    while (n) {
        ssize_t got = ::pread(fd, b, n, off_t(at));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        b += got, at += uint64_t(got), n -= size_t(got);
    }
    return true;
}

// A file written whole and made durable under the name given.
bool write_durable(const std::string& path, const std::vector<std::byte>& bytes) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, kFileMode);
    if (fd < 0) return false;
    bool ok = write_at(fd, bytes.data(), bytes.size(), 0) && sync_data(fd) == 0;
    int err = errno;
    ::close(fd);
    errno = err;
    return ok;
}

// A file written whole under a temporary name, made durable, then given its name.
bool write_file_durably(const std::string& path, const std::vector<std::byte>& bytes) {
    std::string tmp = temp_name(path);
    return write_durable(tmp, bytes) && ::rename(tmp.c_str(), path.c_str()) == 0;
}

std::vector<std::byte> record(Hash128 h, Hash128 base, std::span<const std::byte> data) {
    std::vector<std::byte> r(kRecordHeader + data.size());
    uint32_t len = uint32_t(kRecordFields + data.size());
    uint64_t fields[4] = {h.lo, h.hi, base.lo, base.hi};
    std::memcpy(r.data() + kLengthAt, &len, sizeof(len));
    std::memcpy(r.data() + kRecordPrefix, fields, sizeof(fields));
    if (!data.empty()) std::memcpy(r.data() + kRecordHeader, data.data(), data.size());
    uint32_t crc = crc32c(r.data() + kCrcBytes, r.size() - kCrcBytes);
    std::memcpy(r.data(), &crc, kCrcBytes);
    return r;
}

// A record's hash, base and bytes, if its checksum holds.
bool parse_record(std::span<const std::byte> r, Hash128& h, Hash128& base, std::span<const std::byte>& data) {
    if (r.size() < kRecordHeader) return false;
    uint32_t crc, len;
    std::memcpy(&crc, r.data(), kCrcBytes);
    std::memcpy(&len, r.data() + kLengthAt, sizeof(len));
    if (len < kRecordFields || size_t(len) + kRecordPrefix != r.size() || crc32c(r.data() + kCrcBytes, r.size() - kCrcBytes) != crc) return false;
    uint64_t fields[4];
    std::memcpy(fields, r.data() + kRecordPrefix, sizeof(fields));
    h = {fields[0], fields[1]};
    base = {fields[2], fields[3]};
    data = r.subspan(kRecordHeader);
    return true;
}

std::vector<std::byte> pack_header(uint32_t id) {
    uint32_t h[4] = {kPackMagic, kPackFormat, id, 0};
    std::vector<std::byte> out(kPackHeader);
    std::memcpy(out.data(), h, kPackHeader);
    return out;
}

// pack-NNNNNNNN.ext
bool parse_pack_name(const std::string& name, const char* ext, uint32_t& id) {
    constexpr size_t kDigits = 8, kPrefix = 5;
    size_t ext_len = std::strlen(ext);
    if (name.size() != kPrefix + kDigits + ext_len || name.compare(0, kPrefix, "pack-") != 0 || name.compare(kPrefix + kDigits, ext_len, ext) != 0) return false;
    std::string digits = name.substr(kPrefix, kDigits);
    if (digits.find_first_not_of("0123456789") != std::string::npos) return false;
    id = uint32_t(std::strtoul(digits.c_str(), nullptr, 10));
    return true;
}

bool parse_hex_name(const std::string& name, Hash128& h) {
    if (name.size() != kHexName || name.find_first_not_of("0123456789abcdef") != std::string::npos) return false;
    h.hi = std::strtoull(name.substr(0, 16).c_str(), nullptr, 16);
    h.lo = std::strtoull(name.substr(16).c_str(), nullptr, 16);
    return true;
}

bool read_whole(const std::string& path, std::vector<std::byte>& out) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st {};
    bool ok = fstat(fd, &st) == 0;
    out.resize(ok ? size_t(st.st_size) : 0);
    ok = ok && (out.empty() || read_at(fd, out.data(), out.size(), 0));
    ::close(fd);
    return ok;
}

bool valid_header(std::span<const std::byte> bytes, uint32_t id) {
    uint32_t h[4] = {};
    if (bytes.size() < kPackHeader) return false;
    std::memcpy(h, bytes.data(), kPackHeader);
    return h[0] == kPackMagic && h[1] == kPackFormat && h[2] == id;
}

// The whole, checked record at `at`; `next` is 0 when its length runs past the end.
bool whole_record(std::span<const std::byte> bytes, uint64_t at, Hash128& h, Hash128& base, uint64_t& next) {
    next = 0;
    if (at + kRecordPrefix > bytes.size()) return false;
    uint32_t len;
    std::memcpy(&len, bytes.data() + at + kLengthAt, sizeof(len));
    if (at + kRecordPrefix + len > bytes.size()) return false;
    next = at + kRecordPrefix + len;
    std::span<const std::byte> data;
    return parse_record(bytes.subspan(at, kRecordPrefix + size_t(len)), h, base, data);
}

constexpr uint64_t kNone = UINT64_MAX;

struct Scan {
    // Where the last whole record read ends, and where the first record failing its check starts.
    uint64_t end = kPackHeader, bad = kNone;
};

// A pack's records in file order, stepping over a bad one when the next holds, and over those extending it.
Scan index_records(std::span<const std::byte> bytes, std::vector<IndexEntry>& out) {
    Scan s;
    std::unordered_map<Hash128, uint32_t, Hash128Hash> depth;
    uint64_t at = kPackHeader, next = 0;
    while (at < bytes.size()) {
        Hash128 h, base;
        if (!whole_record(bytes, at, h, base, next)) {
            if (s.bad == kNone) s.bad = at;
            uint64_t after = 0;
            if (!next || !whole_record(bytes, next, h, base, after)) break;
            at = next;
            continue;
        }
        auto b = base ? depth.find(base) : depth.end();
        // A base always precedes in the same pack, so one missing failed its check.
        if (base && b == depth.end()) {
            s.end = at = next;
            continue;
        }
        uint32_t d = b == depth.end() ? 0 : b->second + 1;
        depth[h] = d;
        out.push_back({h.hi, h.lo, base.hi, base.lo, at, uint32_t(next - at), d});
        s.end = at = next;
    }
    return s;
}

void sort_by_hash(std::vector<IndexEntry>& entries) {
    std::sort(entries.begin(), entries.end(), [](const IndexEntry& a, const IndexEntry& b) { return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo); });
}

// What a board's payload directory holds, by name.
struct Listing {
    std::set<uint32_t> data, index;
    std::vector<std::string> temps;
    std::vector<Hash128> loose;
};

Listing list_payloads(const std::string& pdir) {
    Listing l;
    DIR* d = opendir(pdir.c_str());
    if (!d) return l;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        uint32_t id = 0;
        Hash128 h;
        if (n.ends_with(kTemp)) l.temps.push_back(n);
        else if (parse_pack_name(n, ".dvp", id)) l.data.insert(id);
        else if (parse_pack_name(n, ".idx", id)) l.index.insert(id);
        else if (parse_hex_name(n, h)) l.loose.push_back(h);
    }
    closedir(d);
    return l;
}

} // namespace

struct Packs::Pack {
    uint32_t id = 0;
    int fd = -1;
    // Read by any thread while the writer appends.
    std::atomic<uint64_t> length{0};
    void* map = nullptr;
    size_t map_len = 0;
    const IndexEntry* entries = nullptr;
    size_t count = 0;
    const uint64_t* filter = nullptr;
    size_t filter_blocks = 0;
    std::vector<uint32_t> sources;
    // The index of a pack a stop left unsealed, read from its records, and where its first bad record starts.
    std::vector<IndexEntry> owned;
    uint64_t bad = kNone;
    // Under the store's lock: records collection found failing their check, and whether collection skips the pack.
    std::unordered_set<Hash128, Hash128Hash> damaged;
    bool set_aside = false;

    ~Pack() {
        if (map) munmap(map, map_len);
        if (fd >= 0) ::close(fd);
    }
    // False only when the pack surely does not hold h.
    bool may_hold(Hash128 h) const {
        bool all = true;
        if (filter) each_probe(h, filter_blocks, [&](size_t word, uint64_t bit) { all = all && (filter[word] & bit); });
        return all;
    }
    const IndexEntry* find(Hash128 h) const {
        const IndexEntry* e = std::lower_bound(entries, entries + count, h, before);
        bool held = e != entries + count && e->hi == h.hi && e->lo == h.lo;
        return held && (damaged.empty() || !damaged.count(h)) ? e : nullptr;
    }
    bool read(uint64_t offset, uint32_t len, std::vector<std::byte>& out) const {
        out.resize(len);
        return offset + len <= length && read_at(fd, out.data(), len, offset);
    }
};

namespace {

// The index of a pack's records, sorted by hash, naming the packs a rewrite replaces.
std::vector<std::byte> index_file(uint32_t id, uint64_t data_len, std::vector<IndexEntry> entries, const std::vector<uint32_t>& sources) {
    sort_by_hash(entries);
    size_t blocks = filter_blocks(entries.size());
    std::vector<uint64_t> filter(blocks * kFilterBlockWords, 0);
    for (const IndexEntry& e : entries) each_probe(Hash128{e.lo, e.hi}, blocks, [&](size_t word, uint64_t bit) { filter[word] |= bit; });
    IndexHeader h{kIndexMagic, kIndexFormat, id, uint32_t(entries.size()), data_len, uint32_t(sources.size()), uint32_t(blocks)};
    Writer w;
    w.put(h);
    for (uint32_t s : sources) w.u32(s);
    // An even count keeps the entries 8-byte aligned.
    if (sources.size() % 2) w.u32(0);
    for (const IndexEntry& e : entries) w.put(e);
    for (uint64_t word : filter) w.put(word);
    w.u32(crc32c(w.buf().data(), w.size()));
    return std::move(w.buf());
}

// Maps a sealed pack's index once its checksum, header and data file agree.
std::shared_ptr<Packs::Pack> open_sealed(const std::string& data_path, const std::string& index_path, uint32_t id) {
    auto p = std::make_shared<Packs::Pack>();
    p->id = id;
    int ifd = ::open(index_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (ifd < 0) return nullptr;
    struct stat st {};
    bool ok = fstat(ifd, &st) == 0 && size_t(st.st_size) >= sizeof(IndexHeader) + kCrcBytes;
    if (ok) {
        p->map_len = size_t(st.st_size);
        p->map = mmap(nullptr, p->map_len, PROT_READ, MAP_PRIVATE, ifd, 0);
        ok = p->map != MAP_FAILED;
        if (!ok) p->map = nullptr;
    }
    ::close(ifd);
    if (!ok) return nullptr;
    auto* bytes = static_cast<const std::byte*>(p->map);
    IndexHeader h;
    std::memcpy(&h, bytes, sizeof(h));
    size_t sources_len = (size_t(h.nsources) + h.nsources % 2) * sizeof(uint32_t);
    size_t entries_len = size_t(h.count) * sizeof(IndexEntry);
    bool filtered = h.format == kIndexFormat && h.filter_blocks;
    size_t filter_len = filtered ? size_t(h.filter_blocks) * kFilterBlockWords * sizeof(uint64_t) : 0;
    size_t want = sizeof(h) + sources_len + entries_len + filter_len + kCrcBytes;
    uint32_t crc;
    std::memcpy(&crc, bytes + p->map_len - kCrcBytes, kCrcBytes);
    bool known = h.format == kIndexFormat || (h.format == kIndexUnfiltered && !h.filter_blocks);
    if (h.magic != kIndexMagic || !known || h.id != id || want != p->map_len || crc32c(bytes, p->map_len - kCrcBytes) != crc) return nullptr;
    p->sources.resize(h.nsources);
    if (h.nsources) std::memcpy(p->sources.data(), bytes + sizeof(h), size_t(h.nsources) * sizeof(uint32_t));
    p->entries = reinterpret_cast<const IndexEntry*>(bytes + sizeof(h) + sources_len);
    p->count = h.count;
    if (filtered) {
        p->filter = reinterpret_cast<const uint64_t*>(bytes + sizeof(h) + sources_len + entries_len);
        p->filter_blocks = h.filter_blocks;
    }
    p->length = h.data_len;
    p->fd = ::open(data_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (p->fd < 0 || fstat(p->fd, &st) != 0 || uint64_t(st.st_size) < h.data_len) return nullptr;
    return p;
}

// Bytes of pack p the journal may name: all of a pack older than its mark, none of a newer one.
uint64_t named_bytes(const Packs::Pack& p, Durable named) {
    if (named.pack == p.id) return named.length;
    return named.pack > p.id ? kNone : 0;
}

void remove_unnamed(const std::string& data_path, const std::string& index_path) {
    ::unlink(temp_name(index_path).c_str());
    ::unlink(temp_name(data_path).c_str());
}

// A rewrite under temporary names: until its commit names it, a stop keeps the old packs.
std::shared_ptr<Packs::Pack> write_unnamed(const std::string& data_path, const std::string& index_path, uint32_t id, const std::vector<std::byte>& body,
                                           std::vector<IndexEntry> index, const std::vector<uint32_t>& sources, int& error) {
    std::shared_ptr<Packs::Pack> p;
    if (!write_durable(temp_name(index_path), index_file(id, body.size(), std::move(index), sources)) || !write_durable(temp_name(data_path), body))
        error = errno;
    else if (!(p = open_sealed(temp_name(data_path), temp_name(index_path), id)))
        error = EIO;
    if (!p) remove_unnamed(data_path, index_path);
    return p;
}

// Names a committed rewrite, index first: open finishes a rewrite only once both its files carry their names.
bool name_rewrite(const std::string& dir, const std::string& data_path, const std::string& index_path) {
    return ::rename(temp_name(index_path).c_str(), index_path.c_str()) == 0 && sync_dir(dir) &&
           ::rename(temp_name(data_path).c_str(), data_path.c_str()) == 0 && sync_dir(dir);
}

} // namespace

namespace {

// One key for every spelling of a directory, such as with a trailing slash.
std::string store_key(const std::string& dir) {
    char real[PATH_MAX];
    if (::realpath(dir.c_str(), real)) return real;
    std::string p = std::filesystem::absolute(dir).lexically_normal().string();
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

} // namespace

std::shared_ptr<Packs> Packs::view(const std::string& dir) {
    static std::mutex mu;
    static std::unordered_map<std::string, std::weak_ptr<Packs>> stores;
    std::string key = store_key(dir);
    std::lock_guard<std::mutex> g(mu);
    if (auto p = stores[key].lock()) return p;
    std::shared_ptr<Packs> p(new Packs(dir));
    p->read_dir();
    stores[key] = p;
    return p;
}

std::shared_ptr<Packs> Packs::open(const std::string& dir, const PackConfig& cfg, Durable named) {
    std::shared_ptr<Packs> p = view(dir);
    p->begin_writing(cfg, named);
    return p;
}

Packs::Packs(std::string dir) : dir_(std::move(dir)) {}

// Closing writes what is still buffered, as a closed file does; only a crash loses it.
Packs::~Packs() {
    if (active_) write_buffered();
}

std::string Packs::path(uint32_t id, const char* ext) const {
    char name[64];
    std::snprintf(name, sizeof(name), "/payloads/pack-%08" PRIu32 ".%s", id, ext);
    return dir_ + name;
}

std::string Packs::loose_path(Hash128 h) const {
    char name[kHexName + 1];
    std::snprintf(name, sizeof(name), "%016" PRIx64 "%016" PRIx64, h.hi, h.lo);
    return dir_ + "/payloads/" + name;
}

// The packs as found, minus those a named rewrite replaced; changes nothing.
void Packs::read_dir() {
    Listing l = list_payloads(dir_ + "/payloads");
    for (uint32_t id : l.index) {
        auto p = l.data.count(id) ? open_sealed(path(id, "dvp"), path(id, "idx"), id) : nullptr;
        if (p) sealed_.push_back(p);
        else left_.stale_indexes.push_back(id);
    }
    std::set<uint32_t> replaced;
    for (auto& p : sealed_)
        for (uint32_t s : p->sources)
            if (l.data.count(s)) replaced.insert(s);
    std::erase_if(sealed_, [&](const auto& p) { return replaced.count(p->id) != 0; });
    left_.replaced.assign(replaced.begin(), replaced.end());
    for (uint32_t id : l.data)
        if (!replaced.count(id) && std::none_of(sealed_.begin(), sealed_.end(), [&](const auto& p) { return p->id == id; })) read_unsealed(id);
    for (uint32_t id : l.data) next_id_ = std::max(next_id_, id + 1);
    for (uint32_t id : l.index) next_id_ = std::max(next_id_, id + 1);
    left_.temps = std::move(l.temps);
    loose_.insert(l.loose.begin(), l.loose.end());
    std::sort(sealed_.begin(), sealed_.end(), [](const auto& a, const auto& b) { return a->id < b->id; });
}

// A pack a stop left unsealed, indexed in memory up to its last whole record.
void Packs::read_unsealed(uint32_t id) {
    std::vector<std::byte> bytes;
    if (!read_whole(path(id, "dvp"), bytes)) {
        left_.unreadable.push_back(id);
        return;
    }
    if (!valid_header(bytes, id)) {
        left_.headless.push_back(id);
        return;
    }
    auto p = std::make_shared<Pack>();
    p->id = id;
    Scan scan = index_records(bytes, p->owned);
    p->length = scan.end;
    p->bad = scan.bad;
    sort_by_hash(p->owned);
    p->entries = p->owned.data();
    p->count = p->owned.size();
    p->fd = ::open(path(id, "dvp").c_str(), O_RDONLY | O_CLOEXEC);
    if (p->fd < 0) left_.unreadable.push_back(id);
    else sealed_.push_back(p);
}

// Finishes what a stop left, so the one writer only ever appends after whole records.
bool Packs::begin_writing(const PackConfig& cfg, Durable named) {
    std::lock_guard<std::mutex> g(begin_m_);
    if (writing_) return error == 0;
    cfg_ = cfg;
    remove_leftovers();
    if (!resume_unsealed(named)) return false;
    writing_ = true;
    pack_loose();
    return error == 0;
}

// Removes, or sets aside, what a stop left that no reader uses.
void Packs::remove_leftovers() {
    std::string pdir = dir_ + "/payloads";
    for (const std::string& n : left_.temps) ::unlink((pdir + "/" + n).c_str());
    for (uint32_t id : left_.stale_indexes) ::unlink(path(id, "idx").c_str());
    for (uint32_t id : left_.replaced) {
        ::unlink(path(id, "idx").c_str());
        ::unlink(path(id, "dvp").c_str());
        notes.push_back("payload pack " + std::to_string(id) + " was replaced by a rewrite that finished before a stop; removed");
    }
    for (uint32_t id : left_.headless) {
        ::rename(path(id, "dvp").c_str(), set_aside_name(path(id, "dvp")).c_str());
        notes.push_back("payload pack " + std::to_string(id) + " has no valid header; set aside");
    }
    for (uint32_t id : left_.unreadable) notes.push_back("payload pack " + std::to_string(id) + " cannot be read; left as it is");
    left_ = {};
}

// Seals every unsealed pack but the newest, which is written on after its last good record.
bool Packs::resume_unsealed(Durable named) {
    std::vector<std::shared_ptr<Pack>> found;
    for (auto& p : sealed_)
        if (!p->map) found.push_back(p);
    for (auto& p : found) {
        if (p->bad < named_bytes(*p, named)) {
            if (!set_aside_damaged(p)) return false;
            continue;
        }
        if (!resume(p, std::min(p->bad, p->length.load())) || (p != found.back() && !seal())) return false;
    }
    return true;
}

// Damage inside what the journal names is never cut: the pack is sealed as it is, indexing the records that read.
bool Packs::set_aside_damaged(const std::shared_ptr<Pack>& found) {
    uint32_t id = found->id;
    if (sync_data(found->fd) != 0 || !write_file_durably(path(id, "idx"), index_file(id, found->length, found->owned, {})) ||
        !sync_dir(dir_ + "/payloads")) {
        error = errno;
        return false;
    }
    auto p = open_sealed(path(id, "dvp"), path(id, "idx"), id);
    if (!p) {
        error = EIO;
        return false;
    }
    {
        std::lock_guard<std::mutex> g(m_);
        std::replace(sealed_.begin(), sealed_.end(), found, p);
    }
    set_aside.push_back(id);
    notes.push_back("payload pack " + std::to_string(id) + " fails its check at byte " + std::to_string(found->bad) +
                    ", inside what the journal names; set aside read-only, and writing goes on in a new pack");
    return true;
}

bool Packs::resume(const std::shared_ptr<Pack>& found, uint64_t keep) {
    auto p = std::make_shared<Pack>();
    p->id = found->id;
    p->length = keep;
    p->fd = ::open(path(p->id, "dvp").c_str(), O_RDWR | O_CLOEXEC);
    // Bytes a stopped process left in the page cache are made durable before the journal can name them.
    if (p->fd < 0 || !cut_tail(*p) || sync_data(p->fd) != 0) {
        error = errno;
        return false;
    }
    buffer_for(p);
    std::lock_guard<std::mutex> g(m_);
    std::erase(sealed_, found);
    active_ = p;
    active_index_.clear();
    for (const IndexEntry& e : found->owned)
        if (e.offset < keep) active_index_[Hash128{e.lo, e.hi}] = Loc{e.offset, e.len, e.depth, Hash128{e.base_lo, e.base_hi}};
    durable_ = {p->id, keep};
    return true;
}

// Cuts what follows a pack's last whole record, such as a record a stop tore.
bool Packs::cut_tail(Pack& p) {
    struct stat st {};
    if (fstat(p.fd, &st) != 0) return false;
    if (uint64_t(st.st_size) <= p.length) return true;
    notes.push_back("payload pack " + std::to_string(p.id) + ": " + std::to_string(uint64_t(st.st_size) - p.length) +
                    " bytes from its first bad record on were cut off");
    return ftruncate(p.fd, off_t(p.length)) == 0;
}

// Moves an older board's loose payload files into the pack; one failing its hash is set aside.
void Packs::pack_loose() {
    std::unordered_set<Hash128, Hash128Hash> loose;
    {
        std::lock_guard<std::mutex> g(m_);
        loose.swap(loose_);
    }
    std::vector<Hash128> packed, failed;
    size_t unreadable = 0;
    for (Hash128 h : loose) {
        std::vector<std::byte> bytes;
        if (!read_whole(loose_path(h), bytes)) ++unreadable;
        else if (content_hash(bytes.data(), bytes.size()) != h) failed.push_back(h);
        else if (append(h, bytes)) packed.push_back(h);
    }
    if (!packed.empty() && sync()) {
        for (Hash128 h : packed) {
            ::unlink(loose_path(h).c_str());
            loose.erase(h);
        }
        notes.push_back(std::to_string(packed.size()) + " loose payload files were packed");
    }
    for (Hash128 h : failed)
        if (::rename(loose_path(h).c_str(), set_aside_name(loose_path(h)).c_str()) == 0) loose.erase(h);
    if (!failed.empty()) notes.push_back(std::to_string(failed.size()) + " loose payload files fail their hash; set aside");
    if (unreadable) notes.push_back(std::to_string(unreadable) + " loose payload files cannot be read; left as they are");
    std::lock_guard<std::mutex> g(m_);
    loose_ = std::move(loose);
}

// A payload an older board kept in its own file, until the writer packs it.
bool Packs::read_loose(Hash128 h, std::vector<std::byte>& out) {
    {
        std::lock_guard<std::mutex> g(m_);
        if (!loose_.count(h)) return false;
    }
    return read_whole(loose_path(h), out) && content_hash(out.data(), out.size()) == h;
}

// Only the writer's open makes a store writable; a view never changes a file.
bool Packs::writable() {
    if (writing_) return true;
    if (!error) error = EBADF;
    return false;
}

// Appends gather here and reach the pack's file in one write, as LevelDB's and RocksDB's writable files do.
constexpr size_t kWriteBufferBytes = size_t(1) << 20;

// The write buffer starts empty at the end of what p's file holds; none once no pack is being written.
void Packs::buffer_for(const std::shared_ptr<Pack>& p) {
    std::lock_guard<std::mutex> g(buffer_m_);
    buffer_.clear();
    buffer_pack_ = p.get();
    buffer_at_ = p ? p->length.load() : 0;
}

bool Packs::write_buffered() {
    std::lock_guard<std::mutex> g(buffer_m_);
    if (buffer_.empty()) return true;
    if (!write_at(active_->fd, buffer_.data(), buffer_.size(), buffer_at_)) {
        error = errno;
        return false;
    }
    buffer_at_ += buffer_.size();
    buffer_.clear();
    return true;
}

// A record of the pack being written may still be in the write buffer.
bool Packs::read_record(const Pack& p, const Loc& loc, std::vector<std::byte>& out) {
    {
        std::lock_guard<std::mutex> g(buffer_m_);
        if (&p == buffer_pack_ && loc.offset >= buffer_at_) {
            if (loc.offset + loc.len > buffer_at_ + buffer_.size()) return false;
            auto from = buffer_.begin() + long(loc.offset - buffer_at_);
            out.assign(from, from + loc.len);
            return true;
        }
    }
    return p.read(loc.offset, loc.len, out);
}

bool Packs::start_pack() {
    ::mkdir((dir_ + "/payloads").c_str(), kDirMode);
    auto p = std::make_shared<Pack>();
    {
        std::lock_guard<std::mutex> g(m_);
        p->id = next_id_++;
    }
    // A new pack never overwrites a file already there.
    p->fd = ::open(path(p->id, "dvp").c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, kFileMode);
    std::vector<std::byte> header = pack_header(p->id);
    if (p->fd < 0 || !write_at(p->fd, header.data(), header.size(), 0)) {
        error = errno;
        return false;
    }
    p->length = kPackHeader;
    buffer_for(p);
    std::lock_guard<std::mutex> g(m_);
    active_ = p;
    active_index_.clear();
    new_file_ = true;
    return true;
}

// The pack being written becomes read-only behind its sorted index; the next append starts a new one.
bool Packs::seal() {
    if (!active_) return true;
    if (!write_buffered()) return false;
    // Only this thread changes the pack being written, so its index is read without holding readers off.
    std::vector<IndexEntry> entries;
    entries.reserve(active_index_.size());
    active_index_.for_each([&](const Hash128& h, const Loc& l) { entries.push_back({h.hi, h.lo, l.base.hi, l.base.lo, l.offset, l.len, l.depth}); });
    uint32_t id = active_->id;
    if (sync_data(active_->fd) != 0 || !write_file_durably(path(id, "idx"), index_file(id, active_->length, std::move(entries), {})) ||
        !sync_dir(dir_ + "/payloads")) {
        error = errno;
        return false;
    }
    auto p = open_sealed(path(id, "dvp"), path(id, "idx"), id);
    if (!p) {
        error = EIO;
        return false;
    }
    buffer_for(nullptr);
    std::lock_guard<std::mutex> g(m_);
    sealed_.push_back(p);
    active_.reset();
    active_index_.clear();
    return true;
}

bool Packs::find(Hash128 h, std::shared_ptr<Pack>& pack, Loc& loc) {
    std::lock_guard<std::mutex> g(m_);
    if (const Loc* at = active_index_.find(h)) {
        pack = active_;
        loc = *at;
        return true;
    }
    for (auto p = sealed_.rbegin(); p != sealed_.rend(); ++p) {
        if (!(*p)->may_hold(h)) continue;
        ++searches_;
        if (const IndexEntry* e = (*p)->find(h)) {
            pack = *p;
            loc = Loc{e->offset, e->len, e->depth, Hash128{e->base_lo, e->base_hi}};
            return true;
        }
    }
    return false;
}

uint64_t Packs::searches() {
    std::lock_guard<std::mutex> g(m_);
    return searches_;
}

bool Packs::has(Hash128 h) {
    std::shared_ptr<Pack> pack;
    Loc loc;
    if (find(h, pack, loc)) return true;
    std::lock_guard<std::mutex> g(m_);
    return loose_.count(h) != 0;
}

bool Packs::get(Hash128 h, std::vector<std::byte>& out) {
    if (read_loose(h, out)) return true;
    std::vector<std::vector<std::byte>> parts;
    Hash128 want = h;
    for (uint32_t k = 0; want && k < kMaxChainRead; ++k) {
        std::shared_ptr<Pack> pack;
        Loc loc;
        std::vector<std::byte> rec;
        Hash128 got, base;
        std::span<const std::byte> data;
        if (!find(want, pack, loc) || !read_record(*pack, loc, rec) || !parse_record(rec, got, base, data) || got != want) return false;
        parts.emplace_back(data.begin(), data.end());
        want = base;
    }
    if (want) return false;
    out.clear();
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) out.insert(out.end(), it->begin(), it->end());
    return content_hash(out.data(), out.size()) == h;
}

std::vector<std::byte> Packs::start_of(Hash128 h, uint32_t n) {
    std::shared_ptr<Pack> pack;
    Loc loc;
    std::vector<std::byte> out;
    if (!find(h, pack, loc) || loc.base) return out;
    loc.offset += kRecordHeader;
    loc.len = std::min(n, loc.len - uint32_t(kRecordHeader));
    if (!read_record(*pack, loc, out)) out.clear();
    return out;
}

// Its depth as an extension of base in the pack being written; base is dropped when it cannot be one there.
uint32_t Packs::extension_depth(Hash128& base, size_t& base_len, size_t size) {
    std::lock_guard<std::mutex> g(m_);
    const Loc* b = base ? active_index_.find(base) : nullptr;
    if (b && b->depth < cfg_.max_chain && base_len <= size) return b->depth + 1;
    base = {}, base_len = 0;
    return 0;
}

// The pack being written holds records and would pass its size with one more of this many bytes.
bool Packs::full_for(size_t record_bytes) const { return active_->length > kPackHeader && active_->length + record_bytes > cfg_.pack_bytes; }

bool Packs::append(Hash128 h, std::span<const std::byte> data, Hash128 base, size_t base_len) {
    if (!writable()) return false;
    if (data.size() > kMaxRecordData) {
        error = EFBIG;
        return false;
    }
    if (has(h)) return true;
    if (!active_ && !start_pack()) return false;
    uint32_t depth = extension_depth(base, base_len, data.size());
    if (full_for(kRecordHeader + data.size() - base_len)) {
        if (!seal() || !start_pack()) return false;
        depth = extension_depth(base, base_len, data.size());
    }
    std::vector<std::byte> rec = record(h, base, data.subspan(base_len));
    uint64_t at = active_->length;
    size_t buffered;
    {
        std::lock_guard<std::mutex> g(buffer_m_);
        buffer_.insert(buffer_.end(), rec.begin(), rec.end());
        buffered = buffer_.size();
    }
    {
        std::lock_guard<std::mutex> g(m_);
        active_->length += rec.size();
        active_index_[h] = Loc{at, uint32_t(rec.size()), depth, base};
        unsynced_ = true;
    }
    return buffered < kWriteBufferBytes || write_buffered();
}

// The write buffer goes to the file first, so what is made durable is every record appended.
bool Packs::sync() {
    if (!active_) return true;
    if (!write_buffered()) return false;
    if (unsynced_ && sync_data(active_->fd) != 0) {
        error = errno;
        return false;
    }
    if (new_file_ && !sync_dir(dir_ + "/payloads")) {
        error = errno;
        return false;
    }
    unsynced_ = new_file_ = false;
    {
        std::lock_guard<std::mutex> g(m_);
        durable_ = {active_->id, active_->length};
    }
    return active_->length < cfg_.pack_bytes || seal();
}

Durable Packs::durable() {
    std::lock_guard<std::mutex> g(m_);
    return durable_;
}

namespace {

struct Pick {
    std::shared_ptr<Packs::Pack> pack;
    std::vector<bool> live;
};

// The oldest sealed packs whose garbage passes the set share, within one collection's budget.
std::vector<Pick> pick_packs(const std::vector<std::shared_ptr<Packs::Pack>>& sealed, const std::function<bool(Hash128)>& keep, const PackConfig& cfg) {
    std::vector<Pick> picks;
    size_t budget = 0;
    for (auto& p : sealed) {
        if (budget >= cfg.rewrite_budget) break;
        std::vector<bool> live(p->count);
        uint64_t kept = 0;
        for (size_t i = 0; i < p->count; ++i) {
            live[i] = keep(Hash128{p->entries[i].lo, p->entries[i].hi});
            kept += live[i] ? p->entries[i].len : 0;
        }
        uint64_t held = p->length - kPackHeader;
        if (!held || double(held - kept) < cfg.rewrite_garbage * double(held)) continue;
        budget += p->length;
        picks.push_back({p, std::move(live)});
    }
    return picks;
}

struct Rewrite {
    std::vector<std::byte> body;
    std::vector<IndexEntry> index;
    std::vector<Hash128> dropped;
    std::vector<uint32_t> sources;
};

using Whole = std::function<bool(Hash128, std::vector<std::byte>&)>;
// Hides a record that does not read; true when its payload still reads from another copy.
using ReadsElsewhere = std::function<bool(Packs::Pack&, Hash128)>;
using Depths = std::unordered_map<Hash128, uint32_t, Hash128Hash>;

std::vector<size_t> by_offset(const Packs::Pack& p) {
    std::vector<size_t> order(p.count);
    for (size_t i = 0; i < p.count; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return p.entries[a].offset < p.entries[b].offset; });
    return order;
}

// Appends a kept record, checked, as stored or whole when its base is not in the rewrite; false when it does not read.
bool copy_record(const Packs::Pack& p, const IndexEntry& e, Rewrite& rw, Depths& depth, const Whole& whole) {
    Hash128 h{e.lo, e.hi}, base{e.base_lo, e.base_hi}, got, got_base;
    std::vector<std::byte> rec;
    std::span<const std::byte> data;
    auto b = base ? depth.find(base) : depth.end();
    if (base && b == depth.end()) {
        std::vector<std::byte> bytes;
        if (!whole(h, bytes)) return false;
        rec = record(h, Hash128{}, bytes);
        base = {};
    } else if (!p.read(e.offset, e.len, rec) || !parse_record(rec, got, got_base, data) || got != h) {
        return false;
    }
    uint32_t d = base ? b->second + 1 : 0;
    depth[h] = d;
    rw.index.push_back({h.hi, h.lo, base.hi, base.lo, uint64_t(rw.body.size()), uint32_t(rec.size()), d});
    rw.body.insert(rw.body.end(), rec.begin(), rec.end());
    return true;
}

// One pack's kept records copied; if any reads from no copy, the pack's share is undone and those payloads returned.
std::vector<Hash128> copy_pack(const Pick& k, Rewrite& rw, Depths& depth, const Whole& whole, const ReadsElsewhere& elsewhere) {
    Packs::Pack& p = *k.pack;
    size_t body = rw.body.size(), index = rw.index.size(), dropped = rw.dropped.size();
    std::vector<Hash128> lost;
    for (size_t i : by_offset(p)) {
        const IndexEntry& e = p.entries[i];
        Hash128 h{e.lo, e.hi};
        if (!k.live[i]) rw.dropped.push_back(h);
        else if (!copy_record(p, e, rw, depth, whole) && !elsewhere(p, h)) lost.push_back(h);
    }
    if (lost.empty()) {
        rw.sources.push_back(p.id);
        return lost;
    }
    for (size_t j = index; j < rw.index.size(); ++j) depth.erase(Hash128{rw.index[j].lo, rw.index[j].hi});
    rw.body.resize(body);
    rw.index.resize(index);
    rw.dropped.resize(dropped);
    return lost;
}

// Copies the picks' kept records; a pack holding one that reads from no copy is left out and named.
void copy_kept(const std::vector<Pick>& picks, Rewrite& rw, const Whole& whole, const ReadsElsewhere& elsewhere, Packs::Collected& out) {
    Depths depth;
    for (const Pick& k : picks) {
        std::vector<Hash128> lost = copy_pack(k, rw, depth, whole, elsewhere);
        if (lost.empty()) continue;
        out.damaged.insert(out.damaged.end(), lost.begin(), lost.end());
        out.set_aside.push_back(k.pack->id);
    }
}

} // namespace

// A record that does not read is hidden from lookups; its pack is set aside unless the payload reads from another copy.
bool Packs::hide_damaged(Pack& p, Hash128 h) {
    {
        std::lock_guard<std::mutex> g(m_);
        p.damaged.insert(h);
    }
    std::vector<std::byte> copy;
    if (get(h, copy)) return true;
    std::lock_guard<std::mutex> g(m_);
    p.set_aside = true;
    return false;
}

Packs::Collected Packs::collect(const std::function<bool(Hash128)>& keep, const Commit& commit) {
    Collected out;
    if (!writing_) {
        out.error = EBADF;
        return out;
    }
    std::vector<std::shared_ptr<Pack>> sealed;
    {
        std::lock_guard<std::mutex> g(m_);
        for (auto& p : sealed_)
            if (!p->set_aside) sealed.push_back(p);
    }
    std::vector<Pick> picks = pick_packs(sealed, keep, cfg_);
    if (picks.empty()) return out;
    uint32_t id;
    {
        std::lock_guard<std::mutex> g(m_);
        id = next_id_++;
    }
    Rewrite rw;
    rw.body = pack_header(id);
    copy_kept(picks, rw, [this](Hash128 h, std::vector<std::byte>& b) { return get(h, b); }, [this](Pack& p, Hash128 h) { return hide_damaged(p, h); }, out);
    if (rw.sources.empty()) return out;
    std::string data_path = path(id, "dvp"), index_path = path(id, "idx");
    std::shared_ptr<Pack> made;
    if (!rw.index.empty() && !(made = write_unnamed(data_path, index_path, id, rw.body, std::move(rw.index), rw.sources, out.error))) return out;
    auto swap = [&] {
        std::lock_guard<std::mutex> g(m_);
        std::erase_if(sealed_, [&](const auto& p) { return std::find(rw.sources.begin(), rw.sources.end(), p->id) != rw.sources.end(); });
        if (made) sealed_.push_back(made);
    };
    if (!commit(rw.dropped, swap)) {
        if (made) remove_unnamed(data_path, index_path);
        return out;
    }
    if (made && !name_rewrite(dir_ + "/payloads", data_path, index_path)) {
        out.error = errno;
        return out;
    }
    for (uint32_t s : rw.sources) {
        ::unlink(path(s, "idx").c_str());
        ::unlink(path(s, "dvp").c_str());
    }
    if (!sync_dir(dir_ + "/payloads")) out.error = errno;
    out.rewritten = made ? rw.sources.size() : 0;
    out.deleted = rw.sources.size();
    out.dropped = rw.dropped.size();
    return out;
}

size_t Packs::files() {
    size_t n = 0;
    if (DIR* d = opendir((dir_ + "/payloads").c_str())) {
        while (dirent* e = readdir(d)) n += e->d_name[0] != '.';
        closedir(d);
    }
    return n;
}

uint64_t Packs::bytes() {
    uint64_t n = 0;
    std::string pdir = dir_ + "/payloads";
    if (DIR* d = opendir(pdir.c_str())) {
        while (dirent* e = readdir(d)) {
            struct stat st {};
            if (e->d_name[0] != '.' && ::stat((pdir + "/" + e->d_name).c_str(), &st) == 0) n += uint64_t(st.st_size);
        }
        closedir(d);
    }
    return n;
}

} // namespace dv::save
