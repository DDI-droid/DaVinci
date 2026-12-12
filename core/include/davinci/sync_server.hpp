#pragma once
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "davinci/input.hpp"
#include "davinci/payloads.hpp"
#include "davinci/session.hpp"

namespace dv::sync {

// The sync counters for one paired device.
struct Paired {
    uint64_t last_seq = 0;
    uint64_t epoch = 0;
    uint64_t msgs_in = 0;
    uint64_t msgs_out = 0;
    uint64_t msgs_acked = 0;
};

enum class RequestStage : uint8_t { Waiting, Sent, Moving, Answered };

// A request the node holds, saved, until its owner decides and its requester hears; a move lists all its elements.
struct PendingRequest {
    Id target, parent;
    uint64_t first = 0, req = 0;
    uint64_t order = 0;
    // The step the owner answered at; the requester's board step when it made the request.
    uint64_t step = 0, sent = 0;
    // A started move: the step from which it completes from the node's copy.
    uint64_t deadline = 0;
    Hash128 value;
    TypeId type = kNoType;
    uint32_t number = 0;
    uint16_t requester = 0, owner = 0, device = 0;
    ReqOp op = ReqOp::Set;
    RequestStage stage = RequestStage::Waiting;
    Status status = Status::Applied;
    uint8_t pad[7] = {};
};

// A held request's child per payload its value names, keeping that payload saved until it ends.
struct HeldPayload {
    Hash128 hash;
};

// An owner's answer that reached a restarted node before its request, kept for the request.
struct HeldDecision {
    uint64_t req = 0, digest = 0, step = 0;
    uint16_t requester = 0, owner = 0;
    Status status = Status::Applied;
    uint8_t pad[3] = {};
};

// The node end: applies arrived frames at step begin and sends the step's changes at publish.
class Server {
public:
    Server(World& w, uint64_t board_id, Timing timing = {});
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    void attach(std::unique_ptr<Link> link);
    // Runs when a viewer joins, before its snapshot is built, so code can set audiences first.
    std::function<void(World&, Id viewer)> on_join;
    size_t connected() const;
    uint64_t run_id() const { return run_; }
    Id viewer_of(uint16_t device) const;
    // Queues to a live owner; absent owners receive a source notice and full streams backpressure.
    bool send_input(uint16_t device, const input::Input& record);
    // Handles node-owned inputs after the receiver orders them; remote owner relay is a later step.
    std::function<void(World&, uint16_t, const input::Input&)> on_input;
    // Elements the hash backstop had to repair, for tests that check nothing else missed them.
    uint64_t repairs() const { return repairs_; }
    // Bytes received that no step has applied yet, for tests that check the bound.
    size_t unapplied() const;

private:
    struct Peer;
    struct Rx;
    struct Hello;
    struct Acked {
        uint64_t step = 0, batches = 0, msgs = 0;
    };
    // What the node keeps per device across its connections.
    struct Device {
        uint64_t applied = 0, msgs_in = 0, paired_after = 0;
        input::Receiver input_in;
        input::Stream input_out;
        MessageLog out;
        std::unordered_map<uint64_t, Id> carries;
        std::unordered_map<uint64_t, uint64_t> message_of;
        std::deque<Acked> acks;
        Acked durable;
        Assembly uploads;
        BucketSums owned;
        // Elements each applied batch wrote, until the device's saved world holds that batch.
        std::deque<std::pair<uint64_t, std::vector<Id>>> after_save;
        // The highest seal applied from the device, which a restored iPad seals past.
        uint64_t last_seal = 0;
        bool known = false;
    };
    struct Arrived {
        uint64_t serial = 0;
        std::vector<std::byte> frame;
    };
    // Frames that apply together: one frame, or a write batch from WriteBegin through WriteEnd.
    struct Unit {
        uint64_t serial = 0;
        std::vector<size_t> frames;
        size_t bytes = 0;
        bool whole = true;
    };
    struct Incoming {
        uint16_t requester = 0;
        uint64_t req = 0;
        ReqOp op = ReqOp::Set;
        Id target, parent;
        TypeId type = kNoType;
        uint32_t number = 0;
        uint16_t device = 0;
        uint64_t step = 0;
        const std::byte* data = nullptr;
        size_t size = 0;
    };
    struct Missing {
        uint16_t device = 0;
        uint64_t since = 0, asked = 0;
        size_t turn = 0;
    };
    enum class View : uint8_t { Own, Shown, Hidden, Anchor };
    // A link waits for its Hello, then for its pairing on disk, joins, goes live, fails or closes.
    enum class Stage : uint8_t { Attached, Pairing, Joining, Live, Failed, Closed };

    void restore_pending();
    bool internal(Id id) const;
    void redeliver(uint16_t device_number);
    void answer_gone();
    static void write_request_content(Writer& w, const Incoming& q);
    uint64_t request_digest(const Incoming& q);
    void keep_decision(uint16_t owner, uint16_t requester, uint64_t req, uint64_t digest, Status st);
    bool use_decision(const Incoming& q);
    void expire_decisions();
    void attach_receiver(Peer& p);
    void wake_receiver();
    void take_inbox();
    void apply_arrived();
    size_t apply_share() const;
    Unit unit_at(size_t i) const;
    void apply_unit(const Unit& unit, std::vector<uint8_t>& consumed);
    void apply_frame(Peer* p, const std::vector<std::byte>& frame);
    void save_counts();
    void settle_received();
    void queue_node_requests();
    Peer* peer_by_serial(uint64_t serial);
    void drop_closed_peers();

    void step_begin();
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void sweep_unneeded();
    void track_structure(std::span<const LoggedOp> ops, uint64_t label);
    void track_changes(std::span<const Change> changes, uint64_t label);
    void mark_subtree(Id id, uint64_t label);
    void send_types(Peer& p);
    float step_rate();

    void handle(Peer& p, Msg kind, Reader& r);
    static Hello read_hello(Reader& r);
    void on_hello(Peer& p, Reader& r);
    void close_others(const Peer& p, uint64_t key);
    void wait_for_pairing(Peer& p, Reader frame);
    bool start_session(Peer& p, Id device, const Hello& h);
    void open_connection(Peer& p, uint32_t caps);
    void resume_traffic(Peer& p);
    void on_write_begin(Peer& p, Reader& r);
    void on_write_end(Peer& p);
    void on_reliable(Peer& p, Reader& r);
    void on_ack(Peer& p, Reader& r);
    void on_input_batch(Peer& p, Reader& r);
    void on_input_ack(Peer& p, Reader& r);
    void queue_input_ack(Peer& p);
    bool notify_input_not_delivered(const input::Input& record);
    void send_inputs(Peer& p);
    void acknowledged(uint16_t device, uint64_t upto);
    void on_live(Peer& p, Reader& r);
    bool read_state_op(Msg kind, Reader& r, Incoming& q, uint32_t& number, std::vector<std::byte>& value);
    void on_state_op(Peer& p, Msg kind, Reader& r);
    void apply_owner_write(Peer& p, Incoming& q, TypeId sent_type);
    void on_create(Peer& p, Reader& r);
    bool may_upload(const Peer& p, Id id, Id parent, bool fresh);
    void refuse_owner_write(Peer& p, Incoming& q);
    void send_node_copy(Peer& p, Id id);
    bool accept_new(Peer& p, Id id, const Reader& element);
    bool adopt_unsaved(Peer& p, Id id, const Reader& element);
    void on_request(Peer& p, Reader& r);
    Incoming read_request(Reader& r, uint16_t requester);
    void on_result(Peer& p, Reader& r);
    void on_release(Peer& p, Reader& r);
    void on_summary(Peer& p, Reader& r);
    void on_group_hashes(Peer& p, Reader& r);
    void on_bucket_data(Peer& p, Reader& r);
    void on_want_group(Peer& p, Reader& r);
    void on_want_buckets(Peer& p, Reader& r);
    void on_blob_want(Peer& p, Reader& r);
    void on_blob_chunk(Peer& p, Reader& r);
    Id find_paired(uint64_t key);
    Id pair(uint64_t key);
    Id paired_element(uint16_t device) const;
    Paired paired(uint16_t device) const;
    void put_paired(uint16_t device, const Paired& pr);
    void welcome(Peer& p, const Hello& h, bool same_run);
    void write_welcome(Peer& p, uint64_t world_seal);
    bool upgrade_incoming(Incoming& q, std::vector<std::byte>& buf);

    Device& device(uint16_t d);
    void message(uint16_t to, Id pending, const PendingRequest& pr);
    void log_message(uint16_t to, Id pending, Msg kind, const Writer& body);
    void forget_messages(Id pending);
    void forget_message(Device& d, Id pending);
    void record_acks(Peer& p, uint64_t label);

    void route(const Incoming& q);
    bool valid(const Incoming& q) const;
    bool permitted(const Incoming& q);
    bool stale_live(Id id, TypeId t);
    Status decide_on_node(const Incoming& q);
    bool apply_request(const Incoming& q);
    void forward(const Incoming& q, uint16_t owner);
    bool merge(const Incoming& q, uint16_t owner);
    void stash(PendingRequest& pr, const Incoming& q);
    void hold_payloads(Id pending, const Incoming& q);
    void drop_pending(Id pending);
    void on_move(const Incoming& q);
    bool known_device(uint16_t d);
    std::vector<Id> move_ids(const PendingRequest& pr);
    Handover handover_of(const PendingRequest& pr);
    uint64_t deadline_steps(const PendingRequest& pr);
    void start_queued_moves();
    void start_move(Id pending);
    bool track_move(Id pending, const PendingRequest& pr);
    void advance_moves();
    void advance_move(Id pending);
    void ask_release(uint16_t owner, Id pending, uint16_t to, const std::set<uint64_t>& ids);
    void handed_over(Id pending, Id id, uint16_t owner);
    void complete_handoff(Id pending);
    void end_move(Id pending, const PendingRequest& pr);
    void dispatch(Id pending);
    void retarget(Id pending, PendingRequest& pr);
    void dispatch_for(uint16_t owner);
    Id hold(const Incoming& q, uint16_t owner, RequestStage stage);
    const PendingRequest* pending(Id e) const;
    Incoming incoming_of(const PendingRequest& pr);
    void answer(Id pending, Status st, uint64_t step);
    void answer_now(const Incoming& q, Status st);
    void notice_dropped(Status st, uint64_t step, Id target, TypeId type, ReqOp op);
    void deliver_answers(uint16_t requester);
    void put_pending(Id e, const PendingRequest& pr);
    bool away(uint16_t device);
    bool settled(uint16_t device);
    void advance_durable();

    void complete_move(Id id, uint16_t to);
    void fix_authority(Id id);
    void cleanup(Peer& p);
    void close_link(Peer& p);
    void set_anchor(Peer& p, Id id, bool on);
    void recheck_anchors(Peer& p);
    void anchor_chain(Peer& p, Id from);
    void hold_named_parent(Peer& p, Id parent);
    void place_ancestors(Peer& p, Id id, IdSet& placed);
    void follow_own_move(Peer& p, Id id);
    bool owns_below(uint16_t device, Id id) const;
    void mark_away(Id device_element);
    void refuse(Peer& p, Refusal why);
    void end_saved_connections();
    void stream_step(Peer& p, uint64_t label, std::span<const Change> changes, std::span<const LoggedOp> ops);
    void stream_op(Peer& p, const LoggedOp& lo);
    void queue_change(Peer& p, const Change& c, uint64_t label);
    size_t drain_sends(Peer& p, size_t budget);
    size_t send_next(Peer& p);
    void catch_up_from(Peer& p, uint64_t since);
    size_t send_joined(Peer& p);
    size_t send_values(Peer& p, Id id, const std::vector<TypeId>& types);
    size_t send_live(Peer& p, Id id, const std::vector<TypeId>& types, uint64_t label);
    const LiveSync* live_policy(const Peer& p, Id id);
    template <class F> void each_in_view(Peer& p, F&& f);
    void mark_owned_ancestors(uint16_t device, IdSet& needed);
    void send_snapshot(Peer& p, uint64_t base, uint32_t next);
    size_t write_range(Peer& p, uint32_t& next, uint32_t end, bool include_own, FrameWriter& f);
    void expand_catch_up(Peer& p, uint64_t since);
    size_t room(Peer& p);
    void send_catch_up(Peer& p, uint64_t since);
    void queue_element(Peer& p, Id id);
    void queue_frame(Peer& p, const FrameWriter& f);
    void queue_destroy(Peer& p, Id id);
    void queue_parent(Peer& p, Id id);
    void queue_remove(Peer& p, Id id, TypeId t);
    void queue_hide(Peer& p, Id id, bool keep);
    size_t write_element(Peer& p, Id id);
    size_t write_hide(Peer& p, Id id, bool keep);
    void send_subtree(Peer& p, Id id);
    void hide_subtree(Peer& p, Id id);
    size_t write_set(Peer& p, Id id, TypeId t);
    void offer_payloads(Peer& p, const TypeInfo& t, const void* value);
    void serve(Peer& p, Hash128 h, Hash128 base, uint64_t offset);
    void note_payloads(uint16_t from, const TypeInfo& t, const void* value);
    void pull_missing();
    bool visible(const Peer& p, Id id);
    bool allows(AudienceMode mode, Hash128 list, Id viewer);
    uint16_t owner_of(Id id) const;
    Id override_for(Id id, Id viewer) const;
    uint64_t bucket_sum(uint32_t b, Peer& p);
    uint64_t owned_sum(uint32_t b, uint16_t device);
    Peer* peer_of(uint16_t device);
    void mark_dirty(Id id);

    World& w_;
    Store& s_;
    uint64_t board_, run_;
    Timing timing_;
    std::vector<std::unique_ptr<Peer>> peers_;
    std::shared_ptr<Rx> rx_;
    std::deque<Arrived> arrived_;
    uint64_t next_serial_ = 0;
    uint64_t next_node_input_seq_ = 0;
    BucketIndex index_;
    ChangeIndex changes_;
    std::map<std::pair<uint64_t, uint64_t>, Id> overrides_;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> override_key_;
    std::vector<std::pair<Id, Id>> reverts_;
    ListCache lists_;
    std::unordered_map<uint64_t, Authority> moved_;
    std::unordered_map<uint64_t, uint16_t> auth_prev_;
    std::vector<uint16_t> rehomed_;
    bool targets_gone_ = false;
    std::unordered_map<uint16_t, Device> devices_;
    std::unordered_map<Hash128, uint16_t, Hash128Hash> origin_;
    std::unordered_map<Hash128, Missing, Hash128Hash> missing_;
    std::unordered_map<Hash128, std::vector<uint64_t>, Hash128Hash> waiters_;
    IdSet created_, deleted_;
    StructureMarks structural_;

    std::unordered_map<uint16_t, std::map<uint64_t, Id>> waiting_;
    std::unordered_map<uint16_t, Id> last_waiting_;
    std::unordered_map<uint16_t, std::vector<Id>> answered_;
    // A started move: its elements, those an old owner still holds, the owners asked, and whether one never handed over.
    struct Handoff {
        std::vector<Id> ids;
        std::map<uint16_t, std::set<uint64_t>> holding;
        std::set<uint16_t> asked;
        bool missed = false;
    };
    std::map<uint64_t, Handoff> handoffs_;
    // Each element of a started move, to its move.
    std::unordered_map<uint64_t, Id> moving_;
    // Moves waiting in arrival order for an earlier move on any of their elements; started moves an element of which went.
    std::map<uint64_t, Id> queued_moves_;
    std::vector<Id> broken_moves_;
    uint64_t next_order_ = 1, next_stale_ = 0, repairs_ = 0;

    uint32_t steps_ = 0;
    TypeId t_auth_ = kNoType, t_over_ = kNoType, t_aud_ = kNoType, t_live_ = kNoType;
    TypeId t_paired_ = kNoType, t_pending_ = kNoType, t_held_ = kNoType, t_place_ = kNoType, t_decided_ = kNoType;
    std::map<std::tuple<uint16_t, uint64_t, uint64_t>, Id> decisions_;
    uint64_t hook_begin_ = 0, hook_publish_ = 0;
    Writer scratch_;
};

} // namespace dv::sync

DV_FIELDS(dv::sync::Paired, last_seq, epoch, msgs_in, msgs_out, msgs_acked)
DV_SPARSE(dv::sync::Paired)
DV_FIELDS(dv::sync::PendingRequest, target, parent, first, req, order, step, sent, deadline, value, type, number, requester, owner, device, op, stage,
          status, pad)
DV_SPARSE(dv::sync::PendingRequest)
DV_FIELDS(dv::sync::HeldPayload, hash)
DV_SPARSE(dv::sync::HeldPayload)
DV_FIELDS(dv::sync::HeldDecision, req, digest, step, requester, owner, status, pad)
DV_SPARSE(dv::sync::HeldDecision)
