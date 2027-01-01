#include "davinci/save.hpp"
#include "davinci/history_chain.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>

#include "davinci/bytes.hpp"
#include "davinci/render/shader.hpp"
#include "davinci/step_reads.hpp"

namespace dv::save {

namespace {

constexpr uint32_t kSnapMagic = 0x31535644;
constexpr uint32_t kJournalMagic = 0x314A5644;
constexpr uint32_t kVersion = 4;
// Journals from this version on carry a CRC32C after each record's length; older ones still read.
constexpr uint32_t kJournalChecked = 5;

std::string snap_path(const std::string& dir, uint64_t step) {
    char name[64];
    std::snprintf(name, sizeof(name), "/snap-%020" PRIu64 ".dvs", step);
    return dir + name;
}

std::string journal_path(const std::string& dir, uint64_t step) {
    char name[64];
    std::snprintf(name, sizeof(name), "/journal-%020" PRIu64 ".dvj", step);
    return dir + name;
}

constexpr mode_t kFileMode = 0644, kDirMode = 0755;

void make_dir(const std::string& p) { mkdir(p.c_str(), kDirMode); }

// Present only while no Saver runs; missing at start means the last run crashed.
std::string clean_path(const std::string& dir) { return dir + "/stopped-cleanly"; }

// Held by the board's one writer, as SQLite and LevelDB lock theirs.
std::string lock_path(const std::string& dir) { return dir + "/LOCK"; }

// Numbers a world may have handed out after its last save are skipped by this much after a crash.
constexpr uint64_t kCrashGap = uint64_t(1) << 24;

// Buckets each saver table's resize moves on per step or batch, besides those its changes move.
constexpr uint64_t kSettleBuckets = 64;

void insert_all(SteadySet<Hash128, Hash128Hash>& set, const std::vector<Hash128>& hashes) {
    for (Hash128 h : hashes) set.insert(h);
}

int sync_data(int fd) {
#if defined(__APPLE__)
    return fsync(fd);
#else
    return fdatasync(fd);
#endif
}

bool write_all(int fd, const void* p, size_t n) {
    auto* b = static_cast<const std::byte*>(p);
    while (n) {
        ssize_t put = ::write(fd, b, n);
        if (put < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        b += put;
        n -= size_t(put);
    }
    return true;
}

// The folder holding path, made durable so a name given in it survives a crash.
bool sync_parent(const std::string& path) {
    size_t slash = path.rfind('/');
    std::string dir = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
    int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = fsync(fd) == 0;
    int err = errno;
    ::close(fd);
    errno = err;
    return ok;
}

// Written whole under a temporary name and made durable, then named, the name made durable too; every result checked.
bool write_file(const std::string& path, const void* p, size_t n) {
    std::string tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, kFileMode);
    if (fd < 0) return false;
    bool ok = write_all(fd, p, n) && sync_data(fd) == 0;
    int err = errno;
    ::close(fd);
    if (ok && ::rename(tmp.c_str(), path.c_str()) == 0) return sync_parent(path);
    if (ok) err = errno;
    ::unlink(tmp.c_str());
    errno = err;
    return false;
}

bool read_file(const std::string& path, std::vector<std::byte>& out) {
    reads_file(path.c_str());
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st {};
    fstat(fd, &st);
    out.resize(size_t(st.st_size));
    size_t got = 0;
    while (got < out.size()) {
        ssize_t r = ::read(fd, out.data() + got, out.size() - got);
        if (r <= 0) break;
        got += size_t(r);
    }
    ::close(fd);
    out.resize(got);
    return true;
}

// Steps of the files in dir with the given prefix, ascending.
std::vector<uint64_t> list_steps(const std::string& dir, const char* prefix, const char* suffix) {
    std::vector<uint64_t> steps;
    DIR* d = opendir(dir.c_str());
    if (!d) return steps;
    size_t plen = std::strlen(prefix), slen = std::strlen(suffix);
    while (dirent* e = readdir(d)) {
        size_t n = std::strlen(e->d_name);
        if (n > plen + slen && !std::strncmp(e->d_name, prefix, plen) && !std::strcmp(e->d_name + n - slen, suffix))
            steps.push_back(std::strtoull(e->d_name + plen, nullptr, 10));
    }
    closedir(d);
    std::sort(steps.begin(), steps.end());
    return steps;
}

std::vector<uint64_t> snapshots_in(const std::string& dir) { return list_steps(dir, "snap-", ".dvs"); }
std::vector<uint64_t> journals_in(const std::string& dir) { return list_steps(dir, "journal-", ".dvj"); }

bool saved_type(const Store& s, TypeId t) { return t < s.type_count() && !(s.type(t).flags & kTypeNoSave); }

std::vector<TypeId> saved_types_of(const Store& s, Id id) {
    const auto l = s.loc(id);
    std::vector<TypeId> types;
    for (uint32_t i = 0; i < s.tables[l->table].ntypes; ++i)
        if (saved_type(s, s.tables[l->table].types[i])) types.push_back(s.tables[l->table].types[i]);
    if (s.may_have_sparse(id))
        for (size_t pi = 0; pi < s.pools.n; ++pi)
            if (s.pool_get(s.pools[pi], id) && saved_type(s, s.pools[pi].type)) types.push_back(s.pools[pi].type);
    std::sort(types.begin(), types.end());
    return types;
}

void encode_saved(const Store& s, Id id, Writer& out) {
    out.id(id);
    out.id(s.parent(id));
    std::vector<TypeId> types = saved_types_of(s, id);
    out.u32(uint32_t(types.size()));
    for (TypeId t : types) {
        out.u32(t);
        out.bytes(s.get(id, t), s.meta[t].size);
    }
}

void put_author(Writer& w, Author a) {
    w.u16(a.device);
    w.u16(a.agent);
}

Author get_author(Reader& r) {
    Author a;
    a.device = r.u16();
    a.agent = r.u16();
    return a;
}

using Marked = std::unordered_set<Hash128, Hash128Hash>;

// Calls f for a payload, then for those its bytes name, such as a drawing's shader and its code, while f returns true.
template <class Read, class F> void for_each_named(Hash128 h, const Read& read, const F& f) {
    std::vector<Hash128> pending{h};
    while (!pending.empty()) {
        const Hash128 next = pending.back();
        pending.pop_back();
        if (!f(next)) continue;
        if (const auto bytes = read(next)) {
            const std::vector<Hash128> named = render::named_payloads(*bytes);
            pending.insert(pending.end(), named.rbegin(), named.rend());
        }
    }
}

// The same, as far as they are in memory.
template <class F> void for_each_named(const Payloads& p, Hash128 h, const F& f) {
    for_each_named(h, [&](Hash128 named) { return p.get(named); }, [&](Hash128 named) { return f(named), true; });
}

// The payloads with all they name, read from the packs, as nobody may have them in memory.
Marked with_named(Packs& packs, const std::vector<Hash128>& payloads) {
    Marked seen;
    const auto read = [&](Hash128 h) -> std::optional<std::vector<std::byte>> {
        std::vector<std::byte> bytes;
        // The first bytes tell, so ink and pictures are not read whole.
        if (!render::may_name_payloads(packs.start_of(h, sizeof(uint32_t))) || !packs.get(h, bytes)) return std::nullopt;
        return bytes;
    };
    for (Hash128 p : payloads) for_each_named(p, read, [&](Hash128 h) { return seen.insert(h).second; });
    return seen;
}

// A snapshot of every element `keep` accepts, ancestors before descendants, and the hashes it refers to.
std::vector<std::byte> encode_snapshot(const Store& s, uint64_t board, uint64_t step, const std::function<bool(Id)>& keep, Packs& packs, std::vector<Hash128>& refs) {
    Writer out;
    out.u32(kSnapMagic);
    out.u32(kVersion);
    out.u64(board);
    out.u64(step);
    out.u32(uint32_t(s.type_count()));
    for (TypeId t = 0; t < s.type_count(); ++t) sync::write_typedef(s, t, out);
    out.u32(uint32_t(s.next_counters.n));
    for (size_t d = 0; d < s.next_counters.n; ++d) out.u64(s.next_counters[d]);
    out.u32(s.next_device);
    size_t count_at = out.size();
    out.u64(0);
    uint64_t n = 0;
    std::vector<Id> stack;
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r)
            if (!s.parent(s.tables[ti].ids[r])) stack.push_back(s.tables[ti].ids[r]);
    while (!stack.empty()) {
        Id id = stack.back();
        stack.pop_back();
        for (Id c : s.kids(id)) stack.push_back(c);
        if (keep && !keep(id)) continue;
        encode_saved(s, id, out);
        ++n;
        for (TypeId t : saved_types_of(s, id)) for_each_hash(s, id, t, [&](Hash128 h) { refs.push_back(h); });
    }
    const Marked all = with_named(packs, refs);
    refs.assign(all.begin(), all.end());
    std::memcpy(out.buf().data() + count_at, &n, sizeof(n));
    return std::move(out.buf());
}

constexpr uint32_t kRefsMagic = 0x52535644;
constexpr size_t kRefsHeader = sizeof(uint32_t) + sizeof(uint64_t), kRefBytes = sizeof(Hash128), kCrcBytes = sizeof(uint32_t);

// For each snapshot and closed journal, the payloads it names, so collection need not read the history.
constexpr const char* kRefsDir = "/refs";

std::string refs_path(const std::string& source) {
    size_t slash = source.rfind('/');
    return source.substr(0, slash) + kRefsDir + source.substr(slash);
}

// Written whole and checksummed; a list that is missing or fails its check is never trusted.
bool write_refs(const std::string& source, std::vector<Hash128> hashes) {
    std::sort(hashes.begin(), hashes.end(), [](Hash128 a, Hash128 b) { return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo); });
    hashes.erase(std::unique(hashes.begin(), hashes.end()), hashes.end());
    Writer w;
    w.u32(kRefsMagic);
    w.u64(hashes.size());
    for (Hash128 h : hashes) {
        w.u64(h.lo);
        w.u64(h.hi);
    }
    w.u32(crc32c(w.buf().data(), w.size()));
    return write_file(refs_path(source), w.buf().data(), w.size());
}

template <class F> bool read_refs(const std::string& source, F&& add) {
    std::vector<std::byte> b;
    if (!read_file(refs_path(source), b) || b.size() < kRefsHeader + kCrcBytes) return false;
    uint32_t magic, crc;
    uint64_t n;
    std::memcpy(&magic, b.data(), sizeof(magic));
    std::memcpy(&n, b.data() + sizeof(magic), sizeof(n));
    std::memcpy(&crc, b.data() + b.size() - kCrcBytes, kCrcBytes);
    if (magic != kRefsMagic || n > (b.size() - kRefsHeader - kCrcBytes) / kRefBytes || kRefsHeader + n * kRefBytes + kCrcBytes != b.size() ||
        crc32c(b.data(), b.size() - kCrcBytes) != crc)
        return false;
    for (uint64_t i = 0; i < n; ++i) {
        Hash128 h;
        std::memcpy(&h.lo, b.data() + kRefsHeader + i * kRefBytes, sizeof(h.lo));
        std::memcpy(&h.hi, b.data() + kRefsHeader + i * kRefBytes + sizeof(h.lo), sizeof(h.hi));
        add(h);
    }
    return true;
}

// Beside a journal's list, every kIndexEvery-th record's step and offset, so history seeks to a step.
constexpr uint32_t kStepsMagic = 0x58495644;
constexpr uint64_t kIndexEvery = 64;
constexpr size_t kStepEntry = 2 * sizeof(uint64_t);
using StepIndex = std::vector<std::pair<uint64_t, uint64_t>>;

std::string steps_path(const std::string& journal) { return refs_path(journal) + ".steps"; }

bool write_steps(const std::string& journal, const StepIndex& index) {
    Writer w;
    w.u32(kStepsMagic);
    w.u64(index.size());
    for (auto [step, at] : index) {
        w.u64(step);
        w.u64(at);
    }
    w.u32(crc32c(w.buf().data(), w.size()));
    return write_file(steps_path(journal), w.buf().data(), w.size());
}

// Where to start reading a journal for steps from `from` on: the last indexed record not past it, or 0 for its start.
uint64_t seek_offset(const std::string& journal, uint64_t from) {
    std::vector<std::byte> b;
    if (!read_file(steps_path(journal), b) || b.size() < kRefsHeader + kCrcBytes) return 0;
    uint32_t crc;
    std::memcpy(&crc, b.data() + b.size() - kCrcBytes, kCrcBytes);
    Reader r(b.data(), b.size() - kCrcBytes);
    if (r.u32() != kStepsMagic || crc32c(b.data(), b.size() - kCrcBytes) != crc) return 0;
    uint64_t n = r.u64(), at = 0;
    if (n != r.left() / kStepEntry || r.left() % kStepEntry) return 0;
    for (uint64_t i = 0; i < n; ++i) {
        uint64_t step = r.u64(), offset = r.u64();
        if (step > from) break;
        at = offset;
    }
    return at;
}

bool read_from(const std::string& path, uint64_t at, std::vector<std::byte>& out) {
    reads_file(path.c_str());
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st {};
    bool ok = fstat(fd, &st) == 0 && uint64_t(st.st_size) >= at;
    out.resize(ok ? size_t(uint64_t(st.st_size) - at) : 0);
    size_t got = 0;
    while (ok && got < out.size()) {
        ssize_t n = ::pread(fd, out.data() + got, out.size() - got, off_t(at + got));
        if (n <= 0) ok = false;
        else got += size_t(n);
    }
    ::close(fd);
    return ok;
}

// A snapshot or journal goes with its list and step index.
void remove_with_refs(const std::string& source) {
    ::unlink(steps_path(source).c_str());
    ::unlink(refs_path(source).c_str());
    ::unlink(source.c_str());
}

// The list follows the snapshot, and an older list at the same step goes first, so a list never outlives what it describes.
bool write_snapshot(const std::string& dir, uint64_t step, const std::vector<std::byte>& bytes, const std::vector<Hash128>& refs) {
    std::string path = snap_path(dir, step);
    ::unlink(refs_path(path).c_str());
    if (!write_file(path, bytes.data(), bytes.size())) return false;
    write_refs(path, refs);
    return true;
}

bool parse_record(Reader& r, Record& rec) {
    rec = Record{};
    rec.step = r.u64();
    uint32_t ntypes = r.u32();
    for (uint32_t i = 0; i < ntypes && !r.failed(); ++i) {
        TypeId id;
        rec.types.push_back(sync::read_typedef(r, id));
        rec.type_ids.push_back(id);
    }
    uint32_t ncounters = r.u32();
    for (uint32_t i = 0; i < ncounters && !r.failed(); ++i) {
        uint16_t d = r.u16();
        rec.counters.push_back({d, r.u64()});
    }
    rec.next_device = r.u32();
    uint32_t nops = r.u32();
    for (uint32_t i = 0; i < nops && !r.failed(); ++i) {
        Record::OpEntry e;
        e.op = Op(r.u8());
        e.id = r.id();
        e.author = get_author(r);
        e.type = kNoType;
        if (e.op == Op::Create) {
            e.other = r.id();
            uint32_t nt = r.u32();
            for (uint32_t k = 0; k < nt && !r.failed(); ++k) e.types.push_back(r.u32());
        } else if (e.op == Op::Parent) {
            e.other = r.id();
        } else if (e.op == Op::Add || e.op == Op::Remove) {
            e.type = r.u32();
        }
        rec.ops.push_back(std::move(e));
    }
    uint32_t nsets = r.u32();
    for (uint32_t i = 0; i < nsets && !r.failed(); ++i) {
        Record::SetEntry e;
        e.id = r.id();
        e.type = r.u32();
        e.author = get_author(r);
        auto [p, size] = r.bytes();
        if (p) e.value.assign(p, p + size);
        rec.sets.push_back(std::move(e));
    }
    return !r.failed();
}

// A journal's records in order: each its length, its CRC32C from kJournalChecked on, then its bytes.
struct Frames {
    Reader r;
    bool checked = false;
    explicit Frames(const std::vector<std::byte>& data) : r(data) {}
    // Reads the header; false when it is not a journal's.
    bool open() {
        if (r.u32() != kJournalMagic) return false;
        uint32_t version = r.u32();
        checked = version == kJournalChecked;
        r.u64();
        r.u64();
        return !r.failed() && (checked || version == kVersion);
    }
    bool more() const { return r.left() >= sizeof(uint32_t); }
    // The next record, whole and parsed, with what follows its fields in `rest`; false at the first that is not.
    bool next(Record& rec, Reader& rest) {
        uint32_t len = r.u32();
        uint32_t crc = checked ? r.u32() : 0;
        const std::byte* p = r.failed() ? nullptr : r.raw(len);
        if (!p || (checked && crc32c(p, len) != crc)) return false;
        rest = Reader(p, len);
        return parse_record(rest, rec);
    }
};

// A record ends with the pack's durable point whenever it changed since the journal's last record.
constexpr size_t kMarkBytes = sizeof(uint32_t) + sizeof(uint64_t);

// Calls f for each whole record in the first `limit` bytes, up to the first that isn't one.
JournalRead read_journal(const std::string& path, const std::function<void(const Record&)>& f = nullptr, size_t limit = SIZE_MAX) {
    JournalRead out;
    std::vector<std::byte> data;
    if (!read_file(path, data)) return out;
    if (data.size() > limit) data.resize(limit);
    out.size = data.size();
    Frames frames(data);
    if (!frames.open()) return out;
    out.whole = data.size() - frames.r.left();
    while (frames.more()) {
        Record rec;
        Reader rest(nullptr, 0);
        if (!frames.next(rec, rest)) break;
        out.whole = data.size() - frames.r.left();
        if (!out.first) out.first = out.through = rec.step;
        if (rec.step == out.through + 1) out.through = rec.step;
        if (rest.left() == kMarkBytes) {
            out.mark.emplace().pack = rest.u32();
            out.mark->length = rest.u64();
        }
        if (f) f(rec);
    }
    return out;
}

// The same; false if any bytes are not whole records.
bool each_record(const std::string& path, const std::function<void(const Record&)>& f, size_t limit = SIZE_MAX) {
    const JournalRead read = read_journal(path, f, limit);
    return read.whole && read.whole == read.size;
}

bool journal_checked(const std::string& path);

// The journal's records from byte `at` on, which a step index named as where a record starts.
bool each_record_from(const std::string& path, uint64_t at, const std::function<void(const Record&)>& f) {
    if (!at) return each_record(path, f);
    std::vector<std::byte> data;
    if (!read_from(path, at, data)) return false;
    Frames frames(data);
    frames.checked = journal_checked(path);
    while (frames.more()) {
        Record rec;
        Reader rest(nullptr, 0);
        if (!frames.next(rec, rest)) return false;
        f(rec);
    }
    return frames.r.left() == 0;
}

void put_mark(std::vector<std::byte>& record, Durable d) {
    Writer w;
    w.u32(d.pack);
    w.u64(d.length);
    record.insert(record.end(), w.buf().begin(), w.buf().end());
}

// The newest durable point the journals record.
Durable journal_mark(const Journals& journals) {
    for (auto at = journals.rbegin(); at != journals.rend(); ++at)
        if (at->second.mark) return *at->second.mark;
    return {};
}

// Whether a journal carries a CRC32C with each record; a carried-on older journal keeps its own format.
bool journal_checked(const std::string& path) {
    uint32_t head[2] = {};
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool read_whole = ::read(fd, head, sizeof(head)) == ssize_t(sizeof(head));
    ::close(fd);
    return read_whole && head[0] == kJournalMagic && head[1] == kJournalChecked;
}

// Reads a snapshot: types, counters, then each element as (id, parent, [(type, bytes)]).
struct SnapshotReader {
    std::function<bool(TypeId, const TypeDesc&)> type;
    std::function<void(uint16_t, uint64_t)> counter;
    std::function<void(uint32_t)> next_device;
    std::function<void(Id, Id, std::span<const std::pair<TypeId, std::span<const std::byte>>>)> element;
    uint64_t board = 0, step = 0;

    bool read(const std::string& path) {
        std::vector<std::byte> data;
        if (!read_file(path, data)) return false;
        Reader r(data);
        if (r.u32() != kSnapMagic || r.u32() != kVersion) return false;
        board = r.u64();
        step = r.u64();
        uint32_t ntypes = r.u32();
        for (uint32_t i = 0; i < ntypes && !r.failed(); ++i) {
            TypeId id;
            TypeDesc d = sync::read_typedef(r, id);
            if (type && !type(id, d)) return false;
        }
        uint32_t ndev = r.u32();
        for (uint32_t d = 0; d < ndev && !r.failed(); ++d) {
            uint64_t next = r.u64();
            if (counter) counter(uint16_t(d), next);
        }
        uint32_t nd = r.u32();
        if (next_device) next_device(nd);
        uint64_t n = r.u64();
        std::vector<std::pair<TypeId, std::span<const std::byte>>> comps;
        for (uint64_t i = 0; i < n && !r.failed(); ++i) {
            Id id = r.id(), parent = r.id();
            uint32_t nc = r.u32();
            comps.clear();
            for (uint32_t k = 0; k < nc && !r.failed(); ++k) {
                TypeId t = r.u32();
                auto [p, size] = r.bytes();
                comps.push_back({t, std::span<const std::byte>(p, size)});
            }
            if (!r.failed() && element) element(id, parent, comps);
        }
        return !r.failed();
    }
};

// The last step saved without a gap since the newest snapshot.
uint64_t saved_through(uint64_t snapshot, const Journals& journals) {
    uint64_t at = snapshot;
    for (const auto& [start, read] : journals)
        if (start >= snapshot && read.first <= at + 1) at = std::max(at, read.through);
    return at;
}

// The board as of `until`: the snapshot before it, then the journals up to the first gap.
Loaded load_until(const std::string& dir, uint64_t until, const std::function<std::unique_ptr<World>()>& make_world) {
    Loaded out;
    std::vector<uint64_t> snaps = snapshots_in(dir);
    while (!snaps.empty() && snaps.back() > until) snaps.pop_back();
    if (snaps.empty()) return out;
    std::unique_ptr<World> world = make_world();
    if (!world) {
        out.error = "no world to load the board in " + dir + " into";
        return out;
    }
    Store& s = world->store();
    std::string error;
    auto add_type = [&](TypeId id, const TypeDesc& d) {
        if (s.register_type(d) == id) {
            s.adopt_deliveries(id, d);
            return true;
        }
        error = "type " + d.name + " does not land on its saved number";
        return false;
    };
    SnapshotReader snap;
    snap.type = add_type;
    snap.counter = [&](uint16_t d, uint64_t next) { s.set_next_counter(d, next); };
    snap.next_device = [&](uint32_t nd) { s.next_device = std::max(s.next_device, nd); };
    std::vector<ComponentValue> values;
    const auto create = [&](Id id, Id parent) {
        if (!s.create_with_id(id, parent, values))
            for (const ComponentValue& v : values) s.add(id, v.type, v.value);
        values.clear();
    };
    snap.element = [&](Id id, Id parent, std::span<const std::pair<TypeId, std::span<const std::byte>>> comps) {
        for (auto& [t, v] : comps)
            if (t < s.meta.n && v.size() == s.meta[t].size) values.push_back({t, v.data()});
        create(id, parent);
    };
    if (!snap.read(snap_path(dir, snaps.back()))) {
        out.error = error.empty() ? "cannot read the snapshot in " + dir : error;
        return out;
    }
    out.board_id = snap.board;
    out.step = snap.step;
    s.step = out.step;
    for (uint64_t start : journals_in(dir)) {
        if (start < snaps.back() || (until != UINT64_MAX && start >= until)) continue;
        out.journals[start] = read_journal(journal_path(dir, start), [&](const Record& rec) {
            // A second record of the step reached is a clean stop's held values.
            if (rec.step < out.step || rec.step > until || !error.empty() || !out.warning.empty()) return;
            if (rec.step > out.step + 1) {
                out.warning = "the saved history has a gap after step " + std::to_string(out.step) + "; the board was loaded as of that step";
                return;
            }
            for (size_t i = 0; i < rec.types.size(); ++i)
                if (!add_type(rec.type_ids[i], rec.types[i])) return;
            for (auto [d, next] : rec.counters) s.set_next_counter(d, next);
            s.next_device = std::max(s.next_device, rec.next_device);
            for (size_t i = 0; i < rec.ops.size(); ++i) {
                const Record::OpEntry& e = rec.ops[i];
                const auto given = [&](TypeId t) {
                    if (t < s.meta.n) values.push_back({t, nullptr});
                };
                switch (e.op) {
                case Op::Create:
                    for (TypeId t : e.types) given(t);
                    // What it got right after it was made, it is made with; its values are among the record's.
                    for (; i + 1 < rec.ops.size() && rec.ops[i + 1].op == Op::Add && rec.ops[i + 1].id == e.id; ++i) given(rec.ops[i + 1].type);
                    create(e.id, e.other);
                    break;
                case Op::Destroy: s.destroy(e.id); break;
                case Op::Parent: s.set_parent(e.id, s.alive(e.other) ? e.other : Id{}); break;
                case Op::Add:
                    if (s.alive(e.id) && e.type < s.meta.n) s.add(e.id, e.type, nullptr);
                    break;
                case Op::Remove: s.remove(e.id, e.type); break;
                }
            }
            for (const Record::SetEntry& e : rec.sets)
                if (s.alive(e.id) && e.type < s.meta.n && s.has(e.id, e.type) && e.value.size() == s.meta[e.type].size) s.add(e.id, e.type, e.value.data());
            s.step = rec.step;
            out.step = rec.step;
        });
    }
    if (!error.empty()) {
        out.error = error;
        return out;
    }
    s.drain_changes([](Id, TypeId, const void*) {});
    s.drain_log([](const StructOp&) {});
    s.drain_orphans([](const Orphan&) {});
    out.world = std::move(world);
    return out;
}

// From the lists alone, when every snapshot and closed journal kept has one that reads.
bool listed_payloads(const std::string& dir, const std::vector<uint64_t>& snaps, uint64_t cut_start, Marked& marked) {
    auto add = [&](Hash128 h) { marked.insert(h); };
    for (uint64_t step : snaps)
        if (!read_refs(snap_path(dir, step), add)) return false;
    for (uint64_t start : journals_in(dir))
        if (start >= snaps.front() && start < cut_start && !read_refs(journal_path(dir, start), add)) return false;
    return true;
}

// What the kept history names; the open journal's names come from the writer when it holds them all (open_listed).
std::optional<Marked> referenced_payloads(const std::string& dir, Packs& packs, uint64_t cut_start, size_t cut_len, bool open_listed) {
    Marked marked;
    std::vector<uint64_t> snaps = snapshots_in(dir);
    if (snaps.empty()) return std::nullopt;
    if (open_listed && listed_payloads(dir, snaps, cut_start, marked)) return marked;
    marked.clear();
    std::vector<std::vector<FieldDesc>> hash_fields;
    auto add_type = [&](TypeId id, const TypeDesc& d) {
        if (id >= hash_fields.size()) hash_fields.resize(size_t(id) + 1);
        hash_fields[id].clear();
        for (const FieldDesc& f : d.fields)
            if (f.kind == Scalar::Hash128) hash_fields[id].push_back(f);
        return true;
    };
    auto mark = [&](TypeId t, std::span<const std::byte> v) {
        if (t >= hash_fields.size()) return;
        for (const FieldDesc& f : hash_fields[t])
            for (uint32_t k = 0; k < f.count; ++k) {
                if (f.offset + (k + 1) * sizeof(Hash128) > v.size()) break;
                Hash128 h;
                std::memcpy(&h, v.data() + f.offset + k * sizeof(Hash128), sizeof(h));
                if (h) marked.insert(h);
            }
    };
    for (uint64_t step : snaps) {
        hash_fields.clear();
        SnapshotReader snap;
        snap.type = add_type;
        snap.element = [&](Id, Id, std::span<const std::pair<TypeId, std::span<const std::byte>>> comps) {
            for (auto& [t, v] : comps) mark(t, v);
        };
        if (!snap.read(snap_path(dir, step))) return std::nullopt;
    }
    for (uint64_t start : journals_in(dir)) {
        if (start < snaps.front() || start > cut_start) continue;
        bool whole = each_record(
            journal_path(dir, start),
            [&](const Record& rec) {
                for (size_t i = 0; i < rec.types.size(); ++i) add_type(rec.type_ids[i], rec.types[i]);
                for (const Record::SetEntry& e : rec.sets) mark(e.type, e.value);
            },
            start == cut_start ? cut_len : SIZE_MAX);
        if (!whole) return std::nullopt;
    }
    return with_named(packs, {marked.begin(), marked.end()});
}

} // namespace

// Disk work off the step thread: a writer thread for jobs, a snapshot thread that also collects.
struct Saver::Disk {
    enum class Kind : uint8_t { Payload, Record, Rotate, Recheck, Sync };
    struct Job {
        Kind kind;
        uint64_t step = 0;
        bool sync = false;
        Hash128 hash, base;
        size_t base_len = 0;
        std::shared_ptr<const PayloadBytes> payload;
        std::vector<std::byte> bytes;
        // Payloads the record names, and those of them this board does not hold, so never writes.
        std::vector<Hash128> refs, unheld;
        std::vector<std::pair<Hash128, Hash128>> histories;
    };

    std::string dir;
    uint64_t board = 0;
    Config cfg;
    // The world saved, whose machine's session file must cover a step before it is written.
    World* world = nullptr;
    std::shared_ptr<Packs> packs;
    std::mutex m;
    std::condition_variable work, idle;
    std::deque<Job> jobs;
    std::deque<uint64_t> snapshots;
    uint64_t enqueued = 0, done = 0;
    bool compacting = false, stop = false;
    // For the step thread: payloads collection dropped, ones to write again, and ones damaged on disk.
    std::vector<Hash128> removed, resend, damaged;
    int journal = -1;
    uint64_t journal_start = 0;
    size_t journal_len = 0;
    bool collecting = false, stopped = false, history_busy = false;
    uint64_t history_epoch = 0;
    // Under m, which a change holds only for a few buckets' work, never a whole rehash.
    SteadySet<Hash128, Hash128Hash> recent, unrecorded;
    std::vector<Hash128> inflight;
    // Records waiting for payloads to be back in a pack, with the records and rotations after them.
    std::deque<Job> held;
    // Payloads asked of the step thread again, and ones it no longer holds; writer thread only.
    SteadySet<Hash128, Hash128Hash> asked, lost;
    using RefSet = SteadySet<Hash128, Hash128Hash>;
    // Under m, changed by the writer only: what the open journal's records name, and whether that is all of it.
    std::unique_ptr<RefSet> journal_refs = std::make_unique<RefSet>();
    bool journal_listed = false;
    // Names of journals closed while a collection runs, kept until it ends; under m.
    std::vector<std::unique_ptr<RefSet>> rotated_refs;
    std::vector<std::string> reports;
    std::thread writer, compactor;
    // Told the step of each record once it is on disk.
    std::function<void(uint64_t)> on_durable;
    uint64_t written = 0;
    // The durable point of the pack being written last put in this journal.
    std::optional<Durable> mark;
    // The open journal checks each record with a CRC32C; an older one carried on keeps its format.
    bool journal_crc = true;
    // The open journal's step index and its records so far; writer thread only.
    StepIndex step_index;
    uint64_t journal_records = 0;
    int lock = -1;

    // A disk error stops saving for good, so nothing follows a torn record.
    void fail(const std::string& what, int err) {
        std::lock_guard<std::mutex> g(m);
        if (!stopped) reports.push_back("save: " + what + " in " + dir + " (" + strerror(err) + "); saving stopped");
        stopped = true;
    }

    // Damage collection met: the packs are set aside read-only, and the step thread writes again what it holds.
    void set_aside(const Packs::Collected& c) {
        std::lock_guard<std::mutex> g(m);
        for (uint32_t id : c.set_aside)
            reports.push_back("save: payload pack " + std::to_string(id) + " in " + dir + " has records failing their check; set aside read-only, saving goes on");
        damaged.insert(damaged.end(), c.damaged.begin(), c.damaged.end());
    }

    // One writer per board folder; a second is refused before it reads or changes anything.
    bool lock_board() {
        lock = ::open(lock_path(dir).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, kFileMode);
        if (lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) == 0) return true;
        int err = errno;
        fail(err == EWOULDBLOCK ? "another writer holds this board" : "cannot lock this board", err);
        return false;
    }

    bool halted() {
        std::lock_guard<std::mutex> g(m);
        return stopped;
    }

    void push(Job j) {
        std::lock_guard<std::mutex> g(m);
        jobs.push_back(std::move(j));
        ++enqueued;
        work.notify_all();
    }

    // Made durable and closed; its list is written once it names every record.
    void close_journal() {
        if (journal < 0) return;
        if (fsync(journal) != 0) fail("cannot flush the journal", errno);
        ::close(journal);
        journal = -1;
        if (halted()) return;
        std::string path = journal_path(dir, journal_start);
        if (journal_listed) write_refs(path, names(*journal_refs));
        write_steps(path, step_index);
    }

    static std::vector<Hash128> names(const RefSet& set) {
        std::vector<Hash128> out;
        out.reserve(set.size());
        set.for_each([&](Hash128 h) { out.push_back(h); });
        return out;
    }

    // The names a journal carried on from before had, from its list, which then goes since the journal grows.
    std::unique_ptr<RefSet> carried_names(const std::string& path, bool carried, bool& listed) {
        auto set = std::make_unique<RefSet>();
        listed = !carried || read_refs(path, [&](Hash128 h) { set->insert(h); });
        ::unlink(refs_path(path).c_str());
        ::unlink(steps_path(path).c_str());
        return set;
    }

    // An existing journal is cut back to its whole records, its first `keep` bytes, before anything is appended.
    bool open_journal(uint64_t step, size_t keep) {
        close_journal();
        std::string path = journal_path(dir, step);
        bool listed;
        std::unique_ptr<RefSet> refs = carried_names(path, keep > 0, listed);
        journal_crc = !keep || journal_checked(path);
        journal = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, kFileMode);
        if (journal < 0 || ftruncate(journal, off_t(keep)) != 0 || lseek(journal, off_t(keep), SEEK_SET) < 0) {
            fail("cannot open " + path, errno);
            return false;
        }
        if (!keep) {
            Writer h;
            h.u32(kJournalMagic);
            h.u32(kJournalChecked);
            h.u64(board);
            h.u64(step);
            // The new journal's name is made durable before any record in it is.
            if (!write_all(journal, h.buf().data(), h.size()) || !sync_parent(path)) {
                fail("cannot start " + path, errno);
                return false;
            }
            keep = h.size();
        }
        mark.reset();
        step_index.clear();
        journal_records = 0;
        std::lock_guard<std::mutex> g(m);
        journal_start = step;
        journal_len = keep;
        journal_listed = listed;
        // A collection under way still keeps what the closed journal named; otherwise its names are freed off the lock.
        if (collecting) rotated_refs.push_back(std::move(journal_refs));
        std::swap(journal_refs, refs);
        return true;
    }

    // A payload goes in a pack before the record naming it, protected from collection until then.
    void write_payload(Job& j) {
        if (!packs->append(j.hash, *j.payload, j.base, j.base_len)) return fail("cannot write a payload", packs->error);
        lost.erase(j.hash);
        const auto history = history_chain::decode(*j.payload);
        std::lock_guard<std::mutex> g(m);
        unrecorded.insert(j.hash);
        if (collecting && history && history->previous && !journal_refs->count(history->previous)) ++history_epoch;
    }

    // Records and rotations keep their order; a record waits until its payloads are in a pack.
    void order(Job& j) {
        {
            std::lock_guard<std::mutex> g(m);
            held.push_back(std::move(j));
        }
        release();
    }

    void release() {
        for (;;) {
            Job* front;
            {
                std::lock_guard<std::mutex> g(m);
                if (held.empty() || stopped) return;
                front = &held.front();
            }
            if (front->kind == Kind::Rotate) rotate(*front);
            else if (!write_record(*front)) return;
            std::lock_guard<std::mutex> g(m);
            held.pop_front();
        }
    }

    std::vector<Hash128> missing_payloads(const Job& j) {
        std::vector<Hash128> out;
        for (Hash128 h : j.refs)
            if (!lost.count(h) && std::find(j.unheld.begin(), j.unheld.end(), h) == j.unheld.end() && !packs->has(h)) out.push_back(h);
        return out;
    }

    // Asks the step thread again for payloads a collection dropped; what waits stays protected.
    void wait_for(const std::vector<Hash128>& missing) {
        std::vector<Hash128> ask;
        for (Hash128 h : missing)
            if (asked.insert(h)) ask.push_back(h);
        std::lock_guard<std::mutex> g(m);
        inflight.clear();
        resend.insert(resend.end(), ask.begin(), ask.end());
        for (const Job& w : held) insert_all(unrecorded, w.refs);
    }

    // The step thread wrote back what it still held; the rest is lost, and records name it anyway.
    void recheck(const Job& j) {
        for (Hash128 h : j.refs) {
            asked.erase(h);
            if (!packs->has(h)) lost.insert(h);
        }
        release();
    }

    // History ancestry is found on the writer, never in a board step.
    bool expand_histories(Job& j, std::vector<Hash128> pending) {
        if (pending.empty()) return true;
        const auto done = [&](bool ok) {
            std::lock_guard<std::mutex> g(m);
            history_busy = false;
            return ok;
        };
        std::unordered_set<Hash128, Hash128Hash> listed(j.refs.begin(), j.refs.end()), visited;
        while (!pending.empty()) {
            const Hash128 head = pending.back();
            pending.pop_back();
            if (!visited.insert(head).second) continue;
            {
                std::lock_guard<std::mutex> g(m);
                if (journal_refs->count(head)) continue;
            }
            if (!packs->has(head)) continue;
            std::vector<std::byte> bytes;
            if (!packs->get(head, bytes)) { fail("cannot read history payload", EIO); return done(false); }
            const auto entry = history_chain::decode(bytes);
            if (!entry) { fail("history payload is malformed", EINVAL); return done(false); }
            if (entry->previous) {
                if (listed.insert(entry->previous).second) j.refs.push_back(entry->previous);
                pending.push_back(entry->previous);
            }
        }
        return true;
    }

    // Named before looked up, so a collection either keeps them or is seen to drop them.
    bool write_record(Job& j) {
        if (world) world->wait_session_step(j.step);
        std::vector<Hash128> pending_histories;
        {
            std::lock_guard<std::mutex> g(m);
            inflight = j.refs;
            for (const auto& [head, previous] : j.histories) {
                (void)head;
                if (previous && !journal_refs->count(previous)) pending_histories.push_back(previous);
            }
            if (!pending_histories.empty()) {
                history_busy = true;
                if (collecting) ++history_epoch;
            }
            if (collecting) insert_all(recent, j.refs);
        }
        std::vector<Hash128> missing = missing_payloads(j);
        if (!missing.empty()) {
            wait_for(missing);
            return false;
        }
        if (!expand_histories(j, std::move(pending_histories))) return false;
        {
            std::lock_guard<std::mutex> g(m);
            inflight = j.refs;
            if (collecting) insert_all(recent, j.refs);
            history_busy = false;
        }
        missing = missing_payloads(j);
        if (!missing.empty()) {
            wait_for(missing);
            return false;
        }
        Durable now = packs->durable();
        bool marked = mark != now;
        if (marked) put_mark(j.bytes, now);
        Writer head;
        head.u32(uint32_t(j.bytes.size()));
        if (journal_crc) head.u32(crc32c(j.bytes.data(), j.bytes.size()));
        bool ok = write_all(journal, head.buf().data(), head.size()) && write_all(journal, j.bytes.data(), j.bytes.size()) &&
                  (!j.sync || sync_data(journal) == 0);
        if (!ok) {
            int err = errno;
            size_t good;
            {
                std::lock_guard<std::mutex> g(m);
                good = journal_len;
                inflight.clear();
            }
            if (ftruncate(journal, off_t(good)) == 0) lseek(journal, off_t(good), SEEK_SET);
            fail("cannot write the journal", err);
            return false;
        }
        if (journal_records++ % kIndexEvery == 0) step_index.push_back({j.step, journal_len});
        {
            std::lock_guard<std::mutex> g(m);
            journal_len += head.size() + j.bytes.size();
            inflight.clear();
            insert_all(*journal_refs, j.refs);
            for (Hash128 h : j.refs) unrecorded.erase(h);
        }
        if (marked) mark = now;
        written = j.step;
        if ((j.sync || !cfg.sync_every) && on_durable) on_durable(written);
        return true;
    }

    void rotate(const Job& j) {
        if (!open_journal(j.step, 0)) return;
        std::lock_guard<std::mutex> g(m);
        snapshots.push_back(j.step);
        work.notify_all();
    }

    void run_job(Job& j) {
        if (halted()) return;
        switch (j.kind) {
        case Kind::Payload: return write_payload(j);
        case Kind::Record:
        case Kind::Rotate: return order(j);
        case Kind::Recheck: return recheck(j);
        case Kind::Sync:
            if (!packs->sync()) return fail("cannot flush the payload packs", packs->error);
            if (journal >= 0 && fsync(journal) != 0) return fail("cannot flush the journal", errno);
            if (on_durable && written) on_durable(written);
            return;
        }
    }

    // A record still waiting for a payload to go back into a pack.
    bool holding() {
        std::lock_guard<std::mutex> g(m);
        return !held.empty() && !stopped;
    }

    // Payloads written but not yet named, named by the open journal, or by records written while collecting, are kept.
    bool protected_payload(Hash128 h) {
        std::lock_guard<std::mutex> g(m);
        return recent.count(h) || unrecorded.count(h) || journal_refs->count(h) ||
               std::any_of(rotated_refs.begin(), rotated_refs.end(), [&](const auto& r) { return r->count(h) != 0; });
    }

    // Rewrites packs of payloads nothing on disk names; records written meanwhile protect theirs.
    void collect() {
        uint64_t cut_start, epoch;
        size_t cut_len;
        bool open_listed;
        {
            std::lock_guard<std::mutex> g(m);
            if (history_busy) return;
            collecting = true;
            epoch = history_epoch;
            recent.clear();
            insert_all(recent, inflight);
            cut_start = journal_start;
            cut_len = journal_len;
            open_listed = journal_listed;
        }
        if (auto marked = referenced_payloads(dir, *packs, cut_start, cut_len, open_listed)) {
            auto keep = [&](Hash128 h) { return marked->count(h) || protected_payload(h); };
            Packs::Collected c = packs->collect(keep, [&](const std::vector<Hash128>& dropped, const std::function<void()>& swap) {
                {
                    std::lock_guard<std::mutex> g(m);
                    if (history_busy || history_epoch != epoch) return false;
                    if (std::any_of(dropped.begin(), dropped.end(), [&](Hash128 h) { return recent.count(h) || unrecorded.count(h); })) return false;
                    swap();
                }
                mark_dropped(dropped);
                return true;
            });
            if (c.error) fail("cannot collect payloads", c.error);
            if (!c.damaged.empty()) set_aside(c);
        }
        std::vector<std::unique_ptr<RefSet>> rotated;
        std::lock_guard<std::mutex> g(m);
        collecting = false;
        recent.clear();
        rotated.swap(rotated_refs);
    }

    // Tells the step thread what was dropped a slice at a time, so it never waits on one long hold.
    void mark_dropped(const std::vector<Hash128>& dropped) {
        constexpr size_t kSlice = 4096;
        for (size_t at = 0; at < dropped.size(); at += kSlice) {
            std::lock_guard<std::mutex> g(m);
            removed.insert(removed.end(), dropped.begin() + long(at), dropped.begin() + long(std::min(dropped.size(), at + kSlice)));
        }
    }

    // Takes every waiting job at once: payloads first, made durable together, then records, which may name them.
    void writer_loop() {
        for (;;) {
            std::deque<Job> batch;
            {
                std::unique_lock<std::mutex> g(m);
                work.wait(g, [&] { return stop || !jobs.empty(); });
                if (jobs.empty()) return;
                batch.swap(jobs);
            }
            bool appended = false;
            for (Job& j : batch)
                if (j.kind == Kind::Payload) run_job(j), appended = true;
            if (appended && !halted() && !packs->sync()) fail("cannot flush the payload packs", packs->error);
            for (Job& j : batch)
                if (j.kind != Kind::Payload) run_job(j);
            asked.settle(kSettleBuckets);
            lost.settle(kSettleBuckets);
            std::lock_guard<std::mutex> g(m);
            recent.settle(kSettleBuckets);
            unrecorded.settle(kSettleBuckets);
            journal_refs->settle(kSettleBuckets);
            done += batch.size();
            idle.notify_all();
        }
    }

    // Builds snapshot `step` from the files, drops old history, then collects payloads.
    void compactor_loop() {
        for (;;) {
            uint64_t step;
            {
                std::unique_lock<std::mutex> g(m);
                work.wait(g, [&] { return stop || !snapshots.empty(); });
                if (snapshots.empty()) return;
                step = snapshots.front();
                snapshots.pop_front();
                compacting = true;
            }
            Loaded l = load_until(dir, step, [] { return World::create(0); });
            std::vector<Hash128> refs;
            if (l.world && l.step == step && !write_snapshot(dir, step, encode_snapshot(l.world->store(), board, step, nullptr, *packs, refs), refs)) {
                fail("cannot write a snapshot", errno);
            } else if (l.world && l.step == step) {
                std::vector<uint64_t> snaps = snapshots_in(dir);
                while (snaps.size() > size_t(cfg.keep_snapshots) + 1) {
                    remove_with_refs(snap_path(dir, snaps.front()));
                    snaps.erase(snaps.begin());
                }
                for (uint64_t start : journals_in(dir))
                    if (start < snaps.front()) remove_with_refs(journal_path(dir, start));
                l.world.reset();
                collect();
            }
            std::lock_guard<std::mutex> g(m);
            compacting = false;
            idle.notify_all();
        }
    }
};

Saver::Saver(World& w, std::string dir, uint64_t board_id, Config config, Journals read)
    : w_(w), dir_(std::move(dir)), board_(board_id), cfg_(config), disk_(std::make_unique<Disk>()) {
    make_dir(dir_);
    make_dir(dir_ + "/payloads");
    make_dir(dir_ + kRefsDir);
    if (!w_.follows_registry()) w_.component<NotSaved>(Storage::Sparse, kTypeNoSave);
    bind_types();
    Store& s = w_.store();
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r) {
            Id id = s.tables[ti].ids[r];
            if (s.has(id, t_notsaved_)) unsaved_.set(id, true);
        }
    journal_step_ = last_sync_ = s.step;
    disk_->dir = dir_;
    disk_->board = board_;
    disk_->cfg = cfg_;
    disk_->world = &w_;
    if (disk_->lock_board()) open_history(read);
    else disk_->packs = Packs::view(dir_);
    // A journal carried on from before counts toward its size from where it ends.
    journal_bytes_ = disk_->journal_len;
    w_.set_durable_step(s.step);
    disk_->on_durable = [w = &w_](uint64_t step) { w->set_durable_step(step); };
    disk_->writer = std::thread([d = disk_.get()] { d->writer_loop(); });
    disk_->compactor = std::thread([d = disk_.get()] { d->compactor_loop(); });
    library_system(w_, "dv.save", [this](World& w) { publish(w.step_changes(), w.step_ops()); });
}

// Under the board's lock: the crash check, the packs readied for writing, then the history.
void Saver::open_history(const Journals& read) {
    Store& s = w_.store();
    // After a crash, numbers used since the last save are skipped, the skip saved first.
    bool crashed = !snapshots_in(dir_).empty() && access(clean_path(dir_).c_str(), F_OK) != 0;
    // A machine skips every device's numbers, the main node only its own.
    if (crashed)
        for (size_t d = 0; d < s.next_counters.n; ++d)
            if (w_.follows_registry() || d == s.device) s.set_next_counter(uint16_t(d), s.next_counters[d] + kCrashGap);
    ::unlink(clean_path(dir_).c_str());
    Journals journals;
    for (uint64_t start : journals_in(dir_)) {
        const std::string path = journal_path(dir_, start);
        const auto at = read.find(start);
        struct stat now {};
        const bool same = at != read.end() && stat(path.c_str(), &now) == 0 && size_t(now.st_size) == at->second.size;
        journals[start] = same ? at->second : read_journal(path);
    }
    disk_->packs = Packs::open(dir_, cfg_.packs, journal_mark(journals));
    for (const std::string& note : disk_->packs->notes) w_.report("save: %s", note.c_str());
    if (disk_->packs->error) disk_->fail("cannot open the payload packs", disk_->packs->error);
    if (!disk_->halted()) continue_history(crashed, !disk_->packs->set_aside.empty(), std::move(journals));
}

// Continues the saved history from this world's step, cutting what is past it or torn.
void Saver::continue_history(bool crashed, bool damaged, Journals journals) {
    Store& s = w_.store();
    // Journals that start after this world's step belong to a history it never reached, such as one past a gap.
    for (auto at = journals.upper_bound(s.step); at != journals.end(); at = journals.erase(at)) remove_with_refs(journal_path(dir_, at->first));
    // A history not reaching this step exactly, or with damaged payloads, starts again from a snapshot.
    const std::vector<uint64_t> snaps = snapshots_in(dir_);
    if (crashed || damaged || snaps.empty() || saved_through(snaps.back(), journals) != s.step) {
        // What this snapshot holds, the next record does not write again.
        types_written_ = s.type_count();
        revision_written_ = s.registry_revision;
        saved_next_.assign(s.next_counters.begin(), s.next_counters.end());
        std::vector<Hash128> refs;
        std::vector<std::byte> snapshot = encode_snapshot(s, board_, s.step, [this](Id id) { return saved_element(id); }, *disk_->packs, refs);
        // The payloads it names are made durable first; a damaged one is written again from memory.
        for (Hash128 named : std::vector(refs))
            for_each_named(w_.payloads(), named, [&](Hash128 h) {
                store_payload(h);
                refs.push_back(h);
            });
        if (damaged) awaited_.for_each([&](Hash128 h) { report_lost(h, "is named but reads from no pack and is not held; lost"); });
        for (Disk::Job& j : disk_->jobs) disk_->run_job(j);
        disk_->jobs.clear();
        disk_->enqueued = disk_->done = 0;
        if (!disk_->halted() && !disk_->packs->sync()) disk_->fail("cannot flush the payload packs", disk_->packs->error);
        if (disk_->halted()) return;
        if (!write_snapshot(dir_, s.step, snapshot, refs)) return disk_->fail("cannot write a snapshot", errno);
    }
    for (const auto& [start, read] : journals) {
        const std::string path = journal_path(dir_, start);
        if (read.whole && read.size > read.whole && truncate(path.c_str(), off_t(read.whole)) != 0) w_.report("save: cannot cut the torn end off %s", path.c_str());
    }
    disk_->open_journal(s.step, journals[s.step].whole);
}

Saver::~Saver() {
    w_.remove_system("dv.save");
    // A clean stop writes what the save rate still held, as one more record of the last step.
    if (!held_.empty() && saving()) record(w_.store().step, {}, {}, true);
    flush();
    {
        std::lock_guard<std::mutex> g(disk_->m);
        disk_->stop = true;
        disk_->work.notify_all();
    }
    disk_->writer.join();
    disk_->compactor.join();
    disk_->close_journal();
    if (!disk_->halted()) write_file(clean_path(dir_), nullptr, 0);
    if (disk_->lock >= 0) ::close(disk_->lock);
    w_.set_durable_step(~uint64_t(0));
}

// Payloads a waiting record names are written back meanwhile, so nothing handed over stays waiting.
void Saver::flush() {
    for (;;) {
        disk_->push(Disk::Job{Disk::Kind::Sync});
        {
            std::unique_lock<std::mutex> g(disk_->m);
            disk_->idle.wait(g, [&] { return disk_->done == disk_->enqueued && !disk_->compacting && disk_->snapshots.empty(); });
        }
        if (!disk_->holding()) return;
        take_disk_news();
    }
}

bool Saver::saved_element(Id id) const { return !unsaved_.has(id); }

bool Saver::saving() const { return !disk_->halted(); }

// Presence and NotSaved are found again each step, since an iPad binds them only once it joins.
void Saver::bind_types() {
    t_notsaved_ = w_.type<save::NotSaved>();
}

// The payload h replaced, when it was stored and is a prefix of h: h can be kept as only its new bytes.
void Saver::extension_base(Hash128 h, const PayloadBytes& data, Hash128& base, size_t& base_len) {
    Hash128 prev = w_.payloads().previous(h);
    const auto* b = prev && stored_.count(prev) ? w_.payloads().get(prev) : nullptr;
    if (!b || b->size() > data.size() || !std::equal(b->begin(), b->end(), data.begin())) return;
    base = prev;
    base_len = b->size();
}

// Queues the payload for its pack unless on disk; one named before it arrived is stored on arrival.
void Saver::store_payload(Hash128 h) {
    if (!h || stored_.count(h)) return;
    if (disk_->packs->has(h)) {
        stored_.insert(h);
        return;
    }
    auto data = w_.payloads().share(h);
    if (!data) {
        awaited_.insert(h);
        return;
    }
    awaited_.erase(h);
    Disk::Job j{Disk::Kind::Payload};
    j.hash = h;
    extension_base(h, *data, j.base, j.base_len);
    j.payload = std::move(data);
    disk_->push(std::move(j));
    stored_.insert(h);
}

// Collection's news; dropped payloads are forgotten a bounded number a step.
void Saver::take_disk_news() {
    constexpr size_t kForgetPerStep = 8192;
    std::vector<Hash128> removed, resend, damaged;
    std::vector<std::string> reports;
    {
        std::lock_guard<std::mutex> g(disk_->m);
        size_t n = std::min(disk_->removed.size(), kForgetPerStep);
        removed.assign(disk_->removed.end() - long(n), disk_->removed.end());
        disk_->removed.resize(disk_->removed.size() - n);
        resend.swap(disk_->resend);
        damaged.swap(disk_->damaged);
        reports.swap(disk_->reports);
    }
    for (const std::string& r : reports) w_.report("%s", r.c_str());
    for (Hash128 h : removed) stored_.erase(h);
    if (resend.empty() && damaged.empty()) return;
    write_again(resend, "was collected while still in use and is no longer held");
    write_again(damaged, "fails its check on disk and is not held; lost");
    Disk::Job check{Disk::Kind::Recheck};
    check.refs = std::move(resend);
    check.refs.insert(check.refs.end(), damaged.begin(), damaged.end());
    disk_->push(std::move(check));
}

// Payloads no pack holds any more are written again from memory; the writer's recheck marks the rest lost.
void Saver::write_again(const std::vector<Hash128>& hashes, const char* why) {
    for (Hash128 h : hashes) {
        stored_.erase(h);
        store_payload(h);
        if (!stored_.count(h)) report_lost(h, why);
    }
}

void Saver::report_lost(Hash128 h, const char* why) { w_.report("save: payload %016llx%016llx %s", (unsigned long long)h.hi, (unsigned long long)h.lo, why); }

void Saver::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    take_disk_news();
    bind_types();
    std::vector<Hash128> histories;
    if (!awaited_.empty()) {
        std::vector<Hash128> arrived;
        awaited_.for_each([&](Hash128 h) {
            if (w_.payloads().has(h) || !w_.payloads().refs(h)) arrived.push_back(h);
        });
        for (Hash128 h : arrived) {
            awaited_.erase(h);
            if (!w_.payloads().refs(h)) continue;
            const PayloadBytes* bytes = w_.payloads().get(h);
            if (bytes && history_chain::decode(*bytes)) histories.push_back(h);
            else for_each_named(w_.payloads(), h, [&](Hash128 named) { store_payload(named); });
        }
    }
    stored_.settle(kSettleBuckets);
    awaited_.settle(kSettleBuckets);
    record(w_.store().step + 1, changes, ops, false, histories);
}

// Steps between saves of t's values while they change; 0 or 1 saves every change.
uint64_t Saver::interval_of(TypeId t) {
    if (cfg_.save_every.empty()) return 0;
    const Store& s = w_.store();
    while (every_.size() < s.type_count()) {
        auto it = cfg_.save_every.find(std::string(s.type(TypeId(every_.size())).name.view()));
        every_.push_back(it == cfg_.save_every.end() ? 0 : it->second);
    }
    return t < every_.size() ? every_[t] : 0;
}

// The node's own changes to a rated component wait; first values, and an iPad's changes it waits to see on disk, never do.
bool Saver::hold(const Change& c, uint64_t label, bool first) {
    HeldKey k{c.id, c.type};
    if (first || c.author.device != w_.store().device || interval_of(c.type) <= 1) {
        if (!held_.empty()) held_.erase(k);
        return false;
    }
    auto [it, added] = held_.try_emplace(k, Held{c.author, label, label});
    if (!added) {
        it->second.author = c.author;
        it->second.changed = label;
    }
    return true;
}

// Held values go out once their interval passes, in the step after they settle, or all at once at a clean stop.
void Saver::release_held(uint64_t label, bool all, const std::function<void(Id, TypeId, Author)>& write_set) {
    const Store& s = w_.store();
    for (auto it = held_.begin(); it != held_.end();) {
        const auto& [k, h] = *it;
        if (!all && h.changed == label && label - h.since < interval_of(k.type)) {
            ++it;
            continue;
        }
        if (s.alive(k.id) && !unsaved_.has(k.id)) write_set(k.id, k.type, h.author);
        it = held_.erase(it);
    }
}

// One step's record; the last, at a clean stop, carries what the save rate still held, labelled with the last step.
void Saver::record(uint64_t label, std::span<const Change> changes, std::span<const LoggedOp> ops, bool last, std::span<const Hash128> arrived_histories) {
    Store& s = w_.store();
    Writer rec;
    rec.u64(label);
    std::vector<TypeId> types;
    for (TypeId t = 0; t < s.type_count(); ++t)
        if (t >= types_written_ || s.type(t).revision > revision_written_) types.push_back(t);
    rec.u32(uint32_t(types.size()));
    for (TypeId t : types) sync::write_typedef(s, t, rec);
    types_written_ = s.type_count();
    revision_written_ = s.registry_revision;

    size_t ncounters_at = rec.mark_u32();
    uint32_t ncounters = 0;
    if (saved_next_.size() < s.next_counters.n) saved_next_.resize(s.next_counters.n, 0);
    for (size_t d = 0; d < s.next_counters.n; ++d)
        if (s.next_counters[d] != saved_next_[d]) {
            rec.u16(uint16_t(d));
            rec.u64(s.next_counters[d]);
            saved_next_[d] = s.next_counters[d];
            ++ncounters;
        }
    rec.patch_u32(ncounters_at, ncounters);
    rec.u32(s.next_device);

    size_t nops_at = rec.mark_u32();
    uint32_t nops = 0;
    auto unsaved_now = [&](Id id) { return s.has(id, t_notsaved_); };
    auto write_create = [&](Id id, Id parent, Author a, const std::vector<TypeId>& types) {
        rec.u8(uint8_t(Op::Create));
        rec.id(id);
        put_author(rec, a);
        rec.id(parent);
        rec.u32(uint32_t(types.size()));
        for (TypeId t : types) rec.u32(t);
        ++nops;
    };
    std::vector<std::pair<Id, Author>> recreated;
    // Components that get their first value this step, which the save rate never holds.
    bool rated = !cfg_.save_every.empty();
    std::unordered_set<uint64_t> born;
    std::unordered_set<HeldKey, HeldKeyHash> added;
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        Id id = op.id;
        bool was_unsaved = unsaved_.has(id);
        if (rated && op.op == Op::Create) born.insert(id.v);
        if (rated && op.op == Op::Add) added.insert({id, op.type});
        switch (op.op) {
        case Op::Create: {
            if (s.alive(id) && unsaved_now(id)) {
                unsaved_.set(id, true);
                continue;
            }
            std::vector<TypeId> types;
            if (op.type < s.tables.n)
                for (uint32_t i = 0; i < s.tables[op.type].ntypes; ++i)
                    if (saved_type(s, s.tables[op.type].types[i])) types.push_back(s.tables[op.type].types[i]);
            write_create(id, op.other, lo.author, types);
            continue;
        }
        case Op::Destroy:
            unsaved_.set(id, false);
            if (was_unsaved) continue;
            break;
        case Op::Add:
        case Op::Remove:
            if (op.type == t_notsaved_) {
                bool now = s.alive(id) && unsaved_now(id);
                if (now && !was_unsaved) {
                    unsaved_.set(id, true);
                    rec.u8(uint8_t(Op::Destroy));
                    rec.id(id);
                    put_author(rec, lo.author);
                    ++nops;
                } else if (!now && was_unsaved && s.alive(id)) {
                    unsaved_.set(id, false);
                    write_create(id, s.parent(id), lo.author, saved_types_of(s, id));
                    recreated.push_back({id, lo.author});
                }
                continue;
            }
            if (was_unsaved || !saved_type(s, op.type)) continue;
            break;
        case Op::Parent:
            if (was_unsaved) continue;
            break;
        }
        rec.u8(uint8_t(op.op));
        rec.id(id);
        put_author(rec, lo.author);
        if (op.op == Op::Parent) rec.id(op.other);
        else if (op.op == Op::Add || op.op == Op::Remove) rec.u32(op.type);
        ++nops;
    }
    rec.patch_u32(nops_at, nops);

    size_t nsets_at = rec.mark_u32();
    uint32_t nsets = 0;
    std::vector<Hash128> refs, unheld;
    std::vector<std::pair<Hash128, Hash128>> histories;
    auto write_payload = [&](Hash128 h) {
        store_payload(h);
        refs.push_back(h);
        if (awaited_.count(h)) unheld.push_back(h);
    };
    for (Hash128 h : arrived_histories) {
        const PayloadBytes* bytes = w_.payloads().get(h);
        const auto entry = bytes ? history_chain::decode(*bytes) : std::nullopt;
        if (!entry) continue;
        write_payload(h);
        if (entry->previous) write_payload(entry->previous);
        histories.emplace_back(h, entry->previous);
    }
    Marked seen;
    auto write_set = [&](Id id, TypeId t, Author a) {
        const void* v = s.get(id, t);
        if (!v || !s.meta[t].size) return;
        rec.id(id);
        rec.u32(t);
        put_author(rec, a);
        rec.bytes(v, s.meta[t].size);
        for_each_hash(s, id, t, [&](Hash128 h) {
            // Looked into once, however many entities name it.
            if (!seen.insert(h).second) return;
            const PayloadBytes* bytes = w_.payloads().get(h);
            const auto entry = bytes ? history_chain::decode(*bytes) : std::nullopt;
            if (entry) {
                write_payload(h);
                if (entry->previous) write_payload(entry->previous);
                histories.emplace_back(h, entry->previous);
            } else for_each_named(w_.payloads(), h, write_payload);
        });
        ++nsets;
    };
    for (const Change& c : changes) {
        if (!s.alive(c.id) || unsaved_.has(c.id) || !saved_type(s, c.type)) continue;
        if (rated && hold(c, label, born.count(c.id.v) || added.count({c.id, c.type}))) continue;
        write_set(c.id, c.type, c.author);
    }
    for (auto [id, a] : recreated)
        for (TypeId t : saved_types_of(s, id)) write_set(id, t, a);
    if (!held_.empty()) release_held(label, last, write_set);
    rec.patch_u32(nsets_at, nsets);

    Disk::Job j{Disk::Kind::Record};
    j.step = label;
    j.bytes = std::move(rec.buf());
    j.refs = std::move(refs);
    j.unheld = std::move(unheld);
    j.histories = std::move(histories);
    j.sync = last || (cfg_.sync_every && label - last_sync_ >= cfg_.sync_every);
    if (j.sync) last_sync_ = label;
    journal_bytes_ += j.bytes.size();
    disk_->push(std::move(j));
    if (last) return;
    // A snapshot every so many steps, or sooner once the journal reaches its set size.
    bool due = cfg_.snapshot_every && label - journal_step_ >= cfg_.snapshot_every;
    bool full = cfg_.snapshot_bytes && journal_bytes_ >= cfg_.snapshot_bytes;
    if (due || full) {
        Disk::Job r{Disk::Kind::Rotate};
        r.step = label;
        disk_->push(std::move(r));
        journal_step_ = label;
        journal_bytes_ = 0;
    }
    // Made durable behind this record, never waited for here; the durable step follows.
    if (w_.take_durable_need()) disk_->push(Disk::Job{Disk::Kind::Sync});
}

Loaded load(const std::string& dir, size_t reserve) {
    return load_until(dir, UINT64_MAX, [reserve] { return World::create(0, reserve); });
}

Loaded load(const std::string& dir, const std::function<std::unique_ptr<World>()>& make_world) { return load_until(dir, UINT64_MAX, make_world); }

// Only journals reaching from..to are read, each from its last indexed record not past from.
void history(const std::string& dir, uint64_t from, uint64_t to, const std::function<void(const Record&)>& f) {
    std::vector<uint64_t> starts = journals_in(dir);
    for (size_t k = 0; k < starts.size(); ++k) {
        bool ends_before = k + 1 < starts.size() && starts[k + 1] < from;
        if (ends_before || starts[k] > to) continue;
        std::string path = journal_path(dir, starts[k]);
        struct stat st {};
        uint64_t at = seek_offset(path, from);
        // An index past a journal cut back since is not used.
        if (stat(path.c_str(), &st) != 0 || at >= uint64_t(st.st_size)) at = 0;
        each_record_from(path, at, [&](const Record& rec) {
            if (rec.step >= from && rec.step <= to) f(rec);
        });
    }
}

std::function<bool(Hash128, std::vector<std::byte>&)> payload_reader(const std::string& dir) {
    return [packs = Packs::view(dir)](Hash128 h, std::vector<std::byte>& out) { return packs->get(h, out); };
}

} // namespace dv::save
