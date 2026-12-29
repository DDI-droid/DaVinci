#include "board_list.hpp"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <sstream>

#include "kept_file.hpp"

namespace dv::node_process {

namespace {

// A board a line: its id in hex, when it was last opened, its folder and its name, with tabs between them.
std::optional<std::vector<Board>> boards_in(const KeptFile& file) {
    const std::optional<std::string> text = file.read();
    if (!text) return std::nullopt;
    std::vector<Board> boards;
    std::istringstream lines(*text);
    for (std::string line; std::getline(lines, line);) {
        std::istringstream words(line);
        Board b;
        words >> std::hex >> b.id >> std::dec >> b.opened_ms;
        words.ignore();
        if (!std::getline(words, b.folder, '\t') || !std::getline(words, b.name)) {
            errno = EINVAL;
            return std::nullopt;
        }
        boards.push_back(std::move(b));
    }
    return boards;
}

bool fits(const std::string& text) {
    return !text.empty() && std::none_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < ' '; });
}

template <class Boards> auto with_id(Boards& boards, std::uint64_t id) {
    return std::find_if(boards.begin(), boards.end(), [&](const Board& b) { return b.id == id; });
}

} // namespace

bool BoardList::read() {
    std::optional<std::vector<Board>> boards = boards_in(KeptFile(file_));
    if (boards) boards_ = std::move(*boards);
    return boards.has_value();
}

const Board* BoardList::find(std::uint64_t id) const {
    const auto at = with_id(boards_, id);
    return at == boards_.end() ? nullptr : &*at;
}

Board BoardList::in_folder(const std::string& folder) const {
    const std::filesystem::path path = std::filesystem::absolute(folder).lexically_normal();
    Board board;
    board.folder = (path.has_filename() ? path : path.parent_path()).string();
    for (const Board& b : boards_)
        if (b.folder == board.folder) return b;
    board.id = net::new_board_id();
    board.name = std::filesystem::path(board.folder).filename().string();
    return board;
}

std::string BoardList::folder_for(std::uint64_t id) const {
    char name[32];
    std::snprintf(name, sizeof(name), "board-%016" PRIx64, id);
    return (std::filesystem::path(file_).parent_path() / name).string();
}

bool BoardList::put(const Board& board) {
    const KeptFile file(file_);
    std::optional<std::vector<Board>> boards = boards_in(file);
    if (!boards) return false;
    if (!fits(board.folder) || !fits(board.name)) {
        errno = EINVAL;
        return false;
    }
    if (const auto at = with_id(*boards, board.id); at != boards->end()) *at = board;
    else boards->push_back(board);
    std::ostringstream text;
    for (const Board& b : *boards) text << std::hex << b.id << std::dec << '\t' << b.opened_ms << '\t' << b.folder << '\t' << b.name << '\n';
    if (!file.write(text.str())) return false;
    boards_ = std::move(*boards);
    return true;
}

} // namespace dv::node_process
