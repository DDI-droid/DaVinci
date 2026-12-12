#pragma once
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "davinci/access.hpp"
#include "davinci/input.hpp"
#include "davinci/sync_server.hpp"

namespace dv::sync {

// The iPad end: applies node steps at step begin and sends one numbered write batch at publish.
class Client {
public:
    // Takes the board's registry from the node, and with storage survives a relaunch.
    Client(World& w, uint64_t device_key, Timing timing = {}, std::string storage = {});
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    // A first link or a new one after a drop, with offline changes sent after joining.
    void connect(std::unique_ptr<Link> link);
    // Drops the link while the iPad keeps working, its changes waiting in the outbox.
    void disconnect();
    bool joined() const { return session_.joined; }
    // The board this device's world belongs to, or 0 before its first join.
    uint64_t board();
    // Turned away by the node: its world belongs elsewhere, so the app starts this board fresh.
    bool refused() const { return session_.refused; }
    bool online() const { return wire_.link && wire_.link->up() && !wire_.closed; }
    uint16_t device() const { return s_.device; }
    Id viewer() const { return session_.viewer; }
    uint64_t node_step() const { return session_.applied; }
    uint64_t run_id() const { return session_.run; }
    // Queues a valid device-to-node record, refusing local-only or backpressured input.
    bool send_input(const input::Input& record);
    // A node-to-device record applied in order, once even when its batch is repeated.
    std::function<void(World&, const input::Input&)> on_input;
    bool owns(Id id) const;
    // Asks the node for a payload, typically when an element naming it is about to be drawn.
    void want(Hash128 h);
    // Capability flags reported on joining, such as the render features the app supports.
    uint32_t capabilities = 0;
    // Elements the hash backstop had to repair, for tests that check nothing else missed them.
    uint64_t repairs() const { return repairs_; }
    // Node changes held back for pushed payloads, for tests that check the hold stays bounded.
    size_t held_changes() const;
    uint64_t bytes_sent() const { return wire_.lanes.bytes_sent(); }
    // Write batches and messages the node does not yet have on disk.
    size_t outbox() const { return outbox_.batches.size() + outbox_.msgs.size(); }
    // Returns once the session state handed to the background writer is on disk.
    void flush_storage();

private:
    struct Disk;
    // Where this device stands with the board: run, session epoch and node steps applied.
    struct Session {
        uint64_t run = 0, board = 0, epoch = 0, applied = 0, through = 0, types_held = 0, resume_base = 0;
        uint32_t resume_next = 0;
        Id viewer;
        bool joined = false, fresh_run = false, refused = false, types_changed = false;
    };
    // The current link and what of the outbox it has carried.
    struct Wire {
        std::unique_ptr<Link> link;
        std::vector<std::byte> in;
        Lanes lanes;
        bool closed = false, in_step = false;
        uint64_t batches_sent = 0, msgs_sent = 0;
        uint64_t input_sent = 0, input_acked = 0;
        std::vector<std::pair<Msg, std::vector<std::byte>>> step_ops;
    };
    // Changes the node does not have on disk yet, numbered and kept until acknowledged.
    struct Outbox {
        FrameWriter batch;
        Batches batches;
        MessageLog msgs;
        uint64_t node_applied = 0, live_count = 0, live_base = 0;
        // The last batch sealed, the last one the saved world holds, and when later ones sealed.
        uint64_t seal = 0, saved_seal = 0;
        std::deque<std::pair<uint64_t, uint64_t>> sealed;
        std::vector<std::pair<Id, uint32_t>> releases;
        // Ids the held batches create and delete, which the node must never send back, and every id they write.
        IdSet created, deleted, queued;
    };
    // Node messages applied here, marked per step so acknowledgements wait for this device's disk.
    struct FromNode {
        struct Mark {
            uint64_t step = 0, msgs = 0, through = 0, applied = 0, resume_base = 0;
            uint32_t resume_next = 0;
        };
        uint64_t msgs = 0, acked = 0;
        std::deque<Mark> marks;
        Mark saved;
    };
    // When a payload was last asked for, and how often.
    struct Asked {
        uint64_t at = 0;
        uint32_t tries = 0;
    };
    // Payloads the node has, ones it must still be sent, ones asked for, and transfers coming in.
    struct PayloadState {
        std::unordered_set<Hash128, Hash128Hash> known, owed;
        std::unordered_map<Hash128, Asked, Hash128Hash> wanted;
        // Pushed payloads held changes name, by the step they were first expected.
        std::unordered_map<Hash128, uint64_t, Hash128Hash> expected;
        Assembly downloads;
    };
    using Missing = std::unordered_set<Hash128, Hash128Hash>;
    // This device's writes to one of its elements since the last publish.
    struct Unpublished {
        std::vector<TypeId> types;
        bool parent = false, deleted = false;
    };
    // An own element's values only this world holds, as they were before a node copy was taken.
    struct Unsent {
        uint32_t number = 0;
        std::optional<Id> parent;
        std::vector<std::pair<TypeId, std::optional<std::vector<std::byte>>>> values;
    };
    struct HeldChange {
        Msg kind;
        uint64_t step = 0;
        std::vector<std::byte> op;
    };
    // Changes held until the payloads they name arrive: a whole copy, then the latest per part.
    struct Waiting {
        std::vector<HeldChange> changes;
        std::vector<std::byte> live;
        Missing missing;
        uint64_t since = 0;
    };

    void step_begin();
    void receive();
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void note_step(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void note_unpublished();
    void flush_state();
    void flush_live();
    void backstop();
    void bind_types();
    void handle(Msg kind, Reader& r);
    void on_welcome(Reader& r);
    void on_typedef(Reader& r);
    void on_step_end(Reader& r);
    void on_joined(Reader& r);
    void track_outbox();
    void reconcile(Id id, bool include_own, std::vector<Id>& gone, std::vector<Id>& upload);
    bool own_below(Id id) const;
    void resume_outbox();
    void resume_payloads();
    void on_reliable(Reader& r);
    void on_ack(Reader& r);
    void on_input_batch(Reader& r);
    void on_input_ack(Reader& r);
    void queue_input_ack();
    void transmit_input();
    void on_refused(Reader& r);
    void on_live(Reader& r);
    void on_request(Reader& r);
    void on_result(Reader& r);
    void on_summary(Reader& r);
    void on_step_begin(Reader& r);
    void on_group_hashes(Reader& r);
    void on_bucket_data(Reader& r);
    std::vector<Id> take_range(Reader& r, uint32_t n);
    Id take_entry(Reader& r, bool anchor);
    void reconcile_bucket(uint32_t b, const std::vector<Id>& got, bool include_own, std::vector<Id>& gone, std::vector<Id>& upload);
    void on_want_group(Reader& r);
    void on_want_buckets(Reader& r);
    void on_blob_want(Reader& r);
    void on_blob_chunk(Reader& r);
    bool accept(Id id) const;
    bool decided_before(uint16_t requester, uint64_t req, uint64_t digest, Status& st) const;
    void adopt_authority(Id id, const Reader& element);
    bool keeps_own(Id id, const Reader& element);
    void apply_remote(Msg kind, Reader& r, uint64_t step);
    void apply_value(Id id, TypeId t, Reader& r, uint64_t step, bool live);
    bool read_value(TypeId t, Reader& r, std::vector<std::byte>& value) const;
    void put_value(Id id, TypeId t, const std::vector<std::byte>& value);
    void apply_live(Reader& r);
    using HeldElements = std::unordered_set<uint64_t>;
    using Parts = std::unordered_set<uint32_t>;
    bool held_here(Hash128 h);
    void note_missing(TypeId t, const std::vector<std::byte>& value, Missing& missing);
    void note_missing_in(Reader r, uint32_t count, Missing& missing, const Parts* replaced = nullptr);
    void element_missing(const std::vector<std::byte>& element, Missing& missing, const Parts* replaced);
    void live_missing(const std::vector<std::byte>& frame, Missing& missing);
    bool waits(Id id);
    Id change_target(Msg kind, const std::vector<std::byte>& op, Missing* missing);
    HeldElements held_in(const std::vector<std::pair<Msg, std::vector<std::byte>>>& ops);
    bool hold_back(Msg kind, const std::vector<std::byte>& op, uint64_t step, const HeldElements& held);
    void queue_change(Waiting& wt, HeldChange change);
    void refresh_missing(Id id, Waiting& wt);
    void drop_named(Id id, Missing& missing);
    void expect(const Missing& missing);
    bool hold_back_live(Id id, Reader frame);
    bool hold_back_element(Id id, Reader element, uint64_t step);
    void take_element(Id id, Id parent, Reader& r);
    Unsent unsent_writes(Id id) const;
    void restore_unsent(Id id, const Unsent& kept);
    void place_element(Id id, Id parent, Reader& r);
    void overlay_queued(Id id);
    void apply_queued(Msg kind, Reader& r, uint32_t number);
    void overlay_element(Reader& r);
    bool stalled(const Waiting& wt) const;
    void release_waiting(const std::function<bool(Hash128)>& here);
    void release_ready();
    bool needed(Hash128 h, const Missing& waited) const;
    void apply_hide(Reader& r);
    void recheck_anchors();
    void set_anchor(Id id);
    void drop(Id id);
    void strip_to_placement(Id id);
    void hold(Id id);
    void release_holders();
    void forget_pending(Id id);
    void retry_wants();

    void write_owned_ops(std::span<const LoggedOp> ops, std::vector<std::pair<Id, TypeId>>& sent);
    void queue_owned_changes(std::span<const Change> changes, const std::vector<std::pair<Id, TypeId>>& sent);
    void send_requests();
    size_t write_values(Id id, const std::vector<TypeId>& types);
    size_t write_set(Id id, TypeId t);
    void write_create(Id id);
    size_t send_live(Id id, const std::vector<TypeId>& types);
    const LiveSync* live_policy(Id id);
    void send_releases();
    void offer_payloads(const TypeInfo& t, const void* value, bool every_field = false);
    void push(Hash128 h);
    void message(Msg kind, const Writer& body);
    void seal_batch();
    uint64_t world_seal();
    void transmit();
    void acknowledge_node();
    void mark_step();

    void restore();
    void persist();
    void save_wire_names(Writer& w) const;
    static bool load_wire_names(Reader& r, std::vector<std::pair<TypeId, TypeId>>& names);
    void report_disk_failure();

    uint16_t owner_of(Id id) const;
    uint32_t number_of(Id id) const;
    Authority incoming_authority(Reader peek) const;
    void set_applied(uint64_t step);
    uint64_t held_sum(uint32_t b);
    uint64_t owned_sum(uint32_t b);
    void mark_dirty(Id id);
    bool connected() const { return session_.joined && online(); }
    // The clock this device times itself by: downloads, wants, payload grace, send cadence.
    uint64_t now() const { return w_.step_number(); }

    World& w_;
    Store& s_;
    uint64_t key_;
    Timing timing_;
    std::string storage_;
    std::unique_ptr<Disk> disk_;
    Session session_;
    Wire wire_;
    Outbox outbox_;
    FromNode from_node_;
    input::Stream input_out_;
    input::Receiver input_in_;
    PayloadState payloads_;
    bool persist_dirty_ = false, disk_failing_ = false;
    uint64_t repairs_ = 0;
    BucketIndex index_;
    // Own elements the node changed past the saved world, whose copy this device takes once.
    IdSet anchors_, holding_, node_newer_, placeholders_;
    std::unordered_map<uint64_t, Unpublished> unpublished_;
    // Placements held, and those kept over this device's own elements, rechecked after a catch-up.
    std::vector<Id> holders_, anchor_list_;
    std::function<bool(Hash128, std::vector<std::byte>&)> local_backing_;
    std::unordered_map<uint64_t, Authority> moved_;
    std::unordered_map<uint64_t, Waiting> waiting_;
    ValueSteps value_steps_;
    SendQueue state_q_, live_q_;
    AccessTags tags_{w_};
    ListCache lists_;
    StructureMarks structural_;
    BucketSums held_sums_, owned_sums_;
    uint64_t hook_begin_ = 0, hook_publish_ = 0;
    TypeId t_auth_ = kNoType, t_live_ = kNoType, t_place_ = kNoType;
    Writer scratch_;
};

} // namespace dv::sync
