#pragma once
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/net/links.hpp"
#include "davinci/session.hpp"

// Each machine's tree and the main node's copy of it kept the same, both ways, over the machine's star connection.
namespace dv::sync {

// The step channel carries steps, joining, hash checks and payload requests in order; live values and each payload have their own.
constexpr net::ChannelId kStepChannel = 1;
constexpr net::ChannelId kLiveChannel = 2;
constexpr net::ChannelId kPayloadChannels = net::ChannelId(1) << 63;
// Changes sync applies carry the other side's device and this agent number, so they never go back.
constexpr uint16_t kSyncAgent = 0xFFFF;

struct SyncConfig {
    // The main node holds every machine's tree; a machine holds its own.
    bool main = false;
    // A machine's session file: who it is to the main node and the steps the main node has not saved; none keeps them in memory.
    std::string session_file;
    Timing timing;
};

// The library's sync: the system dv.sync applies what arrived, right after dv.network; an end-of-step hook sends this step's changes.
class TreeSync {
public:
    TreeSync(World& w, net::Links& links, SyncConfig config = {});
    ~TreeSync();
    TreeSync(const TreeSync&) = delete;
    TreeSync& operator=(const TreeSync&) = delete;

    // A machine: its tree holds the main node's copy and is live. The main node: that machine has joined.
    bool joined() const;
    bool joined(Id machine) const;
    // A machine: the main node's run its world holds and the last main-node step it applied.
    uint64_t run() const { return run_; }
    uint64_t main_step() const;
    // A machine: its steps the main node has not saved yet, kept to send again.
    size_t outbox() const { return outbox_.size(); }
    // Elements whose changes wait for the pushed payloads they name.
    size_t held() const { return waiting_.size(); }
    // Elements the hash check repaired here.
    uint64_t repairs() const { return repairs_; }
    // A machine: whether its last join caught up on what changed, rather than took a snapshot.
    bool caught_up() const { return caught_up_; }
    // Payload bytes that arrived here, past the bases they extend.
    uint64_t payload_bytes() const { return payload_bytes_; }
    // Asks the other side for a payload this world lacks.
    void want(Hash128 h);
    // Returns once the session file is on disk.
    void flush_storage();
    // What this side's sync knows of each peer, for reports.
    std::string describe() const;
    // What sync knows of one element: each peer's tree and held bit, an own change, a hold, and its bucket's cached and fresh hash sums.
    std::string describe(Id id);

private:
    struct Disk;
    enum class Sent : uint8_t { Done, Wait, Refused };
    // A payload to send, the version it extends, and its channel: a growing payload's versions share one, so each finds its base.
    struct PayloadOut {
        Hash128 hash, base;
        net::ChannelId channel = 0;
    };
    // A step on its way in: its sender's step, how far the sender had applied this side's steps, and how far that was saved.
    struct StepIn {
        uint64_t step = 0, applied = 0, saved = 0;
        std::vector<std::byte> frames;
    };
    // The other end of one star connection, from this side.
    struct Peer {
        Id machine;
        net::LinkId link = 0;
        net::LinkEpoch epoch = 0;
        bool joined = false, welcomed = false, in_step = false;
        // The other side's last step applied here and, on the main node, the last one saved.
        uint64_t applied = 0, saved = 0;
        uint64_t told_applied = 0, told_saved = 0, last_send = 0, summary_at = 0;
        // On the main node the machine's session; on a machine its steps the main node had applied when it joined, and its last step handed to the link.
        uint64_t session = 0, resend_after = 0, sent_through = 0;
        // Main-node step and machine step of each machine step applied, until saved.
        std::deque<std::pair<uint64_t, uint64_t>> applied_at;
        // Elements of the tree the other side holds.
        IdSet held;
        std::unordered_set<uint64_t> structure;
        SendQueue values, live;
        // Live elements: the step of their last change and the live components that changed.
        std::unordered_map<uint64_t, std::pair<uint64_t, std::vector<TypeId>>> settling;
        std::deque<std::shared_ptr<const std::vector<std::byte>>> unsent;
        std::deque<PayloadOut> payloads;
        std::unordered_set<Hash128, Hash128Hash> has;
        std::unordered_map<Hash128, net::ChannelId, Hash128Hash> chains;
        size_t types_sent = 0;
        uint64_t registry_seen = 0;
        BucketSums sums;
        StepIn in;
    };
    struct HeldFrame {
        uint64_t step = 0, applied = 0;
        std::vector<std::byte> bytes;
    };
    // An element's changes held until the pushed payloads they name arrive, and after the element it is placed under, when that one is held too.
    struct Waiting {
        uint64_t peer = 0, since = 0, after = 0;
        std::vector<HeldFrame> frames;
        std::vector<Hash128> missing;
        // The main node sent it whole meanwhile, without these changes, so it goes whole again once they apply.
        bool resend = false;
    };
    // A side's own changes by step, its place in the tree and each component by wire type: on a machine those the main node has not applied, on the main node its last.
    struct Own {
        uint64_t structure = 0;
        std::vector<std::pair<TypeId, uint64_t>> values;
        void value(TypeId wire, uint64_t at) {
            for (auto& [t, step] : values)
                if (t == wire) {
                    step = at;
                    return;
                }
            values.emplace_back(wire, at);
        }
    };
    // A step this machine encoded: its number, how far it had applied the main node's steps as it began, and its changes.
    struct OutStep {
        uint64_t step = 0, applied = 0;
        std::vector<std::byte> body;
    };

    void step(World& w);
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    std::vector<Peer*> joined_peers();
    void find_peers();
    void know_machine(Id machine);
    void join_main();
    Peer* peer_of(net::LinkId link);
    void arrive(Peer& p, const net::Arrival& a);
    void frame(Peer& p, Msg kind, Reader& r, std::span<const std::byte> whole);
    void refuse(const Peer& p, const std::string& what);

    void on_join(Peer& p, Reader& r);
    void snapshot(Peer& p, FrameWriter& f);
    void catch_up(Peer& p, FrameWriter& f, uint64_t since);
    void send_types(Peer& p, FrameWriter& f);
    void begin_step(Peer& p, FrameWriter& f, uint64_t step, uint64_t applied);
    void on_welcome(Peer& p, Reader& r);
    void on_typedef(Reader& r);
    void on_joined(Peer& p, Reader& r);
    void apply_step(Peer& p, StepIn& s);
    bool may_change(Peer& p, Msg kind, Id id, Reader r);
    void apply_frame(Peer& p, uint64_t step, uint64_t applied, std::span<const std::byte> whole);
    void apply_deletes(Peer& p, uint64_t applied, const std::vector<std::span<const std::byte>>& deletes);
    void send_again(Peer& p, Id id, TypeId t);
    uint64_t whole_through(const Peer& p) const;
    void mark_applied(Peer& p);
    void drop(Peer& p, Id id);
    void put_value(Id id, TypeId t, const std::vector<std::byte>& value);
    void apply_live(Peer& p, Reader& r);
    void forget_waits(std::span<const LoggedOp> ops);
    bool made_again(Peer& p, uint64_t applied, std::span<const std::byte> whole);
    bool holds_back(Peer& p, const StepIn& s, std::span<const std::byte> whole);
    void missing_in(Msg kind, Reader r, std::vector<Hash128>& missing);
    void release_waiting();
    void on_summary(Peer& p, Reader& r);
    void on_want_group(Peer& p, Reader& r);
    void on_group_hashes(Peer& p, Reader& r);
    void on_want_buckets(Peer& p, Reader& r);
    void on_bucket_data(Peer& p, Reader& r);
    void on_payload(Peer& p, const std::vector<std::byte>& bytes);
    void ask(Peer& p, Hash128 h, Hash128 base);
    void push(Peer& p, Hash128 h, Hash128 base);

    void note(Peer& p, std::span<const Change> changes, std::span<const LoggedOp> ops);
    void note_own(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void note_main(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void prune_own(uint64_t applied);
    void send(Peer& p);
    bool encode_step(Peer& p, FrameWriter& f);
    void write_create(Peer& p, Id id, FrameWriter& f, std::unordered_set<uint64_t>& sent);
    void write_values(Peer& p, Id id, const std::vector<TypeId>& types, FrameWriter& f);
    void offer(Peer& p, const TypeInfo& t, const void* value);
    void send_live(Peer& p);
    void send_summary(Peer& p);
    void queue(Peer& p, FrameWriter& f);
    void drain(Peer& p);
    void send_payloads(Peer& p);
    Sent send_record(Peer& p, net::ChannelId channel, net::DeliveryRule delivery, net::RecordKey key, uint8_t weight, net::RecordSourceHandle source);

    void replay_outbox(uint64_t after);
    bool send_outbox(Peer& p);
    void trim_outbox(uint64_t saved);
    void restore();
    void persist(uint64_t covers);

    bool in_tree(const Peer& p, Id id) const;
    // A machine numbers its steps past any it sent before a relaunch.
    uint64_t seq() const { return w_.step_number() + seq_offset_; }
    Author author_of(const Peer& p) const;
    bool own_pending(Id id, TypeId wire, uint64_t applied) const;
    bool own_structure(Id id, uint64_t applied) const;
    bool own_since(Id id, uint64_t applied) const;
    bool seen_deleted(Id id, uint64_t applied) const;
    uint64_t gap(const Peer& p);
    const LiveSync* live_policy(Id id);

    World& w_;
    Store& s_;
    net::Links& links_;
    SyncConfig config_;
    uint64_t run_ = 0, session_ = 0, seq_offset_ = 0, repairs_ = 0, publish_hook_ = 0;
    // The main node: the step its run began at. A machine: how far it had applied the main node's steps as this step began, and the run its outbox counts them in.
    uint64_t run_began_ = 0, applied_before_ = 0, outbox_run_ = 0;
    // The author this world's own code writes as, taken as each step's sync begins.
    Author own_author_;
    // Each machine's peer on the main node; the main node alone on a machine.
    std::unordered_map<uint64_t, std::unique_ptr<Peer>> peers_;
    std::unique_ptr<Peer> main_;
    std::deque<net::Arrival> inbox_;
    // Steps this machine encoded that the main node has not saved, by step; what goes out to the main node.
    std::deque<OutStep> outbox_;
    std::unordered_map<uint64_t, Own> own_;
    std::deque<std::pair<uint64_t, Id>> own_order_;
    std::unordered_map<uint64_t, Waiting> waiting_;
    std::unordered_map<Hash128, uint64_t, Hash128Hash> wanted_;
    std::vector<Hash128> wants_;
    uint64_t arrivals_seen_ = 0;
    // The snapshot being received, whose elements stay at Joined.
    std::unique_ptr<IdSet> snapshot_;
    bool types_changed_ = false, persist_dirty_ = false, caught_up_ = false;
    uint64_t payload_bytes_ = 0;
    ValueSteps value_steps_;
    ChangeIndex changes_;
    // The main node's next number for each device as this run began, from its save: every id below it it had, so one absent is deleted.
    std::vector<uint64_t> first_next_;
    BucketIndex index_;
    ListCache lists_;
    std::unique_ptr<Disk> disk_;
    // The session file's error last reported; 0 once a write succeeds again.
    int disk_error_ = 0;
    std::function<bool(Hash128, std::vector<std::byte>&)> local_backing_;
    Writer scratch_;
};

} // namespace dv::sync
