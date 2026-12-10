#include "davinci/session.hpp"

#include <algorithm>

namespace dv::sync {

namespace {

// A var holds seven bits per byte.
constexpr unsigned kVarBits = 7;
// Steps of what a link drains that it keeps queued ahead.
constexpr size_t kAheadSteps = 8;

size_t var_len(uint64_t v) {
    size_t n = 1;
    while (v >> kVarBits) {
        v >>= kVarBits;
        ++n;
    }
    return n;
}

// Calls f(literal, length, zeros) per literal run and the long zero run after it.
template <class F> void each_run(const std::byte* v, size_t n, size_t min_zeros, F&& f) {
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
            if (k - j >= min_zeros || k == n) {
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

} // namespace

void Lanes::live(Id id, const std::byte* frame, size_t n) {
    auto [it, fresh] = live_at_.try_emplace(id.v, live_.size());
    if (fresh) live_.emplace_back();
    live_[it->second].assign(frame, frame + n);
}

void Lanes::drop_live(Id id) {
    if (auto it = live_at_.find(id.v); it != live_at_.end()) live_[it->second].clear();
}

// A transfer asked for again restarts where the asker stands, which dropped what came before.
void Lanes::transfer(Hash128 h, std::shared_ptr<const std::vector<std::byte>> data, Hash128 base, size_t skip, uint64_t offset) {
    if (!data || skip > data->size()) return;
    auto it = std::find_if(bulk_.begin(), bulk_.end(), [&](const Transfer& t) { return t.hash == h; });
    if (it != bulk_.end()) *it = Transfer{h, base, std::move(data), skip, offset};
    else bulk_.push_back(Transfer{h, base, std::move(data), skip, offset});
}

// The open buffer becomes units of whole frames up to max bytes, a longer frame alone.
void Lanes::seal(Queue& q, size_t max) {
    const std::vector<std::byte>& open = q.open.w.buf();
    size_t start = 0, off = 0;
    while (open.size() - off >= kLengthBytes) {
        size_t next = off + kLengthBytes + frame_length(open.data() + off);
        if (next > open.size()) break;
        if (next - start > max && off > start) {
            q.units.emplace_back(open.begin() + long(start), open.begin() + long(off));
            start = off;
        }
        off = next;
    }
    if (open.size() > start) q.units.emplace_back(open.begin() + long(start), open.end());
    q.open.w.clear();
}

size_t Lanes::drain(Queue& q, size_t budget, bool at_least_one) {
    size_t used = 0;
    while (!q.units.empty() && ((used <= budget && q.units.front().size() <= budget - used) || (at_least_one && !used))) {
        auto& u = q.units.front();
        used += u.size();
        buf_.insert(buf_.end(), u.begin(), u.end());
        q.units.pop_front();
    }
    return used;
}

size_t Lanes::queued() const {
    size_t n = input_.open.w.size() + messages_.open.w.size();
    for (const Queue* q : {&input_, &messages_})
        for (const auto& u : q->units) n += u.size();
    return n;
}

size_t Lanes::chunk(Transfer& t, size_t max) {
    uint64_t part = t.data->size() - t.skip;
    uint64_t n = std::min<uint64_t>(max, part - std::min(part, t.offset));
    FrameWriter f;
    f.begin(Msg::BlobChunk);
    f.w.u64(t.hash.lo);
    f.w.u64(t.hash.hi);
    f.w.u64(t.base.lo);
    f.w.u64(t.base.hi);
    f.w.u64(part);
    f.w.u64(t.offset);
    f.w.bytes(t.data->data() + t.skip + t.offset, size_t(n));
    f.end();
    buf_.insert(buf_.end(), f.w.buf().begin(), f.w.buf().end());
    t.offset += n;
    return f.w.size();
}

void Lanes::send_live(size_t room) {
    size_t used = 0;
    for (auto& frame : live_)
        if (!frame.empty() && frame.size() <= room - used) {
            used += frame.size();
            buf_.insert(buf_.end(), frame.begin(), frame.end());
        }
}

void Lanes::send_bulk(size_t room, size_t chunk_bytes) {
    while (!bulk_.empty() && room) {
        Transfer next = std::move(bulk_.front());
        bulk_.pop_front();
        room -= std::min(room, chunk(next, std::min(room, std::max<size_t>(1, chunk_bytes))));
        if (next.offset < next.data->size() - next.skip) bulk_.push_back(std::move(next));
    }
}

// Input always goes, messages fill drained room, live and payloads only once no message waits.
bool Lanes::flush(Link& link, const Timing& t) {
    buf_.clear();
    link.limit(t.max_unsent);
    link.send(nullptr, 0);
    seal(input_, t.chunk_bytes);
    seal(messages_, t.chunk_bytes);
    drain(input_, t.input_budget, true);
    size_t unsent = link.unsent(), cap = std::min(t.link_backlog, t.max_unsent);
    drained_ = after_ > unsent ? after_ - unsent : 0;
    auto room = [&](size_t limit) { return limit > unsent + buf_.size() ? limit - unsent - buf_.size() : 0; };
    drain(messages_, std::min(t.message_budget, room(cap)), unsent == 0);
    if (messages_.units.empty()) {
        send_live(std::min(t.live_budget, room(cap)));
        send_bulk(std::min(t.bulk_budget, room(ahead(t))), t.chunk_bytes);
    }
    live_.clear();
    live_at_.clear();
    after_ = unsent + buf_.size();
    if (buf_.empty()) return link.up();
    sent_ += buf_.size();
    return link.send(buf_.data(), buf_.size());
}

// kAheadSteps of draining, so what comes next waits little and nothing queued goes stale.
size_t Lanes::ahead(const Timing& t) const {
    return std::min({t.link_backlog, t.max_unsent, std::max(t.pace_min, kAheadSteps * drained_)});
}

size_t link_room(const Link& link, const Lanes& lanes, const Timing& t) {
    size_t held = link.unsent() + lanes.queued(), a = lanes.ahead(t);
    return a > held ? a - held : 0;
}

void Lanes::clear() {
    for (Queue* q : {&input_, &messages_}) {
        q->open.w.clear();
        q->units.clear();
    }
    live_.clear();
    live_at_.clear();
    bulk_.clear();
}

bool ValueSteps::live(Id id, TypeId t, uint64_t step) {
    auto& held = steps_[id.v];
    for (auto& [type, at] : held)
        if (type == t) {
            if (step < at) return false;
            at = step;
            return true;
        }
    held.push_back({t, step});
    return true;
}

bool ValueSteps::state(Id id, TypeId t, uint64_t step) {
    auto it = steps_.find(id.v);
    if (it == steps_.end()) return true;
    for (auto& [type, at] : it->second)
        if (type == t) {
            if (step < at) return false;
            at = step;
        }
    return true;
}

// Chunks slice fixed bytes, so a resend from an older offset still adds what reaches past here.
bool Assembly::add(Reader& r, Payloads& store, uint64_t step, const Timing& t, Hash128& done) {
    Hash128 h{r.u64(), r.u64()}, base{r.u64(), r.u64()};
    uint64_t size = r.u64(), offset = r.u64();
    auto [p, n] = r.bytes();
    if (r.failed() || !h || size > t.max_payload || n > std::max<size_t>(1, t.chunk_bytes) || offset > size || n > size - offset) return false;
    auto it = parts_.find(h);
    if (it == parts_.end() || it->second.base != base || it->second.size != size) {
        if (offset) return false;
        it = parts_.insert_or_assign(h, Part{base, size, step, {}}).first;
    }
    Part& part = it->second;
    uint64_t have = part.bytes.size();
    if (offset > have || (n && offset + n <= have)) return false;
    part.bytes.insert(part.bytes.end(), p + (have - offset), p + n);
    part.touched = step;
    if (part.bytes.size() < size) return false;
    std::vector<std::byte> full;
    bool ok = true;
    if (base) {
        const auto* b = store.fetch(base, step);
        ok = b && b->size() <= t.max_payload - size;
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

uint64_t Assembly::touched(Hash128 h) const {
    auto it = parts_.find(h);
    return it == parts_.end() ? 0 : it->second.touched;
}

void Assembly::expire(uint64_t now, uint64_t after) {
    std::erase_if(parts_, [&](const auto& kv) { return now >= kv.second.touched + after; });
}

uint64_t state_gap(const Timing& t) { return std::max<uint32_t>(1, t.state_ticks); }

bool summary_due(uint64_t steps, const Timing& t) { return steps % (state_gap(t) * std::max<uint32_t>(1, t.summary_every)) == 0; }

void sweep_payloads(Payloads& store, uint64_t step, const Timing& t, std::span<Assembly* const> transfers) {
    store.sweep(step, t.payload_grace);
    for (Assembly* a : transfers) a->expire(step, t.upload_expiry);
}

bool payload_gone(const Payloads& store, Hash128 h) { return !store.has(h) && !store.refs(h); }

size_t prefix_of(const std::vector<std::byte>* base, const std::vector<std::byte>& data) {
    return base && base->size() <= data.size() && std::equal(base->begin(), base->end(), data.begin()) ? base->size() : 0;
}

bool serve_payload(Lanes& lanes, Payloads& store, Hash128 h, Hash128 base, uint64_t offset, uint64_t step) {
    auto data = store.fetch(h, step) ? store.share(h) : nullptr;
    if (!data) return false;
    size_t skip = 0;
    if (base) {
        skip = prefix_of(store.fetch(base, step), *data);
        if (!skip) base = {}, offset = 0;
    }
    lanes.transfer(h, std::move(data), base, skip, offset);
    return true;
}

void ask_payload(FrameWriter& f, const Assembly& a, const Payloads& store, Hash128 h) {
    Hash128 base;
    uint64_t offset = a.have(h, base);
    if (!offset) {
        Hash128 prev = store.previous(h);
        base = store.has(prev) ? prev : Hash128{};
    }
    f.begin(Msg::BlobWant);
    f.w.u64(h.lo);
    f.w.u64(h.hi);
    f.w.u64(base.lo);
    f.w.u64(base.hi);
    f.w.u64(offset);
    f.end();
}

void pack_value(Writer& w, const void* value, size_t size, size_t zero_run) {
    const auto* v = static_cast<const std::byte*>(value);
    size_t min_zeros = std::max<size_t>(1, zero_run), len = 0;
    each_run(v, size, min_zeros, [&](const std::byte*, size_t lit, size_t zeros) { len += var_len(lit) + lit + var_len(zeros); });
    w.var(len);
    each_run(v, size, min_zeros, [&](const std::byte* p, size_t lit, size_t zeros) {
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
        if (runs.failed() || lit > size - out.size()) return false;
        const std::byte* at = runs.raw(size_t(lit));
        if (runs.failed()) return false;
        out.insert(out.end(), at, at + lit);
        uint64_t zeros = runs.var();
        if (runs.failed() || zeros > size - out.size()) return false;
        out.resize(out.size() + size_t(zeros), std::byte{0});
    }
    return !runs.failed() && out.size() == size;
}

size_t write_set_frame(FrameWriter& f, Id id, uint32_t wire, uint32_t number, const void* value, size_t size, size_t zero_run) {
    size_t at = f.w.size();
    f.begin(Msg::Set);
    f.w.id(id);
    f.w.u32(wire);
    f.w.u32(number);
    pack_value(f.w, value, size, zero_run);
    f.end();
    return f.w.size() - at;
}

void write_remove(FrameWriter& f, Id id, uint32_t wire, uint32_t number) {
    f.begin(Msg::Remove);
    f.w.id(id);
    f.w.u32(wire);
    f.w.u32(number);
    f.end();
}

void write_destroy(FrameWriter& f, Id id) {
    f.begin(Msg::Destroy);
    f.w.id(id);
    f.end();
}

void write_destroy(FrameWriter& f, Id id, uint32_t number) {
    f.begin(Msg::Destroy);
    f.w.id(id);
    f.w.u32(number);
    f.end();
}

void write_reliable(FrameWriter& f, uint64_t epoch, uint64_t seq, Msg kind, const std::byte* body, size_t n) {
    f.begin(Msg::Reliable);
    f.w.u64(epoch);
    f.w.u64(seq);
    f.w.u8(uint8_t(kind));
    f.w.raw(body, n);
    f.end();
}

void MessageLog::add(Msg kind, const std::byte* body, size_t n) {
    log_.push_back(Entry{0, kind, std::vector<std::byte>(body, body + n)});
}

uint64_t MessageLog::number_new() {
    for (Entry& e : log_)
        if (!e.seq) e.seq = next_++;
    return next_ - 1;
}

void MessageLog::ack(uint64_t upto) {
    while (!log_.empty() && log_.front().seq && log_.front().seq <= upto) log_.pop_front();
}

void MessageLog::cancel(uint64_t seq) {
    auto it = std::find_if(log_.begin(), log_.end(), [&](const Entry& e) { return e.seq == seq; });
    if (it != log_.end()) log_.erase(it);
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

void Batches::add(std::vector<std::byte> body, uint64_t seal) {
    if (!body.empty()) list_.push_back(Batch{0, seal, std::move(body)});
}

void Batches::ack(uint64_t upto) {
    while (!list_.empty() && list_.front().seq && list_.front().seq <= upto) list_.pop_front();
}

void Batches::merge_after(uint64_t applied) {
    auto first = std::find_if(list_.begin(), list_.end(), [&](const Batch& b) { return !b.seq || b.seq > applied; });
    if (first == list_.end() || (std::next(first) == list_.end() && !first->seq)) return;
    std::vector<const std::vector<std::byte>*> bodies;
    uint64_t seal = 0;
    for (auto it = first; it != list_.end(); ++it) {
        bodies.push_back(&it->body);
        seal = std::max(seal, it->seal);
    }
    std::vector<std::byte> merged = merge_batches(bodies);
    list_.erase(first, list_.end());
    add(std::move(merged), seal);
}

void Batches::save(Writer& w) const {
    w.u64(last_);
    w.u32(uint32_t(list_.size()));
    for (const Batch& b : list_) {
        w.u64(b.seq);
        w.u64(b.seal);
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
        b.seal = r.u64();
        auto [p, len] = r.bytes();
        b.body.assign(p, p + len);
        list.push_back(std::move(b));
    }
    if (r.failed()) return false;
    resume(last);
    list_ = std::move(list);
    return true;
}

// The node may already hold an element created in these batches, so its delete always goes.
std::vector<std::byte> merge_batches(const std::vector<const std::vector<std::byte>*>& bodies) {
    struct Frame {
        size_t body, off, len;
        Msg kind;
        Id id;
        TypeId type;
    };
    struct Element {
        bool destroyed = false;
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
        if (e.destroyed) keep = i == e.last_destroy;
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

std::vector<TypeId> SendQueue::take(Id id, uint64_t step) {
    std::vector<TypeId> types;
    auto it = entries_.find(id.v);
    if (it == entries_.end() || it->second.types.empty()) return types;
    types.swap(it->second.types);
    settle(it->second);
    it->second.last_sent = step;
    return types;
}

const std::vector<TypeId>* SendQueue::waiting(Id id) const {
    auto it = entries_.find(id.v);
    return it == entries_.end() || it->second.types.empty() ? nullptr : &it->second.types;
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

uint64_t BucketSums::group(uint32_t g) const {
    uint64_t sum = 0;
    for (uint32_t k = 0; k < kBucketsPerGroup; ++k) sum += sums[g * kBucketsPerGroup + k];
    return sum;
}

void write_summary(FrameWriter& f, const BucketSums& s) {
    f.begin(Msg::Summary);
    for (uint32_t g = 0; g < kGroups; ++g) f.w.u64(s.group(g));
    f.end();
}

void answer_summary(Reader& r, const BucketSums& s, FrameWriter& f) {
    for (uint32_t g = 0; g < kGroups && !r.failed(); ++g) {
        uint64_t theirs = r.u64();
        if (r.failed() || theirs == s.group(g)) continue;
        f.begin(Msg::WantGroup);
        f.w.u32(g);
        f.end();
    }
}

void write_group(FrameWriter& f, const BucketSums& s, uint32_t g) {
    f.begin(Msg::GroupHashes);
    f.w.u32(g);
    for (uint32_t k = 0; k < kBucketsPerGroup; ++k) f.w.u64(s.sums[g * kBucketsPerGroup + k]);
    f.end();
}

size_t answer_group(Reader& r, const BucketSums& s, FrameWriter& f) {
    uint32_t g = r.u32();
    if (r.failed() || g >= kGroups) return 0;
    std::vector<uint32_t> want;
    for (uint32_t k = 0; k < kBucketsPerGroup; ++k) {
        uint32_t b = g * kBucketsPerGroup + k;
        uint64_t theirs = r.u64();
        if (!r.failed() && theirs != s.sums[b]) want.push_back(b);
    }
    if (want.empty()) return 0;
    f.begin(Msg::WantBuckets);
    f.w.u32(uint32_t(want.size()));
    for (uint32_t b : want) f.w.u32(b);
    f.end();
    return want.size();
}

uint64_t live_gap(const LiveSync& ls, float steps_per_second) {
    float hz = ls.rate_hz > 0 ? ls.rate_hz : steps_per_second;
    return std::max<uint64_t>(1, uint64_t(steps_per_second / hz));
}

LiveHeader read_live(Reader& r) {
    LiveHeader h;
    h.epoch = r.u64();
    h.step = r.u64();
    h.id = r.id();
    h.number = r.u32();
    h.count = r.u32();
    return h;
}

size_t write_live(FrameWriter& f, const LiveHeader& h, World& w, std::span<const TypeId> types, const std::vector<uint64_t>* listed,
                  float precision, size_t zero_run, Id override_el) {
    const Store& s = w.store();
    size_t at = f.w.size();
    f.begin(Msg::Live);
    f.w.u64(h.epoch);
    f.w.u64(h.step);
    f.w.id(h.id);
    f.w.u32(h.number);
    size_t count_at = f.w.size();
    f.w.u32(0);
    uint32_t n = 0;
    std::vector<std::byte> rounded;
    for (TypeId t : types) {
        const void* v = value_of(s, h.id, override_el, t);
        if (!v) continue;
        size_t size = s.meta[t].size;
        if (precision > 0 && size && live_type(s, listed, t)) {
            rounded.assign(static_cast<const std::byte*>(v), static_cast<const std::byte*>(v) + size);
            round_floats(s.type(t), rounded.data(), precision);
            v = rounded.data();
        }
        f.w.u32(s.to_wire(t));
        pack_value(f.w, v, size, zero_run);
        ++n;
    }
    f.w.patch_u32(count_at, n);
    f.end();
    return f.w.size() - at;
}

bool any_live(const Store& s, const std::vector<uint64_t>* listed, std::span<const TypeId> types) {
    return std::any_of(types.begin(), types.end(), [&](TypeId t) { return live_type(s, listed, t); });
}

size_t queue_live(Lanes& lanes, const LiveHeader& h, World& w, std::span<const TypeId> types, const std::vector<uint64_t>* listed,
                  float precision, size_t zero_run, Id override_el) {
    FrameWriter f;
    size_t n = write_live(f, h, w, types, listed, precision, zero_run, override_el);
    lanes.live(h.id, f.w.buf().data(), f.w.size());
    return n;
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

bool acceptable_new_id(const Store& s, Id id, uint64_t window) {
    if (s.alive(id)) return true;
    uint64_t c = id.counter();
    return c && (!window || c < s.next_counter(id.device()) + window);
}

} // namespace dv::sync
