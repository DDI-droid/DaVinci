#pragma once
#include <string>
#include <utility>
#include <vector>

#include "davinci/net/cluster.hpp"

// The boards of this cluster, kept in one file beside the key.
namespace dv::node_process {

struct Board : net::BoardInfo {
    std::string folder;
};

class BoardList {
public:
    explicit BoardList(std::string file) : file_(std::move(file)) {}

    // Reads the list; false if that can't be done, with errno saying why.
    bool read();
    const std::vector<Board>& boards() const { return boards_; }
    // Null if no board has the id.
    const Board* find(std::uint64_t id) const;
    // The board in this folder, or a new one named after it that isn't on the list yet.
    Board in_folder(const std::string& folder) const;
    // The folder of a board that is made here: one of its own, beside the list.
    std::string folder_for(std::uint64_t id) const;
    // Puts the board on the list, in the place of the one that has its id; false if that isn't saved, with errno saying why: EINVAL for a name that is empty or no single line.
    bool put(const Board& board);

private:
    std::string file_;
    std::vector<Board> boards_;
};

} // namespace dv::node_process
