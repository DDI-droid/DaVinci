#include "davinci/session.hpp"

#include <algorithm>

namespace dv::sync {

namespace {

constexpr size_t kMinZeros = 8;

size_t var_len(uint64_t v) {
    size_t n = 1;
    while (v >= 0x80) {
        v >>= 7;
        ++n;
    }
    return n;
}

// Calls f(literal, length, zeros) for each literal run and the zero run after it; short zero runs stay literal.
template <class F> void each_run(const std::byte* v, size_t n, F&& f) {
    size_t i = 0;
    while (i < n) {
        size_t j = i, zero_at = n, zeros = 0;
        while (j < n) {
            if (v[j] != std::byte{0}) {
                ++j;
                continue;
            }
            size_t k = j;
            while (k < n && v[k] == std::byte{0}) ++k;
            if (k - j >= kMinZeros || k == n) {
                zero_at = j;
                zeros = k - j;
                break;
            }
            j = k;
        }
        f(v + i, zero_at - i, zeros);
        i = zero_at + zeros;
    }
}

// Calls f(offset, length, kind, Reader over the body) for each frame in a batch body.
template <class F> void each_batch_frame(const std::vector<std::byte>& body, F&& f) {
    size_t off = 0;
    while (body.size() - off >= 5) {
        uint32_t len;
        std::memcpy(&len, body.data() + off, 4);
        if (!len || body.size() - off - 4 < len) break;
        Reader r(body.data() + off + 5, len - 1);
        f(off, size_t(4 + len), Msg(uint8_t(body[off + 4])), r);
        off += 4 + len;
    }
}

} // namespace

void Lanes::live(Id id, const std::byte* frame, size_t n) {
    auto [it, fresh] = live_at_.try_emplace(id.v, live_.size());
    if (fresh) live_.emplace_back();
    live_[it->second].assign(frame, frame + n);
}

void Lanes::drop_live(Id id) {
    if (auto it = live_at_.find(id.v); it != live_at_.end()) live_[it->second].clear();
}

void Lanes::transfer(Hash128 h, std::shared_ptr<const std::vector<std::byte>> data, Hash128 base, size_t skip, uint64_t offset) {
    if (sending(h) || !data || skip > data->size()) return;
    bulk_.push_back(Transfer{h, base, std::move(data), skip, offset});
}

bool Lanes::sending(Hash128 h) const {
    return std::any_of(bulk_.begin(), bulk_.end(), [&](const Transfer& t) { return t.hash == h; });
}

bool Lanes::flush(Link& link, size_t bulk_budget) {
    buf_.clear();
    for (FrameWriter* f : {&input, &out}) {
        buf_.insert(buf_.end(), f->w.buf().begin(), f->w.buf().end());
        f->w.clear();
    }
    for (auto& frame : live_) buf_.insert(buf_.end(), frame.begin(), frame.end());
    live_.clear();
    live_at_.clear();
    size_t used = 0;
    FrameWriter chunk;
    while (!bulk_.empty() && (used < bulk_budget || !used)) {
        Transfer& t = bulk_.front();
        uint64_t part = t.data->size() - t.skip;
        uint64_t n = std::min<uint64_t>(kChunk, part - std::min(part, t.offset));
        chunk.w.clear();
        chunk.begin(Msg::BlobChunk);
        chunk.w.u64(t.hash.lo);
        chunk.w.u64(t.hash.hi);
        chunk.w.u64(t.base.lo);
        chunk.w.u64(t.base.hi);
        chunk.w.u64(part);
        chunk.w.u64(t.offset);
        chunk.w.bytes(t.data->data() + t.skip + t.offset, size_t(n));
        chunk.end();
        buf_.insert(buf_.end(), chunk.w.buf().begin(), chunk.w.buf().end());
        used += size_t(n) + 1;
        t.offset += n;
        if (t.offset >= part) bulk_.pop_front();
    }
    if (buf_.empty()) return link.up();
    sent_ += buf_.size();
    return link.send(buf_.data(), buf_.size());
}

void Lanes::clear() {
    input.w.clear();
    out.w.clear();
    live_.clear();
    live_at_.clear();
    bulk_.clear();
}

bool Assembly::add(Reader& r, Payloads& store, uint64_t step, Hash128& done) {
    Hash128 h{r.u64(), r.u64()}, base{r.u64(), r.u64()};
    uint64_t size = r.u64(), offset = r.u64();
    auto [p, n] = r.bytes();
    if (r.failed() || !h) return false;
    Part& part = parts_[h];
    if (offset == 0) part = Part{base, size, {}};
    else if (part.base != base || part.size != size || offset != part.bytes.size()) return false;
    part.bytes.insert(part.bytes.end(), p, p + n);
    if (part.bytes.size() < size) return false;
    std::vector<std::byte> full;
    bool ok = part.bytes.size() == size;
    if (ok && base) {
        const auto* b = store.fetch(base, step);
        ok = b != nullptr;
        if (ok) full = *b;
    }
    full.insert(full.end(), part.bytes.begin(), part.bytes.end());
    parts_.erase(h);
    if (!ok || content_hash(full.data(), full.size()) != h) return false;
    store.put(full.data(), full.size(), step);
    done = h;
    return true;
}

uint64_t Assembly::have(Hash128 h, Hash128& base) const {
    auto it = parts_.find(h);
    if (it == parts_.end()) return 0;
    base = it->second.base;
    return it->second.bytes.size();
}

void write_want(FrameWriter& f, Hash128 h, Hash128 base, uint64_t offset) {
    f.begin(Msg::BlobWant);
    f.w.u64(h.lo);
    f.w.u64(h.hi);
    f.w.u64(base.lo);
    f.w.u64(base.hi);
    f.w.u64(offset);
    f.end();
}

void pack_value(Writer& w, const void* value, size_t size) {
    const auto* v = static_cast<const std::byte*>(value);
    size_t len = 0;
    each_run(v, size, [&](const std::byte*, size_t lit, size_t zeros) { len += var_len(lit) + lit + var_len(zeros); });
    w.var(len);
    each_run(v, size, [&](const std::byte* p, size_t lit, size_t zeros) {
        w.var(lit);
        w.raw(p, lit);
        w.var(zeros);
    });
}

bool unpack_value(Reader& r, size_t size, std::vector<std::byte>& out) {
    auto [p, n] = r.bytes();
    out.clear();
    if (r.failed()) return false;
    Reader runs(p, n);
    while (!runs.done() && !runs.failed()) {
        uint64_t lit = runs.var();
        const std::byte* at = runs.raw(size_t(lit));
        if (runs.failed() || out.size() + lit > size) return false;
        out.insert(out.end(), at, at + lit);
        uint64_t zeros = runs.var();
        if (runs.failed() || out.size() + zeros > size) return false;
        out.resize(out.size() + size_t(zeros), std::byte{0});
    }
    return !runs.failed() && out.size() == size;
}

void write_reliable(FrameWriter& f, uint64_t epoch, uint64_t seq, Msg kind, const std::byte* body, size_t n) {
    f.begin(Msg::Reliable);
    f.w.u64(epoch);
    f.w.u64(seq);
    f.w.u8(uint8_t(kind));
    f.w.raw(body, n);
    f.end();
}

uint64_t MessageLog::add(Msg kind, const std::byte* body, size_t n) {
    log_.push_back(Entry{next_++, kind, std::vector<std::byte>(body, body + n)});
    return log_.back().seq;
}

void MessageLog::ack(uint64_t upto) {
    while (!log_.empty() && log_.front().seq <= upto) log_.pop_front();
}

void MessageLog::save(Writer& w) const {
    w.u64(next_);
    w.u32(uint32_t(log_.size()));
    for (const Entry& e : log_) {
        w.u64(e.seq);
        w.u8(uint8_t(e.kind));
        w.bytes(e.body.data(), e.body.size());
    }
}

bool MessageLog::load(Reader& r) {
    uint64_t next = r.u64();
    uint32_t n = r.u32();
    std::deque<Entry> log;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        Entry e;
        e.seq = r.u64();
        e.kind = Msg(r.u8());
        auto [p, len] = r.bytes();
        e.body.assign(p, p + len);
        log.push_back(std::move(e));
    }
    if (r.failed()) return false;
    next_ = std::max(next_, next);
    log_ = std::move(log);
    return true;
}

void Batches::add(std::vector<std::byte> body) {
    if (!body.empty()) list_.push_back(Batch{0, std::move(body)});
}

void Batches::ack(uint64_t upto) {
    while (!list_.empty() && list_.front().seq && list_.front().seq <= upto) list_.pop_front();
}

void Batches::merge_after(uint64_t applied) {
    auto first = std::find_if(list_.begin(), list_.end(), [&](const Batch& b) { return !b.seq || b.seq > applied; });
    if (std::distance(first, list_.end()) < 2) return;
    std::vector<const std::vector<std::byte>*> bodies;
    for (auto it = first; it != list_.end(); ++it) bodies.push_back(&it->body);
    std::vector<std::byte> merged = merge_batches(bodies);
    list_.erase(first, list_.end());
    add(std::move(merged));
}

void Batches::save(Writer& w) const {
    w.u64(last_);
    w.u32(uint32_t(list_.size()));
    for (const Batch& b : list_) {
        w.u64(b.seq);
        w.bytes(b.body.data(), b.body.size());
    }
}

bool Batches::load(Reader& r) {
    uint64_t last = r.u64();
    uint32_t n = r.u32();
    std::deque<Batch> list;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        Batch b;
        b.seq = r.u64();
        auto [p, len] = r.bytes();
        b.body.assign(p, p + len);
        list.push_back(std::move(b));
    }
    if (r.failed()) return false;
    resume(last);
    list_ = std::move(list);
    return true;
}

std::vector<std::byte> merge_batches(const std::vector<const std::vector<std::byte>*>& bodies) {
    struct Frame {
        size_t body, off, len;
        Msg kind;
        Id id;
        TypeId type;
    };
    struct Element {
        bool created = false, destroyed = false;
        size_t last_parent = 0, last_destroy = 0;
    };
    std::vector<Frame> frames;
    std::unordered_map<uint64_t, Element> elements;
    std::map<std::pair<uint64_t, TypeId>, size_t> last_value;
    for (size_t b = 0; b < bodies.size(); ++b)
        each_batch_frame(*bodies[b], [&](size_t off, size_t len, Msg kind, Reader& r) {
            Frame f{b, off, len, kind, r.id(), kNoType};
            if (kind == Msg::Set || kind == Msg::Remove) f.type = r.u32();
            size_t at = frames.size();
            Element& e = elements[f.id.v];
            if (kind == Msg::Create) e.created = true;
            if (kind == Msg::Destroy) {
                e.destroyed = true;
                e.last_destroy = at;
            }
            if (kind == Msg::Parent) e.last_parent = at;
            if (kind == Msg::Set || kind == Msg::Remove) last_value[{f.id.v, f.type}] = at;
            frames.push_back(f);
        });
    std::vector<std::byte> out;
    for (size_t i = 0; i < frames.size(); ++i) {
        const Frame& f = frames[i];
        const Element& e = elements[f.id.v];
        bool keep = true;
        if (e.destroyed) keep = !e.created && i == e.last_destroy;
        else if (f.kind == Msg::Parent) keep = i == e.last_parent;
        else if (f.kind == Msg::Set || f.kind == Msg::Remove) keep = last_value[{f.id.v, f.type}] == i;
        if (!keep) continue;
        const std::byte* p = bodies[f.body]->data() + f.off;
        out.insert(out.end(), p, p + f.len);
    }
    return out;
}

void SendQueue::mark(Id id, TypeId t, uint64_t step) {
    Entry& e = entries_[id.v];
    if (e.types.empty()) {
        e.since = step;
        ++since_[step];
    }
    if (std::find(e.types.begin(), e.types.end(), t) == e.types.end()) e.types.push_back(t);
}

void SendQueue::forget(Id id) {
    auto it = entries_.find(id.v);
    if (it == entries_.end()) return;
    if (!it->second.types.empty()) settle(it->second);
    entries_.erase(it);
}

bool SendQueue::waiting(Id id) const {
    auto it = entries_.find(id.v);
    return it != entries_.end() && !it->second.types.empty();
}

std::vector<TypeId> SendQueue::take(Id id, uint64_t step) {
    std::vector<TypeId> types;
    auto it = entries_.find(id.v);
    if (it == entries_.end() || it->second.types.empty()) return types;
    types.swap(it->second.types);
    settle(it->second);
    it->second.last_sent = step;
    return types;
}

void SendQueue::settle(Entry& e) {
    auto it = since_.find(e.since);
    if (it != since_.end() && --it->second == 0) since_.erase(it);
}

uint64_t SendQueue::through(uint64_t step) const { return since_.empty() ? step : since_.begin()->first - 1; }

void SendQueue::clear() {
    entries_.clear();
    since_.clear();
}

void ChangeIndex::changed(Id id, uint64_t step) {
    steps_[id.v] = step;
    uint64_t& m = bucket_max_[bucket_of(id)];
    m = std::max(m, step);
}

void ChangeIndex::deleted(Id id, uint64_t step) {
    steps_.erase(id.v);
    deletes_.push_back({step, id});
}

void ChangeIndex::forget_before(uint64_t step) {
    while (!deletes_.empty() && deletes_.front().first < step) {
        forgotten_ = std::max(forgotten_, deletes_.front().first);
        deletes_.pop_front();
    }
}

} // namespace dv::sync
