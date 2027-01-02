#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "agent/protocol.hpp"
#include "agent/view_draw.hpp"
#include "agent/view_wire.hpp"
#include "agent/wire.hpp"
#include "ftxui/component/app.hpp"
#include "ftxui/component/component.hpp"
#include "ftxui/component/component_base.hpp"
#include "ftxui/component/component_options.hpp"
#include "ftxui/component/event.hpp"

namespace {

using namespace dv;
using namespace dv::agent_view;
using namespace dv::code_process;
using namespace std::chrono_literals;

struct Board {
    std::string id, folder, name;
    uint64_t opened = 0;
};

std::string data_dir() {
    const char* data = std::getenv("XDG_DATA_HOME");
    if (data && data[0] == '/') return std::string(data) + "/davinci";
    const char* home = std::getenv("HOME");
    return std::string(home ? home : "") + "/.local/share/davinci";
}

std::vector<Board> boards_in(const std::string& folder) {
    std::ifstream file(folder + "/boards");
    std::vector<Board> result;
    for (std::string line; std::getline(file, line);) {
        std::istringstream in(line);
        Board board;
        if (!(in >> board.id >> board.opened)) continue;
        in.ignore();
        if (!std::getline(in, board.folder, '\t') || !std::getline(in, board.name)) continue;
        result.push_back(std::move(board));
    }
    std::sort(result.begin(), result.end(), [](const Board& a, const Board& b) { return a.opened > b.opened; });
    return result;
}

int connect_to(const std::string& folder) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::string path = cli_socket(folder);
    if (path.size() >= sizeof(address.sun_path)) return -1;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) return fd;
    close(fd);
    return -1;
}

struct Shared {
    std::mutex mutex;
    View view;
    std::map<uint64_t, StateClock> clocks;
    std::vector<Board> boards;
    std::string folder;
    uint64_t agent = 0, generation = 0;
    int fd = -1;
    bool done = false, opening = false;

    void disconnect() {
        ++generation;
        if (fd >= 0) shutdown(fd, SHUT_RDWR);
    }
};

Id main_agent(const std::vector<AgentInfo>& agents) {
    for (const AgentInfo& agent : agents) if (agent.name == "main_board_agent") return agent.id;
    for (const AgentInfo& agent : agents) if (!agent.ipad) return agent.id;
    return {};
}

void worker(Shared& shared, ftxui::App& app) {
    for (;;) {
        std::string folder;
        uint64_t generation;
        {
            std::lock_guard lock(shared.mutex);
            if (shared.done) return;
            folder = shared.folder;
            generation = shared.generation;
        }
        if (folder.empty()) { std::this_thread::sleep_for(250ms); continue; }
        const int fd = connect_to(folder);
        if (fd < 0) {
            {
                std::lock_guard lock(shared.mutex);
                if (shared.done) return;
                shared.view.status = "The node is not running or this board is not open; waiting to reconnect.";
            }
            app.PostEvent(ftxui::Event::Custom);
            std::this_thread::sleep_for(1s);
            continue;
        }
        {
            std::lock_guard lock(shared.mutex);
            if (shared.done || generation != shared.generation) { close(fd); continue; }
            shared.fd = fd;
            shared.view.entries.clear();
            shared.view.status = "Connected";
        }
        Id after, cursor, agent;
        agents::History observed;
        uint64_t offset = 0;
        std::vector<ReadEntry> collected;
        bool first = true;
        for (;;) {
            {
                std::lock_guard lock(shared.mutex);
                if (shared.done || shared.generation != generation) break;
                agent = Id{shared.agent};
            }
            Request request{agent, after, cursor, offset, !first && !cursor};
            request.input = observed.input;
            request.answered = observed.answered;
            request.talking = observed.talking;
            request.words = bool(observed.words);
            Frame frame;
            if (!send_frame(fd, kRead, encode(request)) || !recv_frame(fd, frame)) break;
            if (frame.kind == uint32_t(Msg::Off) || frame.kind == uint32_t(Msg::Busy)) {
                std::lock_guard lock(shared.mutex);
                shared.view.status.assign(reinterpret_cast<const char*>(frame.body.data()), frame.body.size());
                break;
            }
            std::vector<AgentInfo> agents;
            Page page;
            if (frame.kind != kPage || !decode(frame.body, agents, page)) break;
            if (!agent) {
                agent = main_agent(agents);
                {
                    std::lock_guard lock(shared.mutex);
                    shared.agent = agent.v;
                    shared.view.selected_agent = agent;
                    shared.view.agents = std::move(agents);
                }
                first = true;
                app.PostEvent(ftxui::Event::Custom);
                if (!agent) std::this_thread::sleep_for(250ms);
                continue;
            }
            for (auto& entry : page.entries) {
                if (entry.offset && !collected.empty() && collected.back().id == entry.id)
                    collected.back().text += entry.text;
                else collected.push_back(std::move(entry));
            }
            cursor = page.next;
            offset = page.next_offset;
            if (cursor) continue;
            if (!collected.empty()) {
                const Id newest = collected.front().id;
                std::reverse(collected.begin(), collected.end());
                {
                    std::lock_guard lock(shared.mutex);
                    for (auto& entry : collected) {
                        auto& lines = shared.view.entries;
                        if (!lines.empty() && entry.kind == uint8_t(agents::Kind::Answer) &&
                            lines.back().kind == entry.kind && lines.back().call == entry.call)
                            lines.back().text += entry.text;
                        else lines.push_back(std::move(entry));
                    }
                }
                collected.clear();
                after = newest;
            }
            {
                std::lock_guard lock(shared.mutex);
                shared.view.agents = std::move(agents);
                shared.view.selected_agent = agent;
                shared.view.status = "Connected";
                const auto now = StateClock::Clock::now();
                for (const auto& info : shared.view.agents) {
                    shared.clocks[info.id.v].observe(info.history, now);
                    if (info.id == agent) { observed = info.history; shared.view.status = state_of(info.history); }
                }
            }
            first = false;
            app.PostEvent(ftxui::Event::Custom);
        }
        bool reconnect = false;
        {
            std::lock_guard lock(shared.mutex);
            if (shared.fd == fd) shared.fd = -1;
            reconnect = !shared.done && shared.generation == generation;
            if (reconnect) {
                shared.clocks.clear();
                shared.view.status = "The node went away; waiting to reconnect.";
            }
        }
        close(fd);
        if (reconnect) {
            app.PostEvent(ftxui::Event::Custom);
            std::this_thread::sleep_for(1s);
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    std::string chosen;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--board" && i + 1 < argc) chosen = argv[++i];
        else if (arg == "--help") { std::puts("usage: davinci [--board NAME|DIR]"); return 0; }
        else { std::fputs("usage: davinci [--board NAME|DIR]\n", stderr); return 2; }
    }
    const std::string data = data_dir();
    if (access((data + "/joined").c_str(), F_OK) == 0) {
        std::fputs("Agent views are available only on the main node.\n", stderr);
        return 1;
    }
    Shared shared;
    shared.boards = boards_in(data);
    auto board = shared.boards.end();
    if (!chosen.empty()) {
        std::error_code error;
        const auto absolute = std::filesystem::absolute(chosen, error).lexically_normal();
        board = std::find_if(shared.boards.begin(), shared.boards.end(), [&](const Board& b) {
            return b.id == chosen || b.name == chosen || b.folder == chosen || (!error && std::filesystem::path(b.folder).lexically_normal() == absolute);
        });
    }
    if (!chosen.empty() && board == shared.boards.end()) { std::fputs("There is no such board.\n", stderr); return 1; }
    std::error_code data_error;
    std::filesystem::create_directories(data, data_error);
    const int mark = open((data + "/view-opening").c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (mark >= 0) {
        close(mark);
        shared.opening = opening::frames > 1;
        if (shared.opening) shared.view.opening_frame = 0;
    }
    if (board != shared.boards.end()) {
        shared.folder = board->folder;
        shared.view.board = board->name;
    }
    shared.view.status = shared.folder.empty() ? "Select a board with /board" : "Connecting";
    for (const auto& item : shared.boards) shared.view.boards.push_back(item.name);

    auto app = ftxui::App::Fullscreen();
    app.TrackMouse(false);
    std::string command;
    std::vector<ScreenKind> back;
    ScreenKind after_board = ScreenKind::Home;
    auto set_agent = [&](Id id) {
        if (!id) return;
        shared.agent = id.v;
        shared.view.selected_agent = id;
        shared.view.entries.clear();
        shared.view.scroll = 0;
        shared.view.screen = ScreenKind::Conversation;
        shared.disconnect();
    };
    auto execute = [&] {
        std::lock_guard lock(shared.mutex);
        std::string value = std::exchange(command, {});
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        shared.view.notice.clear();
        if (value == "/exit") app.Exit();
        else if (value == "/board" || value == "/boards") {
            back.push_back(shared.view.screen);
            after_board = ScreenKind::Home;
            shared.view.selected = 0;
            shared.view.screen = ScreenKind::Boards;
        } else if (value == "/main-agent" || value == "/main agent" || value == "/main" || value == "/agent" || value == "/agents" ||
                   value == "/agent-tree" || value == "/agent tree" || value == "/ecs") {
            const ScreenKind wanted = value == "/main-agent" || value == "/main agent" || value == "/main" ? ScreenKind::Conversation :
                                      value == "/agent" || value == "/agents" ? ScreenKind::Agents :
                                      value == "/ecs" ? ScreenKind::Ecs : ScreenKind::Tree;
            back.push_back(shared.view.screen);
            shared.view.selected = 0;
            shared.view.scroll = 0;
            if (shared.folder.empty()) { after_board = wanted; shared.view.screen = ScreenKind::Boards; }
            else if (wanted == ScreenKind::Conversation) {
                shared.view.screen = wanted;
                const Id main = main_agent(shared.view.agents);
                if (main) set_agent(main);
            } else {
                shared.view.screen = wanted;
                if (wanted == ScreenKind::Agents || wanted == ScreenKind::Tree) shared.disconnect();
            }
        } else if (value == "/help") { back.push_back(shared.view.screen); shared.view.screen = ScreenKind::Help; }
        else if (!value.empty()) shared.view.notice = "This view only reads; talk to DaVinci on the iPad.";
    };
    ftxui::InputOption options;
    options.on_enter = execute;
    auto input = ftxui::Input(&command, "/", options);
    auto renderer = ftxui::Renderer(input, [&] {
        std::lock_guard lock(shared.mutex);
        auto field = ftxui::hbox(ftxui::text("> "), input->Render());
        if (!command.empty() && command[0] == '/')
            field = ftxui::vbox(ftxui::text("/board  /main  /agents  /agent-tree  /ecs  /help  /exit") | ftxui::dim, field);
        View copy = shared.view;
        copy.terminal_width = app.dimx();
        const auto now = StateClock::Clock::now();
        for (const auto& [id, clock] : shared.clocks) {
            const auto elapsed = clock.since(now);
            if (elapsed) copy.since[id] = std::to_string(std::chrono::duration_cast<std::chrono::seconds>(*elapsed).count()) + "s";
        }
        const auto since = copy.since.find(copy.selected_agent.v);
        if (since != copy.since.end()) copy.status += "  " + since->second;
        return draw(copy, field);
    });
    auto component = ftxui::CatchEvent(renderer, [&](ftxui::Event event) {
        std::lock_guard lock(shared.mutex);
        View& view = shared.view;
        if (shared.opening && event != ftxui::Event::Custom) {
            shared.opening = false;
            view.opening_frame = opening::frames - 1;
            return true;
        }
        if (event == ftxui::Event::CtrlC) { app.Exit(); return true; }
        if (event == ftxui::Event::CtrlO) { view.full = !view.full; return true; }
        if (event == ftxui::Event::Escape) {
            if (!command.empty()) command.clear();
            else if (!back.empty()) { view.screen = back.back(); back.pop_back(); view.scroll = 0; }
            return true;
        }
        if (event == ftxui::Event::ArrowUp || event == ftxui::Event::ArrowDown) {
            const bool up = event == ftxui::Event::ArrowUp;
            const size_t count = view.screen == ScreenKind::Agents ? view.agents.size() : view.screen == ScreenKind::Boards ? shared.boards.size() : 0;
            if (count) view.selected = up ? (view.selected ? view.selected - 1 : 0) : std::min(view.selected + 1, count - 1);
            else if (up) ++view.scroll;
            else if (view.scroll) --view.scroll;
            return true;
        }
        if (event == ftxui::Event::Return && command.empty() && view.screen == ScreenKind::Agents && view.selected < view.agents.size()) {
            back.push_back(ScreenKind::Agents);
            set_agent(view.agents[view.selected].id);
            return true;
        }
        if (event == ftxui::Event::Return && command.empty() && view.screen == ScreenKind::Boards && view.selected < shared.boards.size()) {
            shared.folder = shared.boards[view.selected].folder;
            view.board = shared.boards[view.selected].name;
            shared.agent = 0;
            shared.clocks.clear();
            view.entries.clear();
            view.screen = after_board;
            view.status = "Connecting";
            shared.disconnect();
            return true;
        }
        return false;
    });
    std::atomic<bool> stop_clock{false};
    std::thread clock([&] {
        while (!stop_clock.load()) {
            bool playing;
            { std::lock_guard lock(shared.mutex); playing = shared.opening; }
            std::this_thread::sleep_for(playing ? std::chrono::nanoseconds(1000000000LL / opening::fps) : std::chrono::seconds(1));
            {
                std::lock_guard lock(shared.mutex);
                if (playing && shared.opening && ++shared.view.opening_frame >= opening::frames - 1) shared.opening = false;
            }
            if (!stop_clock.load()) app.PostEvent(ftxui::Event::Custom);
        }
    });
    std::thread network(worker, std::ref(shared), std::ref(app));
    app.Loop(component);
    stop_clock = true;
    {
        std::lock_guard lock(shared.mutex);
        shared.done = true;
        shared.disconnect();
    }
    network.join();
    clock.join();
}
