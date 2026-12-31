#include "joined_node.hpp"

#include <poll.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "board_list.hpp"
#include "board_processes.hpp"
#include "davinci/net/cluster.hpp"
#include "kept_file.hpp"

namespace dv::node_process {

namespace {

class JoinedNode {
public:
    JoinedNode(const Settings& s, const std::string& main_node, const std::string& code)
        : name_(main_node.substr(main_node.find('#') + 1, pairing::kNameKeyChars)), kept_in_(s.folder + "/" + kJoined), folders_(s.folder + "/" + kBoards),
          processes_(s.command, s.all_interfaces, s.port ? std::uint16_t(s.port + 1) : 0), main_node_(s.identity, MachineKind::Node, main_node, code) {}

    int run(int stops) {
        for (pollfd asked{stops, POLLIN, 0}; ::poll(&asked, 1, kLookEveryMs) <= 0;) {
            while (const std::optional<net::Answer> answer = main_node_.poll()) hear(*answer);
            if (main_node_.not_paired()) return turned_away();
            follow_connection();
            // One that has ended by itself is asked for again with the next news.
            for (const BoardProcesses::Ended& board : processes_.poll()) {
                asked_.erase(board.board);
                running_.erase(board.board);
            }
        }
        return processes_.stop();
    }

private:
    // While there was none, boards may have started or moved, so each connection begins with all of them.
    void follow_connection() {
        if (main_node_.connected() != connected_) {
            connected_ = !connected_;
            said_why_ = false;
            asked_.clear();
            if (connected_) main_node_.list();
        }
        const std::string why = main_node_.problem();
        if (said_why_ || why.empty()) return;
        said_why_ = true;
        std::fprintf(stderr, "the main node %s can't be reached: %s; trying again\n", name_.c_str(), why.c_str());
    }

    void hear(const net::Answer& answer) {
        keep();
        for (const net::BoardInfo& board : answer.boards) {
            if (!board.runs) asked_.erase(board.id);
            else if (asked_.insert(board.id).second) main_node_.open(board.id);
        }
        if (answer.port) run_board(answer);
    }

    // Keeps where the main node is reached, for the next start.
    void keep() {
        const std::string now = main_node_.cluster();
        if (now == kept_) return;
        if (!KeptFile(kept_in_).write(now)) std::fprintf(stderr, "cannot keep in %s where the main node is: %s\n", kept_in_.c_str(), std::strerror(errno));
        else if (kept_.empty())
            std::printf("this machine has joined the main node %s; started again, it joins the same one. To make it a main node again, remove %s\n", name_.c_str(), kept_in_.c_str());
        std::fflush(stdout);
        kept_ = now;
    }

    // From outside a board has no address before its router has given it one, and another answer says that.
    void run_board(const net::Answer& answer) {
        const std::string at = main_node_.board_endpoint(answer);
        if (at.empty()) return;
        processes_.open(answer.board, folders_.folder_for(answer.board), at);
        if (!running_.insert(answer.board).second) return;
        const auto board = std::find_if(answer.boards.begin(), answer.boards.end(), [&](const net::BoardInfo& b) { return b.id == answer.board; });
        std::printf("the board \"%s\" runs here too\n", board == answer.boards.end() ? "" : board->name.c_str());
        std::fflush(stdout);
    }

    int turned_away() {
        std::fprintf(stderr, "the main node %s doesn't know this machine; run davinci-node pair there, then davinci-node --join '<link>' here\n", name_.c_str());
        processes_.stop();
        return EXIT_FAILURE;
    }

    std::string name_, kept_in_, kept_;
    BoardList folders_; // Only says which folder a board has here.
    BoardProcesses processes_;
    net::ClusterLink main_node_;
    bool connected_ = false, said_why_ = false;
    // The boards whose address was asked for on this connection, and those that run here.
    std::unordered_set<std::uint64_t> asked_, running_;
};

} // namespace

int run_joined(const Settings& settings, const std::optional<pairing::Invited>& invited) {
    const int stops = stops_of_this_process();
    const std::string main_node = invited ? invited->main_node : KeptFile(settings.folder + "/" + kJoined).read().value_or("");
    JoinedNode node(settings, main_node, invited ? invited->code : std::string());
    return node.run(stops);
}

} // namespace dv::node_process
