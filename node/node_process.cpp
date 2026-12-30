#include "node_process.hpp"

#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <utility>

#include "board_list.hpp"
#include "board_processes.hpp"
#include "cluster.hpp"
#include "davinci/base.hpp"
#include "pairing.hpp"

namespace dv::node_process {

namespace {

using Clock = std::chrono::steady_clock;

// How often the node process looks for asks, which it can't wait for as it does for stops.
constexpr int kLookEveryMs = 5;
constexpr const char* kCannotOpen = "the main node cannot open this board; its log says why";
constexpr const char* kNoSuchBoard = "the main node has no such board";

std::string port_of(const std::string& address) { return address.substr(address.rfind(':') + 1); }

// Reads the stops one at a time, for every thread that starts from now on.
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

class NodeProcess {
public:
    explicit NodeProcess(const Settings& s)
        : paired_(s.folder + "/" + kPaired), list_(s.folder + "/" + kBoards), processes_(s.command, host(s), s.port ? std::uint16_t(s.port + 1) : 0),
          cluster_(s.identity, host(s) + ":" + std::to_string(s.port), paired_, [this](net::LinkId from, const net::Ask& ask) { answer(from, ask); }) {}

    // False, once it has said why, when it can't.
    bool start(const Settings& s) {
        if (!paired_.read_now()) return cannot("read the list of paired devices " + s.folder + "/" + kPaired);
        if (!list_.read()) return cannot("read the list of boards " + s.folder + "/" + kBoards);
        if (!cluster_.stack().error().empty()) {
            std::fprintf(stderr, "cannot start the network: %s\n", cluster_.stack().error().c_str());
            return false;
        }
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
        }
        return processes_.stop();
    }

private:
    // A device that waits for a board that loads.
    struct Opener {
        net::LinkId device = 0;
        net::Answer answer;
    };

    static std::string host(const Settings& s) { return s.all_interfaces ? "0.0.0.0" : "127.0.0.1"; }

    bool cannot(const std::string& what) const {
        std::fprintf(stderr, "cannot %s: %s\n", what.c_str(), std::strerror(errno));
        return false;
    }

    void invite(const Settings& s) {
        const std::string listening = cluster_.stack().local_addresses().front(), key = cluster_.stack().key();
        // A code goes to a terminal, never to a log.
        const bool terminal = isatty(STDOUT_FILENO);
        if (terminal && paired_.list().empty()) paired_.new_code();
        const auto show = [this, terminal, key](const std::string& address) {
            pairing::show_link(address.empty() ? std::string() : pairing::link(address, key, terminal ? paired_.code() : std::string()));
        };
        invitation_.emplace(paired_, key, s.folder + "/" + kSocket, [listening] { return pairing::reachable(listening); }, show,
                            s.address.empty() ? std::string() : s.address + ":" + port_of(listening));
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
            processes_.open(board.id, board.folder);
            if (!(answer.port = port_for_opener(ask.board))) openers_.push_back({from, answer});
        }
        send(from, std::move(answer));
    }

    static std::string not_saved() {
        return errno == EINVAL ? "a board's name is one line that isn't empty" : std::string("the main node cannot save its list of boards: ") + std::strerror(errno);
    }

    // Tells who waits for a board where it listens, or why it never will.
    void answer_openers() {
        std::erase_if(openers_, [&](const Opener& o) {
            net::Answer answer = o.answer;
            answer.port = port_for_opener(answer.board);
            if (!answer.port && answer.why.empty()) return false;
            send(o.device, std::move(answer));
            return true;
        });
    }

    void send(net::LinkId to, net::Answer answer) {
        for (const Board& b : list_.boards()) answer.boards.push_back({b.id, b.name, b.opened_ms, processes_.port(b.id) != 0});
        cluster_.answer(to, answer);
    }

    pairing::Paired paired_;
    BoardList list_;
    BoardProcesses processes_;
    Cluster cluster_;
    std::optional<pairing::Invitation> invitation_;
    std::vector<Opener> openers_;
    std::uint64_t first_ = 0; // The board of the settings until it first listens.
    Clock::time_point next_look_{};
};

} // namespace

int run(const Settings& settings) {
    const int stops = stops_of_this_process();
    NodeProcess node(settings);
    return node.start(settings) ? node.run(stops) : 1;
}

} // namespace dv::node_process
