#include "node_process.hpp"

#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "board_list.hpp"
#include "board_processes.hpp"
#include "cluster.hpp"
#include "davinci/base.hpp"
#include "pairing.hpp"

namespace dv::node_process {

namespace {

using Clock = std::chrono::steady_clock;

// By then a router has been asked in every way it may speak.
constexpr auto kRouterAnswers = std::chrono::seconds(10);
constexpr const char* kCannotOpen = "the main node cannot open this board; its log says why";
constexpr const char* kNoSuchBoard = "the main node has no such board";
constexpr const char* kNotRunning = "the board doesn't run on the main node, and another node doesn't open it";

std::string port_of(const std::string& address) { return address.substr(address.rfind(':') + 1); }

class NodeProcess {
public:
    explicit NodeProcess(const Settings& s)
        : paired_(s.folder + "/" + kPaired), list_(s.folder + "/" + kBoards), processes_(s.command, s.all_interfaces, s.port ? std::uint16_t(s.port + 1) : 0),
          cluster_(s.identity, listen_at(s.all_interfaces, s.port), paired_, [this](net::LinkId from, const net::Ask& ask) { answer(from, ask); }, s.port_mapping),
          router_asked_(s.port_mapping) {}

    // False, once it has said why, when it can't.
    bool start(const Settings& s) {
        if (!paired_.read_now()) return cannot("read the list of paired devices " + s.folder + "/" + kPaired);
        if (!list_.read()) return cannot("read the list of boards " + s.folder + "/" + kBoards);
        if (!cluster_.stack().error().empty()) {
            std::fprintf(stderr, "cannot start the network: %s\n", cluster_.stack().error().c_str());
            return false;
        }
        listening_ = cluster_.stack().local_addresses().front();
        if (!s.address.empty()) named_ = s.address + ":" + port_of(listening_);
        if (s.all_interfaces) invite(s);
        else std::puts("only this machine reaches its boards; to pair an iPad, start davinci-node with --all-interfaces");
        std::fflush(stdout);
        if (s.board.empty()) return true;
        const Board board = list_.in_folder(s.board);
        if (!keep_opened(board)) return cannot("put the board in " + s.board + " on the list " + s.folder + "/" + kBoards);
        processes_.open(board.id, board.folder);
        first_ = board.id;
        return true;
    }

    int run(int stops) {
        for (pollfd asked{stops, POLLIN, 0}; ::poll(&asked, 1, kLookEveryMs) <= 0;) {
            cluster_.poll();
            for (const BoardProcesses::Ended& ended : processes_.poll()) {
                for (Opener& o : openers_)
                    if (o.answer.board == ended.board) o.answer.why = kCannotOpen;
                if (ended.board != first_) continue;
                processes_.stop();
                return ended.code;
            }
            // Once it has listened it is a board like the others.
            if (processes_.port(first_)) first_ = 0;
            answer_openers();
            if (invitation_) invitation_->poll();
            if (Clock::now() < next_look_) continue;
            next_look_ = Clock::now() + std::chrono::seconds(1);
            paired_.refresh();
            if (invitation_) invitation_->look();
            look_where();
        }
        return processes_.stop();
    }

private:
    // A device that waits for a board that loads, or for its address outside.
    struct Opener {
        net::LinkId device = 0;
        net::Answer answer; // The last one it got.
    };

    bool cannot(const std::string& what) const {
        std::fprintf(stderr, "cannot %s: %s\n", what.c_str(), std::strerror(errno));
        return false;
    }

    void invite(const Settings& s) {
        const std::string key = cluster_.stack().key();
        // A code goes to a terminal, never to a log.
        const bool terminal = isatty(STDOUT_FILENO);
        if (terminal && paired_.list().empty()) paired_.new_code();
        const auto show = [this, terminal, key](const std::string& address) {
            pairing::show_link(address.empty() ? std::string() : pairing::link(address, key, terminal ? paired_.code() : std::string()));
        };
        invitation_.emplace(paired_, key, s.folder + "/" + kSocket, [this] { return pairing::reachable(listening_); }, show, named_);
    }

    // Looks where paired devices reach the cluster now, at home and from outside, and which boards run, and tells them when that has changed.
    void look_where() {
        const net::QuicStack& stack = cluster_.stack();
        const std::string outside = stack.external_address().value_or("");
        std::vector<std::string> home;
        const auto add = [&](const std::string& address) {
            if (!address.empty() && address != outside && std::find(home.begin(), home.end(), address) == home.end()) home.push_back(address);
        };
        add(pairing::reachable(listening_));
        for (const std::string& address : stack.addresses()) add(address);
        add(named_);
        processes_.ask_router_at(stack.upnp_root_url());
        const std::string opened = stack.opened_address().value_or("");
        say_outside(outside + (outside.empty() || opened.empty() ? "" : " and ") + opened);
        std::vector<std::uint64_t> running;
        std::vector<net::BoardInfo> boards;
        for (const Board& b : list_.boards()) {
            const bool runs = processes_.port(b.id) != 0;
            if (runs) running.push_back(b.id);
            boards.push_back({b.id, b.name, b.opened_ms, runs});
        }
        auto machines = cluster_.machines([this](const std::string& key) { return processes_.boards_for(key); });
        char name[256]{};
        if (gethostname(name, sizeof(name) - 1) != 0) std::strcpy(name, "main node");
        net::ClusterMachine main;
        main.key = cluster_.stack().key();
        main.name = name;
        main.kind = MachineKind::Node;
        main.main = true;
        main.connected = true;
        main.since_ms = started_ms_;
        main.boards = running;
        machines.insert(machines.begin(), std::move(main));
        if (home == home_ && outside == outside_ && running == running_ && boards == boards_ && machines == machines_) return;
        home_ = std::move(home);
        outside_ = outside;
        running_ = std::move(running);
        boards_ = std::move(boards);
        machines_ = std::move(machines);
        cluster_.tell(with_list({}));
    }

    void say_outside(const std::string& outside) {
        if (!router_asked_ || outside == said_outside_ || (outside.empty() && Clock::now() < began_ + kRouterAnswers)) return;
        said_outside_ = outside;
        if (outside.empty())
            std::printf("no router gives this main node a port: paired iPads reach it at home only, unless you forward UDP port %s to it, and one for each open board\n",
                        port_of(listening_).c_str());
        else std::printf("from outside this home, paired iPads reach this main node at %s\n", outside.c_str());
        std::fflush(stdout);
    }

    // Puts the board on the list as opened now; false if that isn't saved.
    bool keep_opened(Board board) {
        board.opened_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        return list_.put(board);
    }

    // Where the board listens, for a device that opens it now; 0 while it doesn't, and then it isn't opened yet.
    std::uint16_t port_for_opener(std::uint64_t id) {
        const std::uint16_t port = processes_.port(id);
        if (!port) return 0;
        const Board board = *list_.find(id);
        if (!keep_opened(board)) cannot("save when the board in " + board.folder + " was opened");
        return port;
    }

    void answer(net::LinkId from, const net::Ask& ask) {
        look_where();
        net::Answer answer{.number = ask.number, .board = ask.board};
        const Board* known = list_.find(ask.board);
        Board board = known ? *known : Board{};
        const auto put_name = [&] {
            board.name = ask.name;
            if (!list_.put(board)) answer.why = not_saved();
        };
        switch (ask.kind) {
        case net::Ask::Kind::Pair:
        case net::Ask::Kind::List: break;
        case net::Ask::Kind::Make:
            board.id = ask.board;
            board.folder = list_.folder_for(ask.board);
            put_name();
            break;
        case net::Ask::Kind::Rename:
            if (known) put_name();
            else answer.why = kNoSuchBoard;
            break;
        case net::Ask::Kind::Open:
            if (!known) {
                answer.why = kNoSuchBoard;
                break;
            }
            if (cluster_.is_node(from)) {
                answer.port = processes_.port(board.id);
                if (!answer.port) answer.why = kNotRunning;
            } else {
                processes_.open(board.id, board.folder);
            }
            find_board(answer);
            if (answer.more) openers_.push_back({from, answer});
        }
        cluster_.answer(from, with_list(std::move(answer)));
    }

    static std::string not_saved() {
        return errno == EINVAL ? "a board's name is one line that isn't empty" : std::string("the main node cannot save its list of boards: ") + std::strerror(errno);
    }

    // Puts into the answer where the board is reached. More follows while it doesn't listen, and while its router has yet to give it a port as it gave the cluster one.
    void find_board(net::Answer& answer) {
        if (!answer.port) answer.port = port_for_opener(answer.board);
        answer.outside = processes_.outside(answer.board);
        answer.more = answer.why.empty() && (!answer.port || (answer.outside.empty() && !outside_.empty()));
    }

    // Tells who waits for a board where it is reached, or why it never will be.
    void answer_openers() {
        for (Opener& o : openers_) {
            const std::uint16_t told = o.answer.port;
            find_board(o.answer);
            if (!o.answer.more || o.answer.port != told) cluster_.answer(o.device, with_list(o.answer));
        }
        std::erase_if(openers_, [](const Opener& o) { return !o.answer.more; });
    }

    // Every answer has the whole list, and where the cluster is dialed.
    net::Answer with_list(net::Answer answer) const {
        answer.cluster = home_;
        answer.cluster_outside = outside_;
        for (const Board& b : list_.boards()) answer.boards.push_back({b.id, b.name, b.opened_ms, processes_.port(b.id) != 0});
        answer.machines = machines_;
        return answer;
    }

    pairing::Paired paired_;
    BoardList list_;
    BoardProcesses processes_;
    Cluster cluster_;
    std::optional<pairing::Invitation> invitation_;
    std::vector<Opener> openers_;
    bool router_asked_ = false;
    std::string listening_, named_; // Its own address, and the one its user named, each with the port.
    std::vector<std::string> home_; // Where it is dialed at home, in this order.
    std::string outside_;
    std::vector<std::uint64_t> running_;
    std::vector<net::BoardInfo> boards_;
    std::vector<net::ClusterMachine> machines_;
    const std::int64_t started_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::optional<std::string> said_outside_;
    Clock::time_point began_ = Clock::now();
    std::uint64_t first_ = 0; // The board of the settings until it first listens.
    Clock::time_point next_look_{};
};

} // namespace

int stops_of_this_process() {
    sigset_t stop;
    sigemptyset(&stop);
    sigaddset(&stop, SIGINT);
    sigaddset(&stop, SIGTERM);
    // Under nohup SIGHUP is ignored, but a signalfd would still read it.
    struct sigaction hangup;
    sigaction(SIGHUP, nullptr, &hangup);
    if (hangup.sa_handler != SIG_IGN) sigaddset(&stop, SIGHUP);
    sigprocmask(SIG_BLOCK, &stop, nullptr);
    const int stops = signalfd(-1, &stop, SFD_CLOEXEC);
    DV_CHECK(stops >= 0, "node process: signalfd failed (%s)", std::strerror(errno));
    return stops;
}

int run(const Settings& settings) {
    const int stops = stops_of_this_process();
    NodeProcess node(settings);
    return node.start(settings) ? node.run(stops) : 1;
}

} // namespace dv::node_process
