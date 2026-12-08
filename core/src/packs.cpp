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
#include <cstring>
#include <set>
#include <string_view>

#include "davinci/bytes.hpp"

namespace dv::save {

namespace {

constexpr uint32_t kPackMagic = 0x4B505644;
constexpr uint32_t kIndexMagic = 0x49505644;
constexpr uint32_t kFormat = 1;
constexpr size_t kPackHeader = 16;
// A record: CRC32C of the rest, length of the rest, hash, base (zero for a whole payload), then its bytes.
constexpr size_t kRecordHeader = 40;
constexpr size_t kRecordFields = kRecordHeader - 8;
// Bases followed when reading, whatever chain length the writer used.
constexpr uint32_t kMaxChainRead = 4096;
constexpr size_t kHexName = 32;
// A file not yet given its name; open deletes these.
constexpr std::string_view kTemp = ".tmp";

std::string temp_name(const std::string& path) { return path + std::string(kTemp); }

// A sealed pack's index entry, sorted by hash.
struct IndexEntry {
    uint64_t hi, lo, base_hi, base_lo, offset;
    uint32_t len, depth;
};
static_assert(sizeof(IndexEntry) == 48);

struct IndexHeader {
    uint32_t magic, format, id, count;
    uint64_t data_len;
    uint32_t nsources, pad;
};
static_assert(sizeof(IndexHeader) == 32);

bool before(const IndexEntry& e, Hash128 h) { return e.hi < h.hi || (e.hi == h.hi && e.lo < h.lo); }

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
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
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
    std::memcpy(r.data() + 4, &len, 4);
    std::memcpy(r.data() + 8, fields, sizeof(fields));
    if (!data.empty()) std::memcpy(r.data() + kRecordHeader, data.data(), data.size());
    uint32_t crc = crc32c(r.data() + 4, r.size() - 4);
    std::memcpy(r.data(), &crc, 4);
    return r;
}

// A record's hash, base and bytes, if its checksum holds.
bool parse_record(std::span<const std::byte> r, Hash128& h, Hash128& base, std::span<const std::byte>& data) {
    if (r.size() < kRecordHeader) return false;
    uint32_t crc, len;
    std::memcpy(&crc, r.data(), 4);
    std::memcpy(&len, r.data() + 4, 4);
    if (len < kRecordFields || size_t(len) + 8 != r.size() || crc32c(r.data() + 4, r.size() - 4) != crc) return false;
    uint64_t fields[4];
    std::memcpy(fields, r.data() + 8, sizeof(fields));
    h = {fields[0], fields[1]};
    base = {fields[2], fields[3]};
    data = r.subspan(kRecordHeader);
    return true;
}

std::vector<std::byte> pack_header(uint32_t id) {
    uint32_t h[4] = {kPackMagic, kFormat, id, 0};
    std::vector<std::byte> out(kPackHeader);
    std::memcpy(out.data(), h, kPackHeader);
    return out;
}

// pack-NNNNNNNN.ext
bool parse_pack_name(const std::string& name, const char* ext, uint32_t& id) {
    constexpr size_t kDigits = 8, kPrefix = 5;
    if (name.size() != kPrefix + kDigits + 4 || name.compare(0, kPrefix, "pack-") != 0 || name.compare(kPrefix + kDigits, 4, ext) != 0) return false;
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

} // namespace

struct Packs::Pack {
    uint32_t id = 0;
    int fd = -1;
    uint64_t length = 0;
    void* map = nullptr;
    size_t map_len = 0;
    const IndexEntry* entries = nullptr;
    size_t count = 0;
    std::vector<uint32_t> sources;

    ~Pack() {
        if (map) munmap(map, map_len);
        if (fd >= 0) ::close(fd);
    }
    const IndexEntry* find(Hash128 h) const {
        const IndexEntry* e = std::lower_bound(entries, entries + count, h, before);
        return e != entries + count && e->hi == h.hi && e->lo == h.lo ? e : nullptr;
    }
    bool read(uint64_t offset, uint32_t len, std::vector<std::byte>& out) const {
        out.resize(len);
        return offset + len <= length && read_at(fd, out.data(), len, offset);
    }
};

namespace {

// The index of a pack's records, sorted by hash, naming the packs a rewrite replaces.
std::vector<std::byte> index_file(uint32_t id, uint64_t data_len, std::vector<IndexEntry> entries, const std::vector<uint32_t>& sources) {
    std::sort(entries.begin(), entries.end(), [](const IndexEntry& a, const IndexEntry& b) { return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo); });
    IndexHeader h{kIndexMagic, kFormat, id, uint32_t(entries.size()), data_len, uint32_t(sources.size()), 0};
    Writer w;
    w.put(h);
    for (uint32_t s : sources) w.u32(s);
    if (sources.size() % 2) w.u32(0);
    for (const IndexEntry& e : entries) w.put(e);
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
    bool ok = fstat(ifd, &st) == 0 && size_t(st.st_size) >= sizeof(IndexHeader) + 4;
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
    size_t sources_len = (size_t(h.nsources) + h.nsources % 2) * 4;
    size_t want = sizeof(h) + sources_len + size_t(h.count) * sizeof(IndexEntry) + 4;
    uint32_t crc;
    std::memcpy(&crc, bytes + p->map_len - 4, 4);
    if (h.magic != kIndexMagic || h.format != kFormat || h.id != id || want != p->map_len || crc32c(bytes, p->map_len - 4) != crc) return nullptr;
    p->sources.resize(h.nsources);
    if (h.nsources) std::memcpy(p->sources.data(), bytes + sizeof(h), size_t(h.nsources) * 4);
    p->entries = reinterpret_cast<const IndexEntry*>(bytes + sizeof(h) + sources_len);
    p->count = h.count;
    p->length = h.data_len;
    p->fd = ::open(data_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (p->fd < 0 || fstat(p->fd, &st) != 0 || uint64_t(st.st_size) < h.data_len) return nullptr;
    return p;
}

void remove_unnamed(const std::string& data_path, const std::string& index_path) {
    ::unlink(temp_name(index_path).c_str());
    ::unlink(temp_name(data_path).c_str());
}

// A rewrite made durable under temporary names, which open deletes: until its commit names it, a stop keeps the old packs.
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

std::shared_ptr<Packs> Packs::open(const std::string& dir, const PackConfig& cfg) {
    static std::mutex mu;
    static std::unordered_map<std::string, std::weak_ptr<Packs>> stores;
    std::lock_guard<std::mutex> g(mu);
    if (auto p = stores[dir].lock()) return p;
    std::shared_ptr<Packs> p(new Packs(dir, cfg));
    p->load();
    stores[dir] = p;
    return p;
}

Packs::Packs(std::string dir, const PackConfig& cfg) : dir_(std::move(dir)), cfg_(cfg) {}

Packs::~Packs() = default;

std::string Packs::path(uint32_t id, const char* ext) const {
    char name[64];
    std::snprintf(name, sizeof(name), "/payloads/pack-%08" PRIu32 ".%s", id, ext);
    return dir_ + name;
}

// Sealed packs mapped, an interrupted rewrite finished, the pack being written cut back to whole records, loose files packed.
void Packs::load() {
    std::string pdir = dir_ + "/payloads";
    std::set<uint32_t> data, index;
    std::vector<std::string> loose;
    if (DIR* d = opendir(pdir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            uint32_t id = 0;
            Hash128 h;
            if (n.ends_with(kTemp)) ::unlink((pdir + "/" + n).c_str());
            else if (parse_pack_name(n, ".dvp", id)) data.insert(id);
            else if (parse_pack_name(n, ".idx", id)) index.insert(id);
            else if (parse_hex_name(n, h)) loose.push_back(n);
        }
        closedir(d);
    }
    for (uint32_t id : index) {
        auto p = data.count(id) ? open_sealed(path(id, "dvp"), path(id, "idx"), id) : nullptr;
        if (p) sealed_.push_back(p);
        else ::unlink(path(id, "idx").c_str());
    }
    std::set<uint32_t> replaced;
    for (auto& p : sealed_)
        for (uint32_t s : p->sources)
            if (data.count(s)) replaced.insert(s);
    std::erase_if(sealed_, [&](const auto& p) { return replaced.count(p->id) != 0; });
    for (uint32_t id : replaced) {
        ::unlink(path(id, "idx").c_str());
        ::unlink(path(id, "dvp").c_str());
        data.erase(id);
        notes.push_back("payload pack " + std::to_string(id) + " was replaced by a rewrite that finished before a stop; removed");
    }
    for (uint32_t id : data) next_id_ = std::max(next_id_, id + 1);
    for (uint32_t id : index) next_id_ = std::max(next_id_, id + 1);
    std::vector<uint32_t> unindexed;
    for (uint32_t id : data)
        if (std::none_of(sealed_.begin(), sealed_.end(), [&](const auto& p) { return p->id == id; })) unindexed.push_back(id);
    for (uint32_t id : unindexed) {
        active_.reset();
        active_index_.clear();
        if (!resume_pack(id)) continue;
        if (id != unindexed.back()) seal();
    }
    std::vector<std::string> packed;
    for (const std::string& n : loose) {
        std::vector<std::byte> bytes;
        Hash128 h;
        parse_hex_name(n, h);
        if (read_whole(pdir + "/" + n, bytes) && content_hash(bytes.data(), bytes.size()) == h && append(h, bytes)) packed.push_back(n);
    }
    if (!packed.empty() && sync()) {
        for (const std::string& n : packed) ::unlink((pdir + "/" + n).c_str());
        notes.push_back(std::to_string(packed.size()) + " loose payload files were packed");
    }
    std::sort(sealed_.begin(), sealed_.end(), [](const auto& a, const auto& b) { return a->id < b->id; });
}

// Opens an unsealed pack to append to, after its last whole record; a torn tail is cut off.
bool Packs::resume_pack(uint32_t id) {
    std::vector<std::byte> bytes;
    if (!read_whole(path(id, "dvp"), bytes)) return false;
    uint32_t h[4] = {};
    if (bytes.size() >= kPackHeader) std::memcpy(h, bytes.data(), kPackHeader);
    if (h[0] != kPackMagic || h[1] != kFormat || h[2] != id) {
        notes.push_back("payload pack " + std::to_string(id) + " has no valid header; set aside");
        ::rename(path(id, "dvp").c_str(), (path(id, "dvp") + ".bad").c_str());
        return false;
    }
    auto p = std::make_shared<Pack>();
    p->id = id;
    uint64_t at = kPackHeader;
    while (at + 8 <= bytes.size()) {
        uint32_t len;
        std::memcpy(&len, bytes.data() + at + 4, 4);
        Hash128 hash, base;
        std::span<const std::byte> payload;
        if (at + 8 + len > bytes.size() || !parse_record(std::span<const std::byte>(bytes).subspan(at, 8 + size_t(len)), hash, base, payload)) break;
        auto b = base ? active_index_.find(base) : active_index_.end();
        uint32_t depth = b == active_index_.end() ? 0 : b->second.depth + 1;
        active_index_[hash] = Loc{at, uint32_t(8 + len), depth, base};
        at += 8 + len;
    }
    p->fd = ::open(path(id, "dvp").c_str(), O_RDWR | O_CLOEXEC);
    if (p->fd < 0) return false;
    if (at < bytes.size()) {
        notes.push_back("payload pack " + std::to_string(id) + ": " + std::to_string(bytes.size() - at) + " bytes after its last whole record were cut off");
        if (ftruncate(p->fd, off_t(at)) != 0 || sync_data(p->fd) != 0) return false;
    }
    p->length = at;
    active_ = p;
    return true;
}

bool Packs::start_pack() {
    ::mkdir((dir_ + "/payloads").c_str(), 0755);
    auto p = std::make_shared<Pack>();
    {
        std::lock_guard<std::mutex> g(m_);
        p->id = next_id_++;
    }
    p->fd = ::open(path(p->id, "dvp").c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    std::vector<std::byte> header = pack_header(p->id);
    if (p->fd < 0 || !write_at(p->fd, header.data(), header.size(), 0)) {
        error = errno;
        return false;
    }
    p->length = kPackHeader;
    std::lock_guard<std::mutex> g(m_);
    active_ = p;
    active_index_.clear();
    new_file_ = true;
    return true;
}

// The pack being written becomes read-only behind its sorted index; the next append starts a new one.
bool Packs::seal() {
    if (!active_) return true;
    // Only this thread changes the pack being written, so its index is read without holding readers off.
    std::vector<IndexEntry> entries;
    entries.reserve(active_index_.size());
    for (auto& [h, l] : active_index_) entries.push_back({h.hi, h.lo, l.base.hi, l.base.lo, l.offset, l.len, l.depth});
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
    std::lock_guard<std::mutex> g(m_);
    sealed_.push_back(p);
    active_.reset();
    active_index_.clear();
    return true;
}

bool Packs::find(Hash128 h, std::shared_ptr<Pack>& pack, Loc& loc) {
    std::lock_guard<std::mutex> g(m_);
    if (auto it = active_index_.find(h); it != active_index_.end()) {
        pack = active_;
        loc = it->second;
        return true;
    }
    for (auto p = sealed_.rbegin(); p != sealed_.rend(); ++p)
        if (const IndexEntry* e = (*p)->find(h)) {
            pack = *p;
            loc = Loc{e->offset, e->len, e->depth, Hash128{e->base_lo, e->base_hi}};
            return true;
        }
    return false;
}

bool Packs::has(Hash128 h) {
    std::shared_ptr<Pack> pack;
    Loc loc;
    return find(h, pack, loc);
}

bool Packs::get(Hash128 h, std::vector<std::byte>& out) {
    std::vector<std::vector<std::byte>> parts;
    Hash128 want = h;
    for (uint32_t k = 0; want && k < kMaxChainRead; ++k) {
        std::shared_ptr<Pack> pack;
        Loc loc;
        std::vector<std::byte> rec;
        Hash128 got, base;
        std::span<const std::byte> data;
        if (!find(want, pack, loc) || !pack->read(loc.offset, loc.len, rec) || !parse_record(rec, got, base, data) || got != want) return false;
        parts.emplace_back(data.begin(), data.end());
        want = base;
    }
    if (want) return false;
    out.clear();
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) out.insert(out.end(), it->begin(), it->end());
    return content_hash(out.data(), out.size()) == h;
}

bool Packs::append(Hash128 h, std::span<const std::byte> data, Hash128 base, size_t base_len) {
    if (has(h)) return true;
    if (!active_ && !start_pack()) return false;
    uint32_t depth = 0;
    {
        std::lock_guard<std::mutex> g(m_);
        auto b = base ? active_index_.find(base) : active_index_.end();
        if (b != active_index_.end() && b->second.depth < cfg_.max_chain && base_len <= data.size()) depth = b->second.depth + 1;
        else base = {}, base_len = 0;
    }
    std::vector<std::byte> rec = record(h, base, data.subspan(base_len));
    uint64_t at = active_->length;
    if (!write_at(active_->fd, rec.data(), rec.size(), at)) {
        error = errno;
        return false;
    }
    std::lock_guard<std::mutex> g(m_);
    active_->length += rec.size();
    active_index_[h] = Loc{at, uint32_t(rec.size()), depth, base};
    unsynced_ = true;
    return true;
}

bool Packs::sync() {
    if (!active_) return true;
    if (unsynced_ && sync_data(active_->fd) != 0) {
        error = errno;
        return false;
    }
    if (new_file_ && !sync_dir(dir_ + "/payloads")) {
        error = errno;
        return false;
    }
    unsynced_ = new_file_ = false;
    return active_->length < cfg_.pack_bytes || seal();
}

namespace {

// Which records of a sealed pack keep() names; a base nothing names goes when its pack is rewritten.
std::vector<bool> kept_records(const Packs::Pack& p, const std::function<bool(Hash128)>& keep) {
    std::vector<bool> live(p.count);
    for (size_t i = 0; i < p.count; ++i) live[i] = keep(Hash128{p.entries[i].lo, p.entries[i].hi});
    return live;
}

} // namespace

Packs::Collected Packs::collect(const std::function<bool(Hash128)>& keep, const Commit& commit) {
    Collected out;
    std::vector<std::shared_ptr<Pack>> sealed;
    {
        std::lock_guard<std::mutex> g(m_);
        sealed = sealed_;
    }
    struct Pick {
        std::shared_ptr<Pack> pack;
        std::vector<bool> live;
    };
    std::vector<Pick> picks;
    size_t budget = 0;
    for (auto& p : sealed) {
        if (budget >= cfg_.rewrite_budget) break;
        std::vector<bool> live = kept_records(*p, keep);
        uint64_t kept = 0;
        for (size_t i = 0; i < p->count; ++i) kept += live[i] ? p->entries[i].len : 0;
        uint64_t held = p->length - kPackHeader;
        if (!held || double(held - kept) < cfg_.rewrite_garbage * double(held)) continue;
        budget += p->length;
        picks.push_back({p, std::move(live)});
    }
    if (picks.empty()) return out;

    uint32_t id;
    {
        std::lock_guard<std::mutex> g(m_);
        id = next_id_++;
    }
    std::vector<std::byte> body = pack_header(id);
    std::vector<IndexEntry> index;
    std::unordered_map<Hash128, uint32_t, Hash128Hash> depth;
    std::vector<Hash128> dropped;
    std::vector<uint32_t> sources;
    for (Pick& k : picks) {
        const Pack& p = *k.pack;
        sources.push_back(p.id);
        std::vector<size_t> order(p.count);
        for (size_t i = 0; i < p.count; ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return p.entries[a].offset < p.entries[b].offset; });
        for (size_t i : order) {
            const IndexEntry& e = p.entries[i];
            Hash128 h{e.lo, e.hi}, base{e.base_lo, e.base_hi};
            if (!k.live[i]) {
                dropped.push_back(h);
                continue;
            }
            std::vector<std::byte> rec;
            auto b = base ? depth.find(base) : depth.end();
            if (base && b == depth.end()) {
                std::vector<std::byte> whole;
                if (!get(h, whole)) return out;
                rec = record(h, Hash128{}, whole);
                base = {};
            } else if (!p.read(e.offset, e.len, rec)) {
                return out;
            }
            uint32_t d = base ? b->second + 1 : 0;
            depth[h] = d;
            index.push_back({h.hi, h.lo, base.hi, base.lo, uint64_t(body.size()), uint32_t(rec.size()), d});
            body.insert(body.end(), rec.begin(), rec.end());
        }
    }
    std::string data_path = path(id, "dvp"), index_path = path(id, "idx");
    std::shared_ptr<Pack> made;
    if (!index.empty() && !(made = write_unnamed(data_path, index_path, id, body, std::move(index), sources, error))) return out;
    auto swap = [&] {
        std::lock_guard<std::mutex> g(m_);
        std::erase_if(sealed_, [&](const auto& p) { return std::find(sources.begin(), sources.end(), p->id) != sources.end(); });
        if (made) sealed_.push_back(made);
    };
    if (!commit(dropped, swap)) {
        if (made) remove_unnamed(data_path, index_path);
        return out;
    }
    if (made && !name_rewrite(dir_ + "/payloads", data_path, index_path)) {
        error = errno;
        return out;
    }
    for (uint32_t s : sources) {
        ::unlink(path(s, "idx").c_str());
        ::unlink(path(s, "dvp").c_str());
    }
    if (!sync_dir(dir_ + "/payloads")) error = errno;
    out.rewritten = made ? picks.size() : 0;
    out.deleted = picks.size();
    out.dropped = dropped.size();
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
