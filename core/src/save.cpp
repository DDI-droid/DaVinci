#include "davinci/save.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>

namespace dv::save {

namespace {

constexpr uint32_t kSnapMagic = 0x31535644;  // "DVS1"
constexpr uint32_t kJournalMagic = 0x314A5644;  // "DVJ1"
constexpr uint32_t kVersion = 1;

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

std::string payload_path(const std::string& dir, Hash128 h) {
    char name[80];
    std::snprintf(name, sizeof(name), "/payloads/%016" PRIx64 "%016" PRIx64, h.hi, h.lo);
    return dir + name;
}

void make_dir(const std::string& p) { mkdir(p.c_str(), 0755); }

void sync_data(int fd) {
#if defined(__APPLE__)
    fsync(fd);
#else
    fdatasync(fd);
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

bool read_file(const std::string& path, std::vector<std::byte>& out) {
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
std::vector<uint64_t> list_steps(const std::string& dir, const char* prefix) {
    std::vector<uint64_t> steps;
    DIR* d = opendir(dir.c_str());
    if (!d) return steps;
    size_t plen = std::strlen(prefix);
    while (dirent* e = readdir(d))
        if (!std::strncmp(e->d_name, prefix, plen)) steps.push_back(std::strtoull(e->d_name + plen, nullptr, 10));
    closedir(d);
    std::sort(steps.begin(), steps.end());
    return steps;
}

bool saved_type(const Store& s, TypeId t) { return t < s.type_count() && !(s.type(t).flags & kTypeNoSave); }

// Element as saved: id, parent, then every component except NoSave types.
void encode_saved(World& w, Id id, Writer& out) {
    Store& s = w.store();
    out.id(id);
    out.id(s.parent(id));
    size_t at = out.mark_u32();
    uint32_t n = 0;
    Loc* l = s.loc(id);
    std::vector<TypeId> types(s.tables[l->table].types, s.tables[l->table].types + s.tables[l->table].ntypes);
    if (s.link(id)->nsparse)
        for (size_t pi = 0; pi < s.pools.n; ++pi)
            if (s.pool_get(s.pools[pi], id)) types.push_back(s.pools[pi].type);
    std::sort(types.begin(), types.end());
    for (TypeId t : types) {
        if (!saved_type(s, t)) continue;
        out.u32(t);
        out.bytes(s.get(id, t), s.meta[t].size);
        ++n;
    }
    out.patch_u32(at, n);
}

void apply_saved(Store& s, Reader& r) {
    Id id = r.id(), parent = r.id();
    uint32_t n = r.u32();
    if (r.failed() || !id) return;
    if (!s.alive(id)) s.create_with_id(id, s.alive(parent) ? parent : Id{});
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        TypeId t = r.u32();
        auto [p, size] = r.bytes();
        if (t < s.meta.n && size == s.meta[t].size) s.add(id, t, size ? p : nullptr);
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

bool parse_record(Reader& r, Record& rec) {
    rec = Record{};
    rec.step = r.u64();
    uint32_t ntypes = r.u32();
    for (uint32_t i = 0; i < ntypes && !r.failed(); ++i) {
        TypeId id;
        rec.types.push_back(sync::read_typedef(r, id));
        rec.type_ids.push_back(id);
    }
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

// Calls f for each complete record of a journal file; a torn record at the end (a crash mid-write) is ignored.
void each_record(const std::string& path, const std::function<void(const Record&)>& f) {
    std::vector<std::byte> data;
    if (!read_file(path, data)) return;
    Reader r(data);
    if (r.u32() != kJournalMagic || r.u32() != kVersion) return;
    r.u64();
    r.u64();
    while (r.left() >= 4) {
        uint32_t len = r.u32();
        const std::byte* p = r.raw(len);
        if (!p) break;
        Reader rr(p, len);
        Record rec;
        if (!parse_record(rr, rec)) break;
        f(rec);
    }
}

} // namespace

Saver::Saver(World& w, std::string dir, uint64_t board_id, Config config, Payloads* payloads)
    : w_(w), dir_(std::move(dir)), board_(board_id), cfg_(config), payloads_(payloads) {
    make_dir(dir_);
    make_dir(dir_ + "/payloads");
    t_transient_ = w_.type<Transient>();
    t_notsaved_ = w_.component<NotSaved>(Storage::Sparse, kTypeNoSave);
    Store& s = w_.store();
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r) {
            Id id = s.tables[ti].ids[r];
            if (s.has(id, t_transient_) || s.has(id, t_notsaved_)) unsaved_.set(id, true);
        }
    snapshot_now();
    hook_ = w_.on_publish([this](World&, std::span<const Change> c, std::span<const LoggedOp> o) { publish(c, o); });
}

Saver::~Saver() {
    w_.remove_hook(hook_);
    flush();
    if (journal_ >= 0) ::close(journal_);
}

bool Saver::saved_element(Id id) const { return !unsaved_.has(id); }

void Saver::store_payloads(Id id, TypeId t) {
    if (!payloads_) return;
    for_each_hash(w_.store(), id, t, [&](Hash128 h) {
        if (stored_.count(h)) return;
        std::string path = payload_path(dir_, h);
        if (access(path.c_str(), F_OK) == 0) {
            stored_.insert(h);
            return;
        }
        const auto* data = payloads_->get(h);
        if (!data) return;
        std::string tmp = path + ".tmp";
        int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) return;
        bool ok = write_all(fd, data->data(), data->size());
        ::close(fd);
        if (ok && ::rename(tmp.c_str(), path.c_str()) == 0) stored_.insert(h);
    });
}

void Saver::snapshot_now() {
    Store& s = w_.store();
    uint64_t step = s.step;
    Writer out;
    out.u32(kSnapMagic);
    out.u32(kVersion);
    out.u64(board_);
    out.u64(step);
    out.u32(uint32_t(s.type_count()));
    for (TypeId t = 0; t < s.type_count(); ++t) sync::write_typedef(s, t, out);
    size_t count_at = out.size();
    out.u64(0);
    uint64_t n = 0;
    std::vector<Id> stack;
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r)
            if (!s.parent(s.tables[ti].ids[r])) stack.push_back(s.tables[ti].ids[r]);
    // Saved children of an unsaved element are kept as roots, which is also what replaying the journal gives.
    while (!stack.empty()) {
        Id id = stack.back();
        stack.pop_back();
        if (!saved_element(id)) {
            for (Id c : s.kids(id)) stack.push_back(c);
            continue;
        }
        encode_saved(w_, id, out);
        ++n;
        for (Id c : s.kids(id)) stack.push_back(c);
        Loc* l = s.loc(id);
        for (uint32_t i = 0; i < s.tables[l->table].ntypes; ++i) store_payloads(id, s.tables[l->table].types[i]);
    }
    std::memcpy(out.buf().data() + count_at, &n, sizeof(n));
    std::string path = snap_path(dir_, step), tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    DV_CHECK(fd >= 0, "save: cannot write %s (%s)", tmp.c_str(), strerror(errno));
    DV_CHECK(write_all(fd, out.buf().data(), out.size()), "save: write failed for %s", tmp.c_str());
    fsync(fd);
    ::close(fd);
    ::rename(tmp.c_str(), path.c_str());
    types_written_ = s.type_count();
    open_journal(step);
    std::vector<uint64_t> snaps = list_steps(dir_, "snap-");
    while (snaps.size() > size_t(cfg_.keep_snapshots) + 1) {
        ::unlink(snap_path(dir_, snaps.front()).c_str());
        ::unlink(journal_path(dir_, snaps.front()).c_str());
        snaps.erase(snaps.begin());
    }
}

void Saver::open_journal(uint64_t step) {
    if (journal_ >= 0) {
        fsync(journal_);
        ::close(journal_);
    }
    std::string path = journal_path(dir_, step);
    journal_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    DV_CHECK(journal_ >= 0, "save: cannot open %s (%s)", path.c_str(), strerror(errno));
    Writer h;
    h.u32(kJournalMagic);
    h.u32(kVersion);
    h.u64(board_);
    h.u64(step);
    write_all(journal_, h.buf().data(), h.size());
    journal_step_ = step;
}

void Saver::flush() {
    if (journal_ >= 0) fsync(journal_);
}

void Saver::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    Store& s = w_.store();
    uint64_t label = s.step + 1;
    Writer rec;
    rec.u64(label);
    size_t ntypes = s.type_count() - types_written_;
    rec.u32(uint32_t(ntypes));
    for (TypeId t = TypeId(types_written_); t < s.type_count(); ++t) sync::write_typedef(s, t, rec);
    types_written_ = s.type_count();

    size_t nops_at = rec.mark_u32();
    uint32_t nops = 0;
    auto unsaved_now = [&](Id id) { return s.has(id, t_transient_) || s.has(id, t_notsaved_); };
    auto write_create = [&](Id id, Id parent, Author a) {
        rec.u8(uint8_t(Op::Create));
        rec.id(id);
        put_author(rec, a);
        rec.id(parent);
        Loc* l = s.loc(id);
        std::vector<TypeId> types;
        for (uint32_t i = 0; i < s.tables[l->table].ntypes; ++i)
            if (saved_type(s, s.tables[l->table].types[i])) types.push_back(s.tables[l->table].types[i]);
        if (s.link(id)->nsparse)
            for (size_t pi = 0; pi < s.pools.n; ++pi)
                if (s.pool_get(s.pools[pi], id) && saved_type(s, s.pools[pi].type)) types.push_back(s.pools[pi].type);
        rec.u32(uint32_t(types.size()));
        for (TypeId t : types) rec.u32(t);
        ++nops;
    };
    std::vector<std::pair<Id, Author>> recreated;
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        Id id = op.id;
        bool was_unsaved = unsaved_.has(id);
        switch (op.op) {
        case Op::Create:
            if (s.alive(id) && unsaved_now(id)) {
                unsaved_.set(id, true);
                continue;
            }
            rec.u8(uint8_t(Op::Create));
            rec.id(id);
            put_author(rec, lo.author);
            rec.id(op.other);
            {
                std::vector<TypeId> types;
                if (op.type < s.tables.n)
                    for (uint32_t i = 0; i < s.tables[op.type].ntypes; ++i)
                        if (saved_type(s, s.tables[op.type].types[i])) types.push_back(s.tables[op.type].types[i]);
                rec.u32(uint32_t(types.size()));
                for (TypeId t : types) rec.u32(t);
            }
            ++nops;
            continue;
        case Op::Destroy:
            unsaved_.set(id, false);
            if (was_unsaved) continue;
            break;
        case Op::Add:
        case Op::Remove:
            if (op.type == t_transient_ || op.type == t_notsaved_) {
                bool now = s.alive(id) && unsaved_now(id);
                if (now && !was_unsaved) {
                    // Becoming unsaved: as far as the saved board knows, it is gone.
                    unsaved_.set(id, true);
                    rec.u8(uint8_t(Op::Destroy));
                    rec.id(id);
                    put_author(rec, lo.author);
                    ++nops;
                } else if (!now && was_unsaved && s.alive(id)) {
                    unsaved_.set(id, false);
                    write_create(id, s.parent(id), lo.author);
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
    auto write_set = [&](Id id, TypeId t, Author a) {
        const void* v = s.get(id, t);
        if (!v || !s.meta[t].size) return;
        rec.id(id);
        rec.u32(t);
        put_author(rec, a);
        rec.bytes(v, s.meta[t].size);
        store_payloads(id, t);
        ++nsets;
    };
    for (const Change& c : changes) {
        if (!s.alive(c.id) || unsaved_.has(c.id) || !saved_type(s, c.type)) continue;
        write_set(c.id, c.type, c.author);
    }
    for (auto [id, a] : recreated)
        sync::each_component(w_, id, Id{}, [&](TypeId t, const void*, size_t) {
            if (saved_type(s, t)) write_set(id, t, a);
        });
    rec.patch_u32(nsets_at, nsets);

    uint32_t len = uint32_t(rec.size());
    write_all(journal_, &len, sizeof(len));
    write_all(journal_, rec.buf().data(), rec.size());
    if (cfg_.sync_every && label - last_sync_ >= cfg_.sync_every) {
        sync_data(journal_);
        last_sync_ = label;
    }
    if (cfg_.snapshot_every && label - journal_step_ >= cfg_.snapshot_every) {
        s.step = label;
        snapshot_now();
        s.step = label - 1;
    }
}

Loaded load(const std::string& dir, size_t reserve) {
    Loaded out;
    std::vector<uint64_t> snaps = list_steps(dir, "snap-");
    if (snaps.empty()) return out;
    std::vector<std::byte> data;
    DV_CHECK(read_file(snap_path(dir, snaps.back()), data), "load: cannot read the snapshot in %s", dir.c_str());
    Reader r(data);
    DV_CHECK(r.u32() == kSnapMagic && r.u32() == kVersion, "load: %s holds no DaVinci snapshot", dir.c_str());
    out.board_id = r.u64();
    out.step = r.u64();
    out.world = World::create(0, reserve);
    Store& s = out.world->store();
    uint32_t ntypes = r.u32();
    for (uint32_t i = 0; i < ntypes && !r.failed(); ++i) {
        TypeId id;
        TypeDesc d = sync::read_typedef(r, id);
        DV_CHECK(s.register_type(d) == id, "load: type %s does not land on its saved number", d.name.c_str());
    }
    uint64_t n = r.u64();
    for (uint64_t i = 0; i < n && !r.failed(); ++i) apply_saved(s, r);
    s.step = out.step;
    each_record(journal_path(dir, snaps.back()), [&](const Record& rec) {
        if (rec.step <= out.step) return;
        for (size_t i = 0; i < rec.types.size(); ++i)
            DV_CHECK(s.register_type(rec.types[i]) == rec.type_ids[i], "load: type %s does not land on its saved number", rec.types[i].name.c_str());
        for (const Record::OpEntry& e : rec.ops) {
            switch (e.op) {
            case Op::Create:
                if (!s.alive(e.id)) s.create_with_id(e.id, s.alive(e.other) ? e.other : Id{});
                for (TypeId t : e.types) s.add(e.id, t, nullptr);
                break;
            case Op::Destroy: s.destroy(e.id); break;
            case Op::Parent: s.set_parent(e.id, s.alive(e.other) ? e.other : Id{}); break;
            case Op::Add:
                if (s.alive(e.id)) s.add(e.id, e.type, nullptr);
                break;
            case Op::Remove: s.remove(e.id, e.type); break;
            }
        }
        for (const Record::SetEntry& e : rec.sets)
            if (s.alive(e.id) && s.has(e.id, e.type) && e.value.size() == s.meta[e.type].size) s.add(e.id, e.type, e.value.data());
        s.step = rec.step;
        out.step = rec.step;
    });
    s.drain_changes([](Id, TypeId, const void*) {});
    s.drain_log([](const StructOp&) {});
    return out;
}

void history(const std::string& dir, uint64_t from, uint64_t to, const std::function<void(const Record&)>& f) {
    for (uint64_t start : list_steps(dir, "journal-"))
        each_record(journal_path(dir, start), [&](const Record& rec) {
            if (rec.step >= from && rec.step <= to) f(rec);
        });
}

bool load_payload(const std::string& dir, Hash128 h, std::vector<std::byte>& out) { return read_file(payload_path(dir, h), out); }

} // namespace dv::save
