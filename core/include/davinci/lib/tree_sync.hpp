#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/ipad_code/ipad_code.hpp"
#include "davinci/net/links.hpp"
#include "davinci/session.hpp"
#include "davinci/steady.hpp"

namespace dv::share {
class Share;
}
namespace dv::tree_systems {
class Follower;
}

// Each machine's tree and the main node's copy kept the same over the star connection: the copy is the truth, a machine's tree that copy with its own changes not yet done.
namespace dv::sync {

// The step channel carries steps, joining, hash checks and payload requests in order; live values have their own, and so has a payload that is big, was asked for or extends another.
constexpr net::ChannelId kStepChannel = 1;
constexpr net::ChannelId kLiveChannel = 2;
constexpr net::ChannelId kPayloadChannels = net::ChannelId(1) << 63;
// All other payloads go on these two, a full board's on the first and what is new on the second: their records hold several, each after its length.
constexpr net::ChannelId kBoardPayloads = kPayloadChannels;
constexpr net::ChannelId kNewPayloads = kPayloadChannels | 1;
// Changes sync applies carry the other side's device and this agent number, so they never go back.
constexpr uint16_t kSyncAgent = 0xFFFF;

struct SyncConfig {
    // The main node holds every machine's tree; a machine holds its own.
    bool main = false;
    // The board: on the main node the one it holds, on a machine the one its saved world and session file belong to; 0 while it has neither.
    uint64_t board = 0;
    // A machine's session file: who it is to the main node and the steps the main node has not saved; none keeps them in memory.
    std::string session_file;
    // On an iPad: runs agents' code. Only an app with ipad_code in it has that.
    decltype(&ipad_code::add) run_code = nullptr;
    // On the main node: how many entities of a full board go to a machine in one step, and twice as many as dv.share gives to one that joins others.
    size_t piece = 1000;
    Timing timing;
};

// What the main node did with one change a machine sent: taken, or refused and why.
struct Judged {
    enum class Why : uint8_t { Taken, Tie, Gone, PlaceGone, Loop, MadeAgain, BytesGone };
    Id machine;
    // The machine's step, and the last main-node step the change was made with; for a delete, the step its top element's delete was made with.
    uint64_t step = 0, applied = 0;
    Msg kind = Msg::Set;
    Id id;
    // Create and Parent: the place; Destroy: the element whose subtree was judged; Set and Remove: the main node's type.
    Id place;
    TypeId type = kNoType;
    Why why = Why::Taken;
    // Tie: the element whose main-node change it overlaps, and that change's step.
    Id overlap;
    uint64_t overlap_step = 0;
};

// Which id numbers of a machine's the main node holds back: as many ranges as the cursor has room for, the closest joined beyond that.
void set_held(SyncCursor& cursor, std::vector<uint64_t> counters);
bool is_held(const SyncCursor& cursor, uint64_t counter);

// The library's sync: the system dv.sync applies what arrived, right after dv.network; dv.sync.send sends this step's changes at its end.
class TreeSync {
public:
    TreeSync(World& w, net::Links& links, SyncConfig config = {});
    ~TreeSync();
    TreeSync(const TreeSync&) = delete;
    TreeSync& operator=(const TreeSync&) = delete;

    // A machine: its tree is live, with what has come of the main node's copy; BoardJoined says that all of it has. The main node: that machine has joined.
    bool joined() const;
    bool joined(Id machine) const;
    // A machine: the main node's run its world holds and the last main-node step it applied.
    uint64_t run() const { return run_; }
    uint64_t main_step() const;
    // The board the main node holds, or this machine's world belongs to: 0 on a machine without a saved world until its first join.
    uint64_t board() const { return config_.board; }
    // A machine turned away because its world belongs to another board: the board the main node holds. 0 otherwise.
    uint64_t other_board() const { return other_board_; }
    // A machine: the number its next step goes out with, and the last main-node step its tree holds whole, which changes made now carry.
    uint64_t next_step() const { return std::max(seq(), last_cut_ + 1); }
    uint64_t made_with() const { return seen(); }
    // A machine: its steps the main node has not saved yet, kept to send again.
    size_t outbox() const { return outbox_.size(); }
    // A machine: whether the main node has saved all that this world changed through this step of its own.
    bool saved_through(uint64_t step) const { return w_.step_number() > step && (outbox_.empty() || outbox_.front().made > step); }
    // Elements whose changes wait for the pushed payloads they name.
    size_t held() const { return waiting_.size(); }
    // Payloads this side goes on asking for.
    size_t wanted() const { return wanted_.size(); }
    // Times this side asked for a payload.
    uint64_t asks() const { return asks_; }
    // A machine: elements of the main node's copy it keeps out of its tree until their place is back.
    size_t hidden() const { return hidden_.size(); }
    std::vector<Id> hidden_ids() const;
    // Elements the hash check repaired here.
    uint64_t repairs() const { return repairs_; }
    // A machine: whether its last join caught up on what changed, rather than took a snapshot.
    bool caught_up() const { return caught_up_; }
    // Payload bytes that arrived here, past the bases they extend.
    uint64_t payload_bytes() const { return payload_bytes_; }
    // Records of payloads that arrived here.
    uint64_t payload_records() const { return payload_records_; }
    // Asks the other side for a payload this world lacks.
    void want(Hash128 h);
    // Returns once the session file is on disk.
    void flush_storage();
    // What dv.sync and dv.sync.send run, for code that replaces one of them and puts it back.
    void step();
    void publish();
    // What this side's sync knows of each peer, for reports.
    std::string describe() const;
    // What sync knows of one element: each peer's tree and held bit, an own change, a hold, and its bucket's cached and fresh hash sums.
    std::string describe(Id id);
    // The main node: hears each machine change it took or refused.
    std::function<void(const Judged&)> on_judged;

private:
    struct Disk;
    enum class Sent : uint8_t { Done, Wait, Refused };
    // What goes first: what the other side asked for, then what is new, then the rest of a full board.
    enum class Turn : uint8_t { Asked, New, Board };
    // A payload to send, and the version it extends.
    struct PayloadOut {
        Hash128 hash, base;
        Turn turn = Turn::New;
        // Lives until its last byte has left; until the other side has it when it goes with others, as what follows on another channel could overtake it.
        std::shared_ptr<const void> leaving;
    };
    // A step on its way in: its sender's step, how far the sender had applied this side's steps, and how far that was saved.
    struct StepIn {
        uint64_t step = 0, applied = 0, saved = 0;
        std::vector<std::byte> frames;
    };
    // On a machine, how far the main node had read its steps for what follows: per element where that ends earlier, and whether what follows is the main node's state rather than its own changes.
    struct Mark {
        uint64_t read = 0;
        std::unordered_map<uint64_t, uint64_t> through;
        bool state = false;
        uint64_t of(Id id) const {
            const auto found = through.find(id.v);
            return found == through.end() ? read : found->second;
        }
    };
    template <class T> using Lowest = std::priority_queue<T, std::vector<T>, std::greater<>>;
    // A full board on its way to a machine that joined.
    struct Board {
        Vec3d looks_at;
        TypeId placed = kNoType;
        // How many buckets were looked through, and what they had that the machine lacks, by its distance.
        uint32_t looked = 0;
        Lowest<std::pair<double, uint64_t>> nearest;
        // Lives until the last step has left for the network.
        std::weak_ptr<const void> leaving;
    };
    // The other end of one star connection, from this side.
    struct Peer {
        Id machine;
        net::LinkId link = 0;
        net::LinkEpoch epoch = 0;
        bool joined = false, welcomed = false, in_step = false;
        // On the main node the machine's steps done and saved; on a machine the main node's last step applied.
        uint64_t applied = 0, saved = 0;
        // On the main node the machine's last step read; on a machine how far the main node had read its steps when it joined.
        uint64_t read = 0;
        uint64_t told_applied = 0, told_saved = 0, last_send = 0, summary_at = 0;
        // On the main node, what its save says it had done and held back of the machine's as this run began.
        SyncCursor resumed;
        // On the main node, whether it decided more of the machine's changes since it last said how far it read them.
        bool untold = false;
        // On the main node the machine's session; on a machine the main node's done mark as it joined, and its last step handed to the link.
        uint64_t session = 0, resend_after = 0, sent_through = 0;
        // Main-node step and machine step done, until saved.
        std::deque<std::pair<uint64_t, uint64_t>> applied_at;
        // Elements of the tree the other side holds.
        IdSet held;
        std::unordered_set<uint64_t> structure;
        SendQueue values, live;
        ValueSteps value_steps;
        std::unique_ptr<Board> board;
        // Records of live values sent so far, and the last of them while it has not all left for the network.
        uint64_t live_records = 0;
        std::weak_ptr<const void> live_leaving;
        // Live elements: the step of their last change and the live components that changed.
        std::unordered_map<uint64_t, std::pair<uint64_t, std::vector<TypeId>>> settling;
        std::deque<std::shared_ptr<const std::vector<std::byte>>> unsent;
        // Payloads to send, by their turns.
        std::deque<PayloadOut> payloads;
        std::vector<std::pair<Hash128, Turn>> offered;
        // Payloads the other side has or is getting; one with a live token is still on its way out.
        SteadyMap<Hash128, std::weak_ptr<const void>, Hash128Hash> has;
        // This side's asks of this step.
        FrameWriter asks;
        // When its last record of any kind came.
        std::chrono::steady_clock::time_point came;
        // When, by clock_, the last payload came that no code here had fetched.
        uint64_t heard = 0;
        // When, by clock_, the last one that came with others was named, of what was new and of a full board; what was named before it and isn't here was passed over.
        uint64_t passed_new = 0, passed_board = 0;
        // Records of small payloads that came and wait to be taken in, in order, with the versions of what is in them: first what is new, then a full board's.
        std::deque<net::Arrival> new_to_take, board_to_take;
        // Versions whose base is still being checked.
        std::vector<net::Arrival> growing;
        // The channel each payload went on: a growing payload's versions share one, so each finds its base.
        SteadyMap<Hash128, net::ChannelId, Hash128Hash> chains;
        // The records of small payloads that the other side hasn't taken yet.
        std::vector<std::weak_ptr<const std::vector<std::byte>>> small_sent;
        size_t types_sent = 0;
        uint64_t registry_seen = 0;
        BucketSums sums;
        // How many buckets have been hashed since the join.
        uint32_t hashed = 0;
        // The hash check's answers to the record being read.
        FrameWriter check;
        // On the main node, the buckets the machine asked for.
        std::vector<uint32_t> buckets;
        StepIn in;
        // On the main node, entities whose state answers a refused change.
        std::unordered_set<uint64_t> answers;
        // On a machine, the mark of the state frames arriving outside a step, and the join it waits for the answer to.
        Mark mark;
        uint64_t join = 0;
    };
    // A payload that isn't here.
    struct Want {
        // When, by clock_, it was last asked for, or named by what brings it; 0 to ask now.
        uint64_t at = 0;
        // Steps from then until it is late.
        uint64_t wait = 0;
        // Whether code here reads it, rather than only a value or a held change naming it.
        bool read = false, near = false, near_cancelled = false;
        // Whether a full board brings it.
        bool board = false;
        // The entities whose held changes lack it.
        std::vector<uint64_t> holds;
    };
    // A held change: the step it came in, the first it may be from when that step stood for several, the main-node step it was made with, and on a machine how it applies.
    struct HeldFrame {
        uint64_t step = 0, from = 0, applied = 0;
        bool state = false;
        std::vector<std::byte> bytes;
    };
    // An element's changes held until the pushed payloads they name arrive; one placing it under an element a hold will make waits for that one.
    struct Waiting {
        uint64_t peer = 0, since = 0;
        std::vector<HeldFrame> frames;
        // What they lack, and how many of the first can go: up to the last after which no component's latest value lacks anything.
        std::vector<Hash128> missing;
        size_t go = 0;
    };
    // A full board on its way here, from its first piece on: what this machine had that hasn't come with it yet.
    struct Coming {
        bool began = false;
        std::unordered_set<uint64_t> had;
    };
    // A payload that is checked against its hash beside the steps.
    struct Check {
        Hash128 payload;
        Payloads::NewBytes bytes;
        uint64_t source_run = 0;
        bool sound = false;
        std::atomic<bool> done{false};
    };
    // A machine's own changes the main node has not decided: the step of its place in the tree and of each component, by wire type.
    struct Own {
        uint64_t structure = 0;
        std::vector<std::pair<TypeId, uint64_t>> values;
    };
    // The main node's changes a machine keeps beside its own pending ones, by wire type; they apply once those are decided.
    struct Kept {
        std::optional<Id> place;
        bool gone = false;
        std::vector<std::pair<TypeId, std::optional<std::vector<std::byte>>>> values;
    };
    // An element of the main node's copy whose place the machine's tree does not hold: its place, whether the main node holds it, its components.
    struct Hidden {
        Id parent;
        bool held = false;
        std::vector<std::pair<TypeId, std::vector<std::byte>>> values;
    };
    // A machine step the main node has not saved: its number, the main node's step it was made with, the world step it was made at, whether it came from the session file.
    struct OutStep {
        uint64_t step = 0, applied = 0, made = 0;
        bool restored = false;
        std::vector<std::byte> body;
    };

    std::vector<Peer*> joined_peers();
    void find_peers();
    void know_machine(Id machine);
    void join_main();
    Peer* peer_of(net::LinkId link);
    Peer* peer_by_machine(uint64_t machine);
    void arrive(Peer& p, net::Arrival& a);
    void frame(Peer& p, Msg kind, Reader& r, std::span<const std::byte> whole);
    void refuse(const Peer& p, const std::string& what);

    void on_join(Peer& p, Reader& r);
    void turn_away(Peer& p, uint64_t join, uint64_t board);
    void begin_board(Peer& p);
    void line_up(Board& b, Id id);
    void write_piece(Peer& p, FrameWriter& f);
    void write_end(Peer& p, FrameWriter& f, uint64_t step);
    void catch_up(Peer& p, FrameWriter& f, uint64_t since);
    void send_types(Peer& p, FrameWriter& f);
    void begin_step(Peer& p, FrameWriter& f, uint64_t step);
    void write_state(Peer& p, FrameWriter& f);
    void on_welcome(Peer& p, Reader& r);
    void on_typedef(Reader& r);
    void on_joined(Peer& p, Reader& r);
    void start(Peer& p);
    void write_cursor(Peer& p);
    void put_value(Id id, TypeId t, const std::vector<std::byte>& value);
    void apply_live(Peer& p, Reader& r);
    void forget_waits(std::span<const LoggedOp> ops);
    void missing_in(Msg kind, Reader r, std::vector<Hash128>& missing, const std::vector<TypeId>* replaced = nullptr);
    void count_missing(uint64_t v, Waiting& wt);
    bool lacking(const Waiting& wt, size_t n);
    bool in_check(Hash128 h) const;
    bool names(Msg kind, Reader r, Hash128 h);
    void hold(Waiting& wt, uint64_t step, uint64_t applied, bool state, std::span<const std::byte> whole);
    void release_waiting();
    bool made_by_hold(Id id, uint64_t peer) const;
    bool waits_for_place(const HeldFrame& f, uint64_t peer) const;
    uint64_t looped_hold() const;
    bool let_go(uint64_t v, bool all, std::unordered_set<uint64_t>& touched);
    void on_summary(Peer& p, Reader& r);
    void on_want_group(Peer& p, Reader& r);
    void on_group_hashes(Peer& p, Reader& r);
    void on_want_buckets(Peer& p, Reader& r);
    void send_buckets(Peer& p);
    bool hash_some(Peer& p);
    void on_bucket_data(Peer& p, Reader& r);
    Hash128 lacking_base(const net::Arrival& a);
    void take_in(Peer& p, size_t at_most);
    bool waits_for(Peer& p, Hash128 base, net::Arrival& a);
    size_t on_small_payloads(Peer& p, net::Arrival& a);
    void on_payload(Peer& p, net::Arrival& a, std::span<const std::byte> bytes);
    void put(Check& c);
    void put_checked();
    bool lacks(Hash128 h, Delivery d);
    Want& wanted(Hash128 h, uint64_t at);
    void came(Hash128 h);
    bool needed(Hash128 h, const Want& want) const;
    void ask(Peer& p, Hash128 h, Hash128 base);
    void ask_for_late();
    void push(Peer& p, Hash128 h, Hash128 base, Turn turn);

    // The main node: reading a machine's steps, judging each change against the main node's own.
    void read_step(Peer& p, StepIn& s);
    void take(Peer& p, uint64_t step, uint64_t applied, std::span<const std::byte> whole);
    void take_create(Peer& p, uint64_t step, uint64_t applied, Id id, std::span<const std::byte> whole);
    void take_move(Peer& p, uint64_t step, uint64_t applied, Id id, Id parent);
    void take_value(Peer& p, uint64_t step, uint64_t applied, Id id, TypeId t, const std::vector<std::byte>* value);
    void take_deletes(Peer& p, uint64_t step, std::vector<std::pair<Id, uint64_t>>& deletes);
    void judged(Peer& p, uint64_t step, uint64_t applied, Msg kind, Id id, Judged::Why why, Id place = {}, TypeId type = kNoType, Id overlap = {}, uint64_t at = 0);
    void answer(Peer& p, Id id, bool subtree);
    void write_answers(Peer& p, FrameWriter& f);
    void on_payload_gone(Peer& p, Hash128 h);
    void drop_holds(Peer& p);
    void update_done(Peer& p);
    void share_changes();
    void stamp_main();
    void stamp(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void stamp_one(Id id, TypeId t, uint64_t now);
    uint64_t place_step(Id id) const;
    uint64_t value_step(Id id, TypeId t) const;
    uint64_t any_step(Id id) const;
    bool seen_deleted(const Peer& p, Id id) const;

    // A machine: taking the main node's copy, with its own pending changes on top.
    void apply_step(Peer& p, StepIn& s);
    void take_mark(Reader& r, Mark& mark);
    void apply_main(Peer& p, uint64_t step, uint64_t through, bool state, std::span<const std::byte> whole);
    void take_element(Peer& p, Reader r, uint64_t step, uint64_t through, bool state);
    void take_place(Id id, Id parent);
    void destroy_tree(Id id);
    Id place_of(Id id) const;
    std::unordered_set<uint64_t> above_own() const;
    void drop_kept_place(Id id, bool mine);
    void keep_place(Id id, Id place, bool gone);
    void keep_value(Id id, TypeId wire, const std::vector<std::byte>* value);
    void apply_kept();
    void delete_kept();
    void hide(Id id, Id parent);
    uint64_t hash_kept(Id id);
    void keep_hidden(Id id, TypeId wire, const std::vector<std::byte>* value);
    void show(Id id);
    void show_hidden();
    void drop_hidden(Id id);
    void drop_hidden_under(Id id);
    void pin(const TypeInfo& t, const void* value, int delta);
    void unpin(Hidden& h);
    void replay_outbox(const Mark& mark);
    uint64_t own_place(Id id) const;
    bool takes_children(Id id) const;
    uint64_t own_value(Id id, TypeId wire) const;
    uint64_t seen() const;
    bool restored_names(Hash128 h);

    void cut(std::span<const Change> changes, std::span<const LoggedOp> ops);
    std::vector<LoggedOp> orphaned(std::span<const LoggedOp> ops);
    void note(Peer& p, std::span<const Change> changes, std::span<const LoggedOp> ops);
    void note_own(std::span<const Change> changes, std::span<const LoggedOp> ops, uint64_t at);
    void prune_own(uint64_t applied);
    void rebuild_own(uint64_t done);
    void send(Peer& p);
    bool encode_step(Peer& p, FrameWriter& f, uint64_t step, uint64_t applied);
    void write_entity(Peer& p, Id id, FrameWriter& f, Turn turn = Turn::New);
    size_t write_above(Peer& p, Id id, FrameWriter& f, Turn turn = Turn::New);
    void write_create(Peer& p, Id id, FrameWriter& f, std::unordered_set<uint64_t>& sent);
    void write_values(Peer& p, Id id, const std::vector<TypeId>& types, FrameWriter& f);
    void offer(Peer& p, const TypeInfo& t, const void* value, Turn turn = Turn::New);
    void send_live(Peer& p);
    void send_summary(Peer& p);
    void queue(Peer& p, FrameWriter& f);
    void drain(Peer& p);
    bool over_limit(Hash128 h, size_t size);
    void send_payloads(Peer& p);
    bool send_small(Peer& p, Writer& record, std::vector<PayloadOut>& small);
    size_t small_on_the_way(Peer& p) const;
    void say_gone(Peer& p, Hash128 h);
    Sent send_record(Peer& p, net::ChannelId channel, net::DeliveryRule delivery, net::RecordKey key, uint8_t weight, net::RecordSourceHandle source);

    bool send_outbox(Peer& p);
    void trim_outbox(uint64_t saved);
    void restore();
    void persist(uint64_t covers);

    bool in_tree(const Peer& p, Id id) const;
    // A machine numbers its steps past any it sent before a relaunch.
    uint64_t seq() const { return w_.step_number() + seq_offset_; }
    Author author_of(const Peer& p) const;
    uint64_t gap(const Peer& p);
    const LiveSync* live_policy(Id id);
    bool asked(Id id, TypeId t);
    bool sends(Id id, TypeId t);

    World& w_;
    Store& s_;
    net::Links& links_;
    SyncConfig config_;
    uint64_t other_board_ = 0;
    uint64_t run_ = 0, session_ = 0, seq_offset_ = 0, repairs_ = 0;
    // The main node: the first step of this run. A machine: the last main-node step whose changes its tree held as this step began.
    uint64_t began_ = 0, step_seen_ = 0;
    // The main node: the first machine step the frames now read may be from.
    uint64_t hold_from_ = 0;
    // Frames a hold lets go are applied as they are, never held again.
    bool releasing_ = false;
    // The author this world's own code writes as, taken as each step's sync begins.
    Author own_author_;
    // Each machine's peer on the main node; the main node alone on a machine.
    std::unordered_map<uint64_t, std::unique_ptr<Peer>> peers_;
    std::unique_ptr<Peer> main_;
    std::deque<net::Arrival> inbox_;
    // A machine's steps the main node has not saved, and the run of the main node whose steps they name.
    std::deque<OutStep> outbox_;
    uint64_t marks_run_ = 0;
    // A machine's step numbers below reserved_ are its own; those below the reservation on disk may go out. The last number a step took.
    uint64_t reserved_ = 0, last_cut_ = 0;
    std::unordered_map<uint64_t, Own> own_;
    std::deque<std::pair<uint64_t, Id>> own_order_;
    std::unordered_map<uint64_t, Kept> kept_;
    std::unordered_map<uint64_t, Hidden> hidden_;
    std::unordered_map<Hash128, uint32_t, Hash128Hash> pins_;
    // A whole board can wait here, so this and wanted_ are trees: no step has to build a table anew as they grow.
    std::map<uint64_t, Waiting> waiting_;
    // Those of which some changes can go.
    std::unordered_set<uint64_t> ready_;
    // On a machine, the step of each one's first change; one that is gone by now stays until it is looked at.
    mutable Lowest<std::pair<uint64_t, uint64_t>> first_held_;
    std::vector<std::shared_ptr<Check>> checks_;
    struct ByHash {
        bool operator()(const Hash128& a, const Hash128& b) const { return a.lo != b.lo ? a.lo < b.lo : a.hi < b.hi; }
    };
    std::map<Hash128, Want, ByHash> wanted_;
    // The steps by which one is late; on a machine it stands still while the line is silent.
    uint64_t clock_ = 1;
    // When the last step looked for what came: a long step of its own is no silence.
    std::chrono::steady_clock::time_point looked_;
    std::vector<Hash128> wants_, ask_now_;
    std::vector<std::pair<Hash128, bool>> near_wants_;
    // The last of what is wanted that was looked at.
    Hash128 looked_at_;
    // How much of this step's changes sync has read: the main node stamps them, a machine cuts them into its step.
    size_t stamped_changes_ = 0, stamped_ops_ = 0;
    // The main node: what dv.share does.
    std::unique_ptr<share::Share> share_;
    // A machine: what runs there, as its tree says.
    std::unique_ptr<tree_systems::Follower> systems_;
    std::unique_ptr<Coming> coming_;
    bool types_changed_ = false, persist_dirty_ = false, caught_up_ = false;
    // A machine: types the main node gave no number, each reported once.
    std::unordered_set<TypeId> unnumbered_;
    std::unordered_set<Hash128, Hash128Hash> over_limit_;
    uint64_t payload_bytes_ = 0, payload_records_ = 0, asks_ = 0;
    ChangeIndex changes_;
    // The main node's next number for each device as this run began, from its save: every id below it it had, so one absent and not held back is deleted.
    std::vector<uint64_t> first_next_;
    BucketIndex index_;
    ListCache lists_;
    std::unique_ptr<Disk> disk_;
    // The session file's error last reported; 0 once a write succeeds again.
    int disk_error_ = 0;
    Writer scratch_;
};

} // namespace dv::sync
