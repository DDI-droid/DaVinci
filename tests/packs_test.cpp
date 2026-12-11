// Payloads on disk in pack files: records, extensions, sealing, torn tails, collection and reopening.
#include <doctest/doctest.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <filesystem>
#include <map>
#include <random>
#include <thread>

#include "davinci/bytes.hpp"
#include "davinci/packs.hpp"
#include "davinci/save.hpp"
#include "test_world.hpp"

namespace packtest {
struct Shape {
    dv::Hash128 outline;
};
} // namespace packtest

DV_FIELDS(packtest::Shape, outline)

using namespace dv;
using save::Packs;

namespace {

struct PackDir {
    std::string path;
    PackDir() {
        char tmpl[] = "/tmp/dvpacks-XXXXXX";
        path = mkdtemp(tmpl);
    }
    ~PackDir() { std::filesystem::remove_all(path); }
};

std::vector<std::byte> bytes_of(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<std::byte> out(n);
    for (std::byte& b : out) b = std::byte(rng());
    return out;
}

Hash128 hash_of(const std::vector<std::byte>& b) { return content_hash(b.data(), b.size()); }

bool reads_back(Packs& p, const std::vector<std::byte>& b) {
    std::vector<std::byte> got;
    return p.get(hash_of(b), got) && got == b;
}

std::vector<std::filesystem::path> packs_in(const std::string& dir) {
    std::vector<std::filesystem::path> out;
    for (auto& f : std::filesystem::directory_iterator(dir + "/payloads"))
        if (f.path().extension() == ".dvp") out.push_back(f.path());
    std::sort(out.begin(), out.end());
    return out;
}

// A payload grown in steps, each version the last plus more bytes.
std::vector<std::vector<std::byte>> versions(size_t count, size_t step, uint32_t seed) {
    std::vector<std::byte> all = bytes_of(count * step, seed);
    std::vector<std::vector<std::byte>> out;
    for (size_t k = 1; k <= count; ++k) out.emplace_back(all.begin(), all.begin() + long(k * step));
    return out;
}

// The board's payload files as a stop at this moment would leave them.
void copy_payloads(const std::string& from, const std::string& to) { std::filesystem::copy(from + "/payloads", to + "/payloads"); }

size_t unreadable(Packs& p, const std::vector<std::vector<std::byte>>& all) {
    size_t n = 0;
    for (auto& b : all) n += !reads_back(p, b);
    return n;
}

// A pack's header, then the first record's own header, then into its payload.
constexpr size_t kPackHeaderBytes = 16;
constexpr size_t kInFirstPayload = kPackHeaderBytes + 40 + 50;

// One bit of rot on disk.
void flip_byte(const std::filesystem::path& f, uint64_t at) {
    std::FILE* io = std::fopen(f.c_str(), "r+b");
    std::fseek(io, long(at), SEEK_SET);
    int was = std::fgetc(io);
    std::fseek(io, long(at), SEEK_SET);
    std::fputc(was ^ 0x01, io);
    std::fclose(io);
}

void append_bytes(const std::filesystem::path& f, size_t n) {
    std::FILE* out = std::fopen(f.c_str(), "ab");
    for (size_t i = 0; i < n; ++i) std::fputc(0x7F, out);
    std::fclose(out);
}

// Rewrites a sealed index as the first format wrote it: no filter, its checksum redone.
void write_unfiltered_index(const std::filesystem::path& f) {
    constexpr size_t kFormatAt = 4, kCountAt = 12, kSourcesAt = 24, kFilterAt = 28, kHeader = 32, kEntry = 48;
    std::vector<std::byte> idx(std::filesystem::file_size(f));
    std::FILE* io = std::fopen(f.c_str(), "rb");
    REQUIRE(std::fread(idx.data(), 1, idx.size(), io) == idx.size());
    std::fclose(io);
    uint32_t count, sources, format = 1, none = 0;
    std::memcpy(&count, idx.data() + kCountAt, 4);
    std::memcpy(&sources, idx.data() + kSourcesAt, 4);
    std::memcpy(idx.data() + kFormatAt, &format, 4);
    std::memcpy(idx.data() + kFilterAt, &none, 4);
    idx.resize(kHeader + (sources + sources % 2) * 4 + size_t(count) * kEntry);
    uint32_t crc = crc32c(idx.data(), idx.size());
    idx.resize(idx.size() + 4);
    std::memcpy(idx.data() + idx.size() - 4, &crc, 4);
    io = std::fopen(f.c_str(), "wb");
    std::fwrite(idx.data(), 1, idx.size(), io);
    std::fclose(io);
}

// A payload as an older board kept it: one file named by its hash.
std::string write_loose(const std::string& dir, const std::vector<std::byte>& b) {
    std::filesystem::create_directories(dir + "/payloads");
    Hash128 h = hash_of(b);
    char name[40];
    std::snprintf(name, sizeof(name), "%016llx%016llx", (unsigned long long)h.hi, (unsigned long long)h.lo);
    std::string path = dir + "/payloads/" + name;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
    return path;
}

std::map<std::string, uintmax_t> files_and_sizes(const std::string& dir) {
    std::map<std::string, uintmax_t> out;
    for (auto& f : std::filesystem::directory_iterator(dir + "/payloads")) out[f.path().filename().string()] = f.file_size();
    return out;
}

std::string newest_journal(const std::string& dir) {
    std::string out;
    for (auto& f : std::filesystem::directory_iterator(dir))
        if (f.path().filename().string().rfind("journal-", 0) == 0 && f.path().string() > out) out = f.path();
    return out;
}

size_t temp_files(const std::string& dir) {
    size_t n = 0;
    for (auto& f : std::filesystem::directory_iterator(dir + "/payloads")) n += f.path().extension() == ".tmp";
    return n;
}

// Every write past `bytes` into one file fails, as on a full disk.
struct FileSizeCap {
    rlimit old{};
    explicit FileSizeCap(size_t bytes) {
        std::signal(SIGXFSZ, SIG_IGN);
        getrlimit(RLIMIT_FSIZE, &old);
        rlimit cap = old;
        cap.rlim_cur = rlim_t(bytes);
        setrlimit(RLIMIT_FSIZE, &cap);
    }
    ~FileSizeCap() { setrlimit(RLIMIT_FSIZE, &old); }
};

// 30 payloads over a few sealed packs; keep() names the first and last.
struct Collectable {
    save::PackConfig cfg;
    std::vector<std::vector<std::byte>> all;
    explicit Collectable(const std::string& dir) {
        cfg.pack_bytes = 1500;
        auto p = Packs::open(dir, cfg);
        for (uint32_t k = 0; k < 30; ++k) {
            all.push_back(bytes_of(120, 400 + k));
            REQUIRE(p->append(hash_of(all.back()), all.back()));
            REQUIRE(p->sync());
        }
    }
    bool keep(Hash128 h) const { return h == hash_of(all.front()) || h == hash_of(all.back()); }
};

} // namespace

TEST_CASE("crc32c: the Castagnoli check value, and continuing a running checksum") {
    const char* text = "123456789";
    CHECK(crc32c(text, 9) == 0xE3069283u);
    CHECK(crc32c(text + 4, 5, crc32c(text, 4)) == 0xE3069283u);
    CHECK(crc32c(nullptr, 0) == 0);
}

TEST_CASE("packs: payloads come back after a reopen; an extension is kept as only its new bytes") {
    PackDir dir;
    std::vector<std::vector<std::byte>> grown = versions(6, 40, 1);
    std::vector<std::byte> other = bytes_of(5000, 2);
    {
        auto p = Packs::open(dir.path);
        uint64_t before = 0;
        for (size_t k = 0; k < grown.size(); ++k) {
            REQUIRE(p->append(hash_of(grown[k]), grown[k], k ? hash_of(grown[k - 1]) : Hash128{}, k ? grown[k - 1].size() : 0));
            REQUIRE(p->sync());
            uint64_t now = p->bytes();
            if (k) CHECK(now - before == 40 + 40);
            before = now;
        }
        REQUIRE(p->append(hash_of(other), other));
        REQUIRE(p->append(hash_of(other), other));
        REQUIRE(p->sync());
        CHECK(p->files() == 1);
    }
    auto p = Packs::open(dir.path);
    for (auto& v : grown) CHECK(reads_back(*p, v));
    CHECK(reads_back(*p, other));
    std::vector<std::byte> got;
    CHECK(!p->get(Hash128{1, 2}, got));
    CHECK(save::payload_reader(dir.path)(hash_of(other), got));
}

TEST_CASE("packs: another thread reads the pack being written while its writer appends") {
    PackDir dir;
    auto p = Packs::open(dir.path);
    std::vector<std::byte> first = bytes_of(4096, 1);
    REQUIRE(p->append(hash_of(first), first));
    std::atomic<bool> done{false};
    std::atomic<int> failed{0};
    std::thread reader([&] {
        while (!done)
            if (!reads_back(*p, first)) ++failed;
    });
    for (uint32_t k = 2; k < 400; ++k) {
        std::vector<std::byte> more = bytes_of(512, k);
        CHECK(p->append(hash_of(more), more));
    }
    done = true;
    reader.join();
    CHECK(failed == 0);
}

TEST_CASE("packs: appends gather in a write buffer, read back from it, and reach the file together at a sync or once it fills") {
    constexpr size_t kBig = 4096, kPastBuffer = (size_t(1) << 20) / kBig + 1;
    PackDir dir;
    auto p = Packs::open(dir.path);
    auto on_disk = [&] {
        uintmax_t n = 0;
        for (const auto& f : packs_in(dir.path)) n += std::filesystem::file_size(f);
        return n;
    };
    std::vector<std::byte> small = bytes_of(300, 1);
    REQUIRE(p->append(hash_of(small), small));
    uintmax_t header = on_disk();
    CHECK(header < small.size());
    CHECK(reads_back(*p, small));
    REQUIRE(p->sync());
    uintmax_t synced = on_disk();
    CHECK(synced > header + small.size());
    for (uint32_t k = 0; k < kPastBuffer; ++k) {
        std::vector<std::byte> big = bytes_of(kBig, k + 2);
        REQUIRE(p->append(hash_of(big), big));
    }
    CHECK(on_disk() > synced + (kPastBuffer - 1) * kBig);
}

TEST_CASE("packs: a stop mid-append leaves a torn record that open cuts off; what was synced before it reads back") {
    PackDir dir;
    std::vector<std::byte> kept = bytes_of(300, 3), torn = bytes_of(300, 4);
    {
        auto p = Packs::open(dir.path);
        REQUIRE(p->append(hash_of(kept), kept));
        REQUIRE(p->sync());
        REQUIRE(p->append(hash_of(torn), torn));
    }
    auto file = packs_in(dir.path).front();
    std::filesystem::resize_file(file, std::filesystem::file_size(file) - 100);
    auto p = Packs::open(dir.path);
    REQUIRE(p->notes.size() == 1);
    CHECK(p->notes[0].find("cut off") != std::string::npos);
    CHECK(reads_back(*p, kept));
    CHECK(!p->has(hash_of(torn)));
    std::vector<std::byte> again = bytes_of(64, 5);
    REQUIRE(p->append(hash_of(again), again));
    REQUIRE(p->sync());
    CHECK(reads_back(*p, again));
}

TEST_CASE("packs: a record that fails its check inside what the journal names is damage: nothing is cut, the pack is set aside read-only, and writing goes on in a new pack") {
    PackDir dir;
    std::vector<std::vector<std::byte>> grown = versions(2, 100, 6);
    std::vector<std::byte> b = bytes_of(200, 7), c = bytes_of(64, 8);
    save::Durable named;
    {
        auto p = Packs::open(dir.path);
        REQUIRE(p->append(hash_of(grown[0]), grown[0]));
        REQUIRE(p->append(hash_of(b), b));
        REQUIRE(p->append(hash_of(grown[1]), grown[1], hash_of(grown[0]), grown[0].size()));
        REQUIRE(p->sync());
        named = p->durable();
    }
    auto file = packs_in(dir.path).front();
    auto size = std::filesystem::file_size(file);
    flip_byte(file, kInFirstPayload);
    {
        auto p = Packs::open(dir.path, {}, named);
        CHECK(p->error == 0);
        CHECK(p->set_aside.size() == 1);
        REQUIRE(p->notes.size() == 1);
        CHECK(p->notes[0].find("fails its check") != std::string::npos);
        CHECK(p->notes[0].find("set aside read-only") != std::string::npos);
        CHECK(std::filesystem::file_size(file) == size);
        for (auto& v : grown) CHECK(!p->has(hash_of(v)));
        CHECK(reads_back(*p, b));
        REQUIRE(p->append(hash_of(c), c));
        REQUIRE(p->append(hash_of(grown[0]), grown[0]));
        REQUIRE(p->sync());
        CHECK(packs_in(dir.path).size() == 2);
        CHECK(std::filesystem::file_size(file) == size);
        CHECK(reads_back(*p, c));
        CHECK(reads_back(*p, grown[0]));
    }
    auto p = Packs::open(dir.path, {}, named);
    CHECK(p->notes.empty());
    CHECK(p->set_aside.empty());
    CHECK(std::filesystem::exists(dir.path + "/payloads/pack-00000001.idx"));
    for (auto* v : {&b, &c, &grown[0]}) CHECK(reads_back(*p, *v));
    CHECK(!p->has(hash_of(grown[1])));
}

TEST_CASE("packs: a record that fails its check past what the journal names is a torn tail, cut off with the whole records after it") {
    PackDir dir;
    std::vector<std::byte> a = bytes_of(200, 9), b = bytes_of(200, 10), c = bytes_of(64, 11);
    save::Durable named;
    uint64_t durable_size = 0;
    {
        auto p = Packs::open(dir.path);
        REQUIRE(p->append(hash_of(a), a));
        REQUIRE(p->sync());
        named = p->durable();
        durable_size = std::filesystem::file_size(packs_in(dir.path).front());
        REQUIRE(p->append(hash_of(b), b));
        REQUIRE(p->append(hash_of(c), c));
    }
    auto file = packs_in(dir.path).front();
    flip_byte(file, durable_size + kInFirstPayload - kPackHeaderBytes);
    auto p = Packs::open(dir.path, {}, named);
    CHECK(p->error == 0);
    REQUIRE(p->notes.size() == 1);
    CHECK(p->notes[0].find("cut off") != std::string::npos);
    CHECK(std::filesystem::file_size(file) == durable_size);
    CHECK(reads_back(*p, a));
    CHECK(!p->has(hash_of(b)));
    CHECK(!p->has(hash_of(c)));
}

TEST_CASE("packs: full packs are sealed behind a sorted index and read back through it; a chain never crosses packs") {
    PackDir dir;
    save::PackConfig cfg;
    cfg.pack_bytes = 4096;
    std::vector<std::vector<std::byte>> all;
    std::vector<std::vector<std::byte>> grown = versions(40, 100, 8);
    {
        auto p = Packs::open(dir.path, cfg);
        for (uint32_t k = 0; k < 200; ++k) {
            all.push_back(bytes_of(100 + k, 100 + k));
            REQUIRE(p->append(hash_of(all.back()), all.back()));
            REQUIRE(p->sync());
        }
        for (size_t k = 0; k < grown.size(); ++k) {
            REQUIRE(p->append(hash_of(grown[k]), grown[k], k ? hash_of(grown[k - 1]) : Hash128{}, k ? grown[k - 1].size() : 0));
            REQUIRE(p->sync());
        }
        CHECK(packs_in(dir.path).size() > 5);
    }
    size_t indexes = 0;
    for (auto& f : std::filesystem::directory_iterator(dir.path + "/payloads")) indexes += f.path().extension() == ".idx";
    CHECK(indexes + 1 >= packs_in(dir.path).size());
    auto p = Packs::open(dir.path, cfg);
    CHECK(p->notes.empty());
    for (auto& b : all) CHECK(reads_back(*p, b));
    for (auto& v : grown) CHECK(reads_back(*p, v));
}

namespace {

// Small sealed packs, each payload its own record.
std::vector<std::vector<std::byte>> fill_sealed(const std::string& dir, const save::PackConfig& cfg, uint32_t n) {
    std::vector<std::vector<std::byte>> all;
    auto p = Packs::open(dir, cfg);
    for (uint32_t k = 0; k < n; ++k) {
        all.push_back(bytes_of(200, k));
        REQUIRE(p->append(hash_of(all.back()), all.back()));
        REQUIRE(p->sync());
    }
    return all;
}

} // namespace

TEST_CASE("packs: a lookup searches about one sealed index for a payload found and almost none for one no pack holds") {
    PackDir dir;
    save::PackConfig cfg;
    cfg.pack_bytes = 4096;
    std::vector<std::vector<std::byte>> all = fill_sealed(dir.path, cfg, 400);
    auto p = Packs::open(dir.path, cfg);
    size_t sealed = packs_in(dir.path).size() - 1;
    REQUIRE(sealed >= 10);
    constexpr uint64_t kMisses = 2000;
    std::mt19937_64 rng(5);
    for (uint64_t k = 0; k < kMisses; ++k) CHECK(!p->has(Hash128{rng(), rng()}));
    CHECK(p->searches() < kMisses * sealed / 20);
    uint64_t before = p->searches();
    for (auto& b : all) CHECK(reads_back(*p, b));
    CHECK(p->searches() - before < all.size() * 13 / 10);
}

TEST_CASE("packs: one batch never takes a pack past its size; an extension crossing into the next pack is written whole") {
    PackDir dir;
    save::PackConfig cfg;
    cfg.pack_bytes = 4096;
    std::vector<std::vector<std::byte>> all;
    std::vector<std::vector<std::byte>> grown = versions(30, 100, 9);
    {
        auto p = Packs::open(dir.path, cfg);
        for (uint32_t k = 0; k < 60; ++k) {
            all.push_back(bytes_of(200, k));
            REQUIRE(p->append(hash_of(all.back()), all.back()));
        }
        for (size_t k = 0; k < grown.size(); ++k)
            REQUIRE(p->append(hash_of(grown[k]), grown[k], k ? hash_of(grown[k - 1]) : Hash128{}, k ? grown[k - 1].size() : 0));
        REQUIRE(p->sync());
    }
    REQUIRE(packs_in(dir.path).size() > 3);
    for (auto& f : packs_in(dir.path)) CHECK(std::filesystem::file_size(f) <= cfg.pack_bytes);
    auto p = Packs::open(dir.path, cfg);
    CHECK(p->notes.empty());
    for (auto& b : all) CHECK(reads_back(*p, b));
    for (auto& v : grown) CHECK(reads_back(*p, v));
}

TEST_CASE("packs: a payload too large for a record's length field is refused, writing nothing") {
    PackDir dir;
    auto p = Packs::open(dir.path);
    std::vector<std::byte> small = bytes_of(100, 1);
    REQUIRE(p->append(hash_of(small), small));
    REQUIRE(p->sync());
    size_t huge = size_t(UINT32_MAX);
    void* untouched = mmap(nullptr, huge, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(untouched != MAP_FAILED);
    uint64_t before = std::filesystem::file_size(packs_in(dir.path).front());
    CHECK(!p->append(Hash128{3, 4}, std::span<const std::byte>(static_cast<const std::byte*>(untouched), huge)));
    CHECK(p->error == EFBIG);
    munmap(untouched, huge);
    CHECK(std::filesystem::file_size(packs_in(dir.path).front()) == before);
    CHECK(reads_back(*p, small));
}

TEST_CASE("packs: an index written before filters still reads, and is searched on every lookup") {
    PackDir dir;
    save::PackConfig cfg;
    cfg.pack_bytes = 4096;
    std::vector<std::vector<std::byte>> all = fill_sealed(dir.path, cfg, 60);
    uint64_t unfiltered = 0;
    for (auto& f : std::filesystem::directory_iterator(dir.path + "/payloads"))
        if (f.path().extension() == ".idx") write_unfiltered_index(f.path()), ++unfiltered;
    REQUIRE(unfiltered >= 2);
    auto p = Packs::open(dir.path, cfg);
    CHECK(p->notes.empty());
    for (auto& b : all) CHECK(reads_back(*p, b));
    uint64_t before = p->searches();
    CHECK(!p->has(Hash128{1, 2}));
    CHECK(p->searches() - before == unfiltered);
}

TEST_CASE("packs: collection rewrites a sealed pack with enough garbage, keeps what is named, and writes a kept version whole once its base goes") {
    PackDir dir;
    save::PackConfig cfg;
    cfg.pack_bytes = 4000;
    std::vector<std::vector<std::byte>> grown = versions(12, 30, 9), junk;
    auto p = Packs::open(dir.path, cfg);
    for (size_t k = 0; k < grown.size(); ++k) {
        REQUIRE(p->append(hash_of(grown[k]), grown[k], k ? hash_of(grown[k - 1]) : Hash128{}, k ? grown[k - 1].size() : 0));
        junk.push_back(bytes_of(150, uint32_t(200 + k)));
        REQUIRE(p->append(hash_of(junk.back()), junk.back()));
    }
    std::vector<std::byte> fresh = bytes_of(1500, 300), later = bytes_of(90, 301);
    REQUIRE(p->append(hash_of(fresh), fresh));
    REQUIRE(p->sync());
    REQUIRE(p->append(hash_of(later), later));
    REQUIRE(p->sync());
    REQUIRE(packs_in(dir.path).size() == 2);
    uint64_t before = p->bytes();
    auto keep = [&](Hash128 h) { return h == hash_of(grown.back()) || h == hash_of(grown[5]) || h == hash_of(fresh) || h == hash_of(later); };
    std::vector<Hash128> dropped;
    Packs::Collected c = p->collect(keep, [&](const std::vector<Hash128>& d, const std::function<void()>& swap) {
        dropped = d;
        swap();
        return true;
    });
    CHECK(c.deleted == 1);
    CHECK(c.dropped == dropped.size());
    CHECK(p->bytes() < before);
    for (size_t k : {size_t(5), size_t(11)}) CHECK(reads_back(*p, grown[k]));
    CHECK(reads_back(*p, fresh));
    CHECK(reads_back(*p, later));
    for (auto& j : junk) CHECK(!p->has(hash_of(j)));
    CHECK(std::find(dropped.begin(), dropped.end(), hash_of(grown[2])) != dropped.end());
    CHECK(!p->has(hash_of(grown[10])));
    p.reset();
    auto q = Packs::open(dir.path, cfg);
    CHECK(q->notes.empty());
    CHECK(reads_back(*q, grown.back()));
    CHECK(!q->has(hash_of(junk.front())));
}

TEST_CASE("packs: a refused swap keeps the old packs; a rewrite that stopped before deleting them is finished on open") {
    PackDir dir;
    Collectable c(dir.path);
    const save::PackConfig& cfg = c.cfg;
    const std::vector<std::vector<std::byte>>& all = c.all;
    {
        auto p = Packs::open(dir.path, cfg);
        auto keep = [&](Hash128 h) { return c.keep(h); };
        auto files = packs_in(dir.path);
        Packs::Collected refused = p->collect(keep, [](const std::vector<Hash128>&, const std::function<void()>&) { return false; });
        CHECK(refused.deleted == 0);
        CHECK(packs_in(dir.path) == files);
        CHECK(temp_files(dir.path) == 0);
        CHECK(unreadable(*p, all) == 0);
        std::filesystem::path saved = dir.path + "/saved";
        std::filesystem::copy(dir.path + "/payloads", saved);
        p->collect(keep, [](const std::vector<Hash128>&, const std::function<void()>& swap) {
            swap();
            return true;
        });
        CHECK(!p->has(hash_of(all[5])));
        for (auto& f : std::filesystem::directory_iterator(saved))
            if (!std::filesystem::exists(dir.path + "/payloads/" + f.path().filename().string()))
                std::filesystem::copy(f.path(), dir.path + "/payloads/" + f.path().filename().string());
        std::filesystem::remove_all(saved);
    }
    auto p = Packs::open(dir.path, cfg);
    REQUIRE(!p->notes.empty());
    CHECK(p->notes[0].find("replaced by a rewrite") != std::string::npos);
    CHECK(reads_back(*p, all[0]));
    CHECK(reads_back(*p, all[29]));
    CHECK(!p->has(hash_of(all[5])));
}

TEST_CASE("packs: open finishes a rewrite only once its commit named it; a stop at the commit, or with only its index named, keeps every old pack") {
    PackDir dir, refused, accepted, index_named;
    Collectable c(dir.path);
    auto p = Packs::open(dir.path, c.cfg);
    auto keep = [&](Hash128 h) { return c.keep(h); };
    p->collect(keep, [&](const std::vector<Hash128>&, const std::function<void()>&) {
        copy_payloads(dir.path, refused.path);
        return false;
    });
    p->collect(keep, [&](const std::vector<Hash128>&, const std::function<void()>& swap) {
        copy_payloads(dir.path, accepted.path);
        copy_payloads(dir.path, index_named.path);
        swap();
        return true;
    });
    std::vector<std::filesystem::path> unnamed_index;
    for (auto& f : std::filesystem::directory_iterator(index_named.path + "/payloads"))
        if (f.path().extension() == ".tmp" && f.path().stem().extension() == ".idx") unnamed_index.push_back(f.path());
    CHECK(unnamed_index.size() == 1);
    for (auto& f : unnamed_index) std::filesystem::rename(f, f.parent_path() / f.stem());
    for (const PackDir* image : {&refused, &accepted, &index_named}) {
        auto q = Packs::open(image->path, c.cfg);
        CHECK(unreadable(*q, c.all) == 0);
        for (const std::string& n : q->notes) CHECK(n.find("replaced by a rewrite") == std::string::npos);
        CHECK(temp_files(image->path) == 0);
    }
}

TEST_CASE("packs: a rewrite whose write fails deletes nothing, leaves no files behind, and says why") {
    // Room for the rewrite's index but not its pack.
    constexpr size_t kRoom = 200;
    PackDir dir;
    Collectable c(dir.path);
    auto p = Packs::open(dir.path, c.cfg);
    auto files = packs_in(dir.path);
    Packs::Collected got;
    {
        FileSizeCap cap(kRoom);
        got = p->collect([&](Hash128 h) { return c.keep(h); }, [](const std::vector<Hash128>&, const std::function<void()>& swap) {
            swap();
            return true;
        });
    }
    CHECK(got.deleted == 0);
    CHECK(got.error != 0);
    CHECK(packs_in(dir.path) == files);
    CHECK(temp_files(dir.path) == 0);
    CHECK(unreadable(*p, c.all) == 0);
}

TEST_CASE("packs: a collection that meets a kept record failing its check sets its pack aside and names the payload, unless another copy reads") {
    PackDir dir;
    save::PackConfig cfg;
    cfg.pack_bytes = 1500;
    std::vector<std::vector<std::byte>> grown = versions(3, 100, 90);
    std::vector<std::vector<std::byte>> junk;
    {
        auto p = Packs::open(dir.path, cfg);
        for (size_t k = 0; k < grown.size(); ++k)
            REQUIRE(p->append(hash_of(grown[k]), grown[k], k ? hash_of(grown[k - 1]) : Hash128{}, k ? grown[k - 1].size() : 0));
        for (uint32_t k = 0; k < 12; ++k) {
            junk.push_back(bytes_of(120, 500 + k));
            REQUIRE(p->append(hash_of(junk.back()), junk.back()));
            REQUIRE(p->sync());
        }
    }
    auto damaged = packs_in(dir.path).front();
    flip_byte(damaged, kInFirstPayload);
    auto p = Packs::open(dir.path, cfg);
    auto swap_all = [](const std::vector<Hash128>&, const std::function<void()>& swap) {
        swap();
        return true;
    };
    auto keeping = [&](const std::vector<std::byte>& kept) {
        return [want = hash_of(kept), last = hash_of(junk.back())](Hash128 h) { return h == want || h == last; };
    };
    SUBCASE("a kept record") {
        Packs::Collected c = p->collect(keeping(grown[0]), swap_all);
        CHECK(c.error == 0);
        CHECK(c.damaged == std::vector<Hash128>{hash_of(grown[0])});
        CHECK(c.set_aside == std::vector<uint32_t>{1});
        CHECK(c.deleted == 0);
        CHECK(std::filesystem::exists(damaged));
        CHECK(!p->has(hash_of(grown[0])));
        Packs::Collected again = p->collect(keeping(grown[0]), swap_all);
        CHECK(again.damaged.empty());
        CHECK(std::filesystem::exists(damaged));
    }
    SUBCASE("the base of a kept version whose base goes") {
        Packs::Collected c = p->collect(keeping(grown.back()), swap_all);
        CHECK(c.error == 0);
        CHECK(c.damaged == std::vector<Hash128>{hash_of(grown.back())});
        CHECK(std::filesystem::exists(damaged));
        CHECK(!p->has(hash_of(grown.back())));
    }
    SUBCASE("a kept record written again elsewhere") {
        p->collect(keeping(grown[0]), swap_all);
        REQUIRE(p->append(hash_of(grown[0]), grown[0]));
        REQUIRE(p->sync());
        p.reset();
        p = Packs::open(dir.path, cfg);
        Packs::Collected c = p->collect(keeping(grown[0]), swap_all);
        CHECK(c.damaged.empty());
        CHECK(!std::filesystem::exists(damaged));
        CHECK(reads_back(*p, grown[0]));
    }
    CHECK(temp_files(dir.path) == 0);
    CHECK(reads_back(*p, junk.back()));
}

TEST_CASE("packs: every spelling of one board directory gives the same store") {
    PackDir dir;
    std::vector<std::byte> a = bytes_of(200, 2), b = bytes_of(200, 3);
    {
        auto p1 = Packs::open(dir.path), p2 = Packs::open(dir.path + "/"), p3 = Packs::open(dir.path + "/./");
        CHECK(p1 == p2);
        CHECK(p1 == p3);
        REQUIRE(p1->append(hash_of(a), a));
        REQUIRE(p1->sync());
        REQUIRE(p2->append(hash_of(b), b));
        REQUIRE(p2->sync());
    }
    auto p = Packs::open(dir.path);
    CHECK(reads_back(*p, a));
    CHECK(reads_back(*p, b));
}

TEST_CASE("packs: loose payload files from an older board are packed on open") {
    PackDir dir;
    std::vector<std::byte> b = bytes_of(77, 11);
    std::string loose = write_loose(dir.path, b);
    auto p = Packs::open(dir.path);
    CHECK(reads_back(*p, b));
    CHECK(!std::filesystem::exists(loose));
}

TEST_CASE("packs: a loose payload file failing its hash is set aside and reported once, never read again") {
    PackDir dir;
    std::vector<std::byte> good = bytes_of(77, 11), bad = bytes_of(60, 12);
    write_loose(dir.path, good);
    std::string broken = write_loose(dir.path, bad);
    flip_byte(broken, 5);
    {
        auto p = Packs::open(dir.path);
        CHECK(reads_back(*p, good));
        std::vector<std::byte> got;
        CHECK(!p->get(hash_of(bad), got));
        CHECK(std::any_of(p->notes.begin(), p->notes.end(), [](const std::string& n) { return n.find("fail their hash") != std::string::npos; }));
    }
    CHECK(!std::filesystem::exists(broken));
    CHECK(std::filesystem::exists(broken + ".bad"));
    auto again = Packs::open(dir.path);
    CHECK(again->notes.empty());
    CHECK(reads_back(*again, good));
}

TEST_CASE("packs: a payload reader opens the board's packs once, holds them, and never changes a file") {
    PackDir dir;
    std::vector<std::byte> a = bytes_of(300, 1), b = bytes_of(90, 2);
    {
        auto p = Packs::open(dir.path);
        REQUIRE(p->append(hash_of(a), a));
        REQUIRE(p->sync());
    }
    append_bytes(packs_in(dir.path).front(), 100);
    write_loose(dir.path, b);
    append_bytes(dir.path + "/payloads/pack-00000009.idx.tmp", 10);
    auto before = files_and_sizes(dir.path);
    auto read = save::payload_reader(dir.path);
    std::vector<std::byte> got;
    for (int k = 0; k < 3; ++k) {
        CHECK((read(hash_of(a), got) && got == a));
        CHECK((read(hash_of(b), got) && got == b));
    }
    CHECK(files_and_sizes(dir.path) == before);
    std::filesystem::remove_all(dir.path + "/payloads");
    CHECK((read(hash_of(a), got) && got == a));
}

TEST_CASE("packs: a saver's open after a reader shares the reader's store and finishes what a stop left") {
    PackDir dir;
    std::vector<std::byte> a = bytes_of(300, 3), b = bytes_of(90, 4), c = bytes_of(120, 5);
    {
        auto p = Packs::open(dir.path);
        REQUIRE(p->append(hash_of(a), a));
        REQUIRE(p->sync());
    }
    append_bytes(packs_in(dir.path).front(), 100);
    std::string loose = write_loose(dir.path, b);
    append_bytes(dir.path + "/payloads/pack-00000009.idx.tmp", 10);
    auto read = save::payload_reader(dir.path);
    auto p = Packs::open(dir.path);
    REQUIRE(p->notes.size() == 2);
    CHECK(p->notes[0].find("100 bytes from its first bad record on were cut off") != std::string::npos);
    CHECK(p->notes[1].find("1 loose payload files were packed") != std::string::npos);
    CHECK(!std::filesystem::exists(loose));
    CHECK(temp_files(dir.path) == 0);
    REQUIRE(p->append(hash_of(c), c));
    REQUIRE(p->sync());
    std::vector<std::byte> got;
    for (auto* bytes : {&a, &b, &c}) CHECK((read(hash_of(*bytes), got) && got == *bytes));
}

TEST_CASE("packs: collection while saving keeps every payload the board names and frees the rest") {
    PackDir dir;
    auto w = test_world(0, size_t(1) << 30);
    w->component<packtest::Shape>(Storage::Table);
    std::vector<Id> ids;
    for (int i = 0; i < 20; ++i) ids.push_back(w->create());
    save::Config cfg{8, 1, 1};
    cfg.packs.pack_bytes = 2048;
    cfg.packs.rewrite_garbage = 0.3;
    std::mt19937 rng(12);
    {
        save::Saver saver(*w, dir.path, 21, cfg);
        for (int step = 0; step < 300; ++step) {
            for (int k = 0; k < 3; ++k) {
                std::vector<std::byte> b = bytes_of(60 + rng() % 200, rng());
                Hash128 h = w->payloads().put(b.data(), b.size(), w->step_number());
                w->set(ids[rng() % ids.size()], packtest::Shape{h});
            }
            w->step();
        }
        saver.flush();
        size_t files = Packs::open(dir.path)->files();
        CHECK(files < 40);
    }
    std::vector<std::byte> got;
    size_t named = 0;
    for (Id id : ids)
        if (const packtest::Shape* s = w->get<packtest::Shape>(id)) {
            ++named;
            CHECK(save::payload_reader(dir.path)(s->outline, got));
        }
    CHECK(named > 10);
}

TEST_CASE("save: damage inside the payloads the journal names sets that pack aside, a payload the node holds is written again, and saving goes on; a torn tail past them is cut") {
    PackDir dir;
    auto w = test_world(0, size_t(1) << 30);
    w->component<packtest::Shape>(Storage::Table);
    std::vector<std::string> errors;
    w->on_error = [&](const std::string& m) { errors.push_back(m); };
    std::vector<std::vector<std::byte>> named;
    {
        save::Saver saver(*w, dir.path, 31);
        for (uint32_t k = 0; k < 3; ++k) {
            named.push_back(bytes_of(200, 50 + k));
            w->set(w->create(), packtest::Shape{w->payloads().put(named.back().data(), named.back().size(), w->step_number())});
            w->step();
        }
        saver.flush();
    }
    auto reported = [&](const char* text) { return std::any_of(errors.begin(), errors.end(), [&](const std::string& m) { return m.find(text) != std::string::npos; }); };
    auto pack = packs_in(dir.path).front();
    auto on_disk = [&](const std::vector<std::byte>& b) {
        std::vector<std::byte> got;
        return save::payload_reader(dir.path)(hash_of(b), got) && got == b;
    };
    SUBCASE("a torn tail past them") {
        {
            auto p = Packs::open(dir.path);
            std::vector<std::byte> unnamed = bytes_of(300, 60);
            REQUIRE(p->append(hash_of(unnamed), unnamed));
            REQUIRE(p->sync());
        }
        std::filesystem::resize_file(pack, std::filesystem::file_size(pack) - 100);
        auto torn = std::filesystem::file_size(pack);
        save::Saver saver(*w, dir.path, 31);
        w->step();
        CHECK(saver.saving());
        CHECK(std::filesystem::file_size(pack) < torn);
        for (auto& b : named) CHECK(on_disk(b));
    }
    SUBCASE("damage inside them, held by the node") {
        auto size = std::filesystem::file_size(pack);
        flip_byte(pack, kInFirstPayload);
        CHECK(!on_disk(named[0]));
        save::Saver saver(*w, dir.path, 31);
        w->step();
        saver.flush();
        CHECK(saver.saving());
        CHECK(std::filesystem::file_size(pack) == size);
        CHECK(reported("set aside read-only"));
        CHECK(!reported("saving stopped"));
        for (auto& b : named) CHECK(on_disk(b));
    }
    SUBCASE("damage inside them, no longer held") {
        flip_byte(pack, kInFirstPayload);
        save::Loaded l = save::load(dir.path, size_t(1) << 30);
        REQUIRE(l.world);
        l.world->on_error = [&](const std::string& m) { errors.push_back(m); };
        save::Saver saver(*l.world, dir.path, 31);
        l.world->step();
        saver.flush();
        CHECK(saver.saving());
        CHECK(reported("set aside read-only"));
        CHECK(reported("lost"));
        CHECK(!on_disk(named[0]));
        for (size_t k = 1; k < named.size(); ++k) CHECK(on_disk(named[k]));
    }
}

TEST_CASE("save: a record naming a payload collection dropped waits until it is back in a pack; one that cannot go back never reaches the journal") {
    // Room for journal records but not for the payload written back.
    constexpr size_t kJournalRoom = 8192;
    PackDir dir;
    auto w = test_world(0, size_t(1) << 30);
    w->component<packtest::Shape>(Storage::Table);
    Id first = w->create(), again = w->create();
    save::Config cfg;
    cfg.sync_every = 1;
    cfg.packs.pack_bytes = 4096;
    cfg.packs.rewrite_garbage = 0;
    std::vector<std::byte> big = bytes_of(size_t(64) << 10, 70);
    Hash128 h = w->payloads().put(big.data(), big.size(), w->step_number());
    save::Saver saver(*w, dir.path, 41, cfg);
    w->set(first, packtest::Shape{h});
    w->step();
    saver.flush();
    // The swap of a collection that ran just before a record names h again.
    auto packs = Packs::open(dir.path, cfg.packs);
    packs->collect([&](Hash128 x) { return x != h; }, [](const std::vector<Hash128>&, const std::function<void()>& swap) {
        swap();
        return true;
    });
    REQUIRE(!packs->has(h));
    std::string journal = newest_journal(dir.path);
    auto before = std::filesystem::file_size(journal);
    SUBCASE("written back first") {
        w->set(again, packtest::Shape{h});
        w->step();
        saver.flush();
        CHECK(saver.saving());
        CHECK(packs->has(h));
        CHECK(std::filesystem::file_size(journal) > before);
    }
    SUBCASE("cannot be written back") {
        {
            FileSizeCap cap(before + kJournalRoom);
            w->set(again, packtest::Shape{h});
            w->step();
            saver.flush();
        }
        CHECK(!saver.saving());
        CHECK(std::filesystem::file_size(journal) == before);
    }
}

TEST_CASE("save: a collection that meets a payload record failing its check sets that pack aside, writes the payload again from memory, and saving goes on") {
    PackDir dir;
    auto w = test_world(0, size_t(1) << 30);
    w->component<packtest::Shape>(Storage::Table);
    std::vector<std::string> errors;
    w->on_error = [&](const std::string& m) { errors.push_back(m); };
    Id kept = w->create(), churned = w->create();
    save::Config cfg{6, 0, 1};
    cfg.packs.pack_bytes = 512;
    cfg.packs.rewrite_garbage = 0;
    save::Saver saver(*w, dir.path, 61, cfg);
    auto put = [&](Id e, uint32_t seed) {
        std::vector<std::byte> b = bytes_of(200, seed);
        w->set(e, packtest::Shape{w->payloads().put(b.data(), b.size(), w->step_number())});
        w->step();
        return b;
    };
    std::vector<std::byte> first = put(kept, 100);
    for (uint32_t k = 0; k < 3; ++k) put(churned, 101 + k);
    saver.flush();
    auto damaged = packs_in(dir.path).front();
    flip_byte(damaged, kInFirstPayload);
    for (uint32_t k = 0; k < 6; ++k) put(churned, 110 + k);
    saver.flush();
    w->step();
    saver.flush();
    CHECK(saver.saving());
    CHECK(std::any_of(errors.begin(), errors.end(), [](const std::string& m) { return m.find("set aside read-only") != std::string::npos; }));
    CHECK(std::filesystem::exists(damaged));
    std::vector<std::byte> got;
    CHECK((save::payload_reader(dir.path)(hash_of(first), got) && got == first));
}

TEST_CASE("save: a saver's first snapshot is written only once the payloads it names are durable") {
    // Room for the snapshot but not for the payload it names.
    constexpr size_t kSnapshotRoom = 16384;
    PackDir dir;
    auto w = test_world(0, size_t(1) << 30);
    w->component<packtest::Shape>(Storage::Table);
    std::vector<std::byte> big = bytes_of(size_t(64) << 10, 80);
    w->set(w->create(), packtest::Shape{w->payloads().put(big.data(), big.size(), w->step_number())});
    {
        FileSizeCap cap(kSnapshotRoom);
        save::Saver saver(*w, dir.path, 51);
        CHECK(!saver.saving());
    }
    save::Loaded l = save::load(dir.path, size_t(1) << 30);
    CHECK(!l.world);
}

TEST_CASE("packs: a million strokes' payloads fit in a handful of files") {
    PackDir dir;
    constexpr size_t kStrokes = 1000000;
    {
        auto p = Packs::open(dir.path);
        std::vector<std::byte> b(48);
        for (size_t k = 0; k < kStrokes; ++k) {
            std::memcpy(b.data(), &k, sizeof(k));
            REQUIRE(p->append(hash_of(b), b));
            if (k % 1000 == 999) REQUIRE(p->sync());
        }
        REQUIRE(p->sync());
    }
    auto p = Packs::open(dir.path);
    CHECK(p->files() <= 10);
    std::vector<std::byte> b(48), got;
    for (size_t k : {size_t(0), kStrokes / 2, kStrokes - 1}) {
        std::memcpy(b.data(), &k, sizeof(k));
        CHECK((p->get(hash_of(b), got) && got == b));
    }
}
