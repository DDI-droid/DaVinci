#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "agent/view_draw.hpp"
#include "ftxui/dom/node.hpp"
#include "ftxui/screen/screen.hpp"

using namespace dv;
using namespace dv::agent_view;

namespace {

std::vector<std::string> picture(View view, int width, int height = 12) {
    view.terminal_width = width;
    ftxui::Screen screen(width, height);
    ftxui::Render(screen, draw(view, ftxui::text("> /")));
    std::vector<std::string> lines;
    for (int y = 0; y < screen.dimy(); ++y) {
        std::string line;
        for (int x = 0; x < screen.dimx(); ++x) line += screen.at(x, y).empty() ? " " : screen.at(x, y);
        while (!line.empty() && line.back() == ' ') line.pop_back();
        lines.push_back(std::move(line));
    }
    return lines;
}

} // namespace

TEST_CASE("agent view opening: first and last supplied frames") {
    const auto first = opening::frame(0);
    const auto last = opening::frame(opening::frames - 1);
    REQUIRE(first.size() == 20);
    REQUIRE(last.size() == 20);
    CHECK(first[0] == std::string(120, ' '));
    CHECK(last[7].find("10011") != std::string::npos);
}

TEST_CASE("agent view drawing: home at 80 and 120 columns") {
    View view;
    auto lines = picture(view, 80, 30);
    CHECK(lines[0] == "DaVinci Engine");
    CHECK(lines[2] == "Cluster status unavailable");
    lines = picture(view, 120, 30);
    CHECK(lines[7].find("10011") != std::string::npos);
    CHECK(lines[21] == "Cluster status unavailable");
}

TEST_CASE("agent view drawing: conversation at 40, 80 and 120 columns") {
    View view;
    view.screen = ScreenKind::Conversation;
    view.selected_agent = Id{1};
    view.agents.push_back({Id{1}, {}, {}, "main", {}});
    view.entries.push_back({Id{2}, {}, 0, uint8_t(agents::Kind::Message), "hello"});
    view.entries.push_back({Id{3}, Id{1}, 1, uint8_t(agents::Kind::Tool), "read(file)"});
    view.entries.push_back({Id{4}, Id{1}, 1, uint8_t(agents::Kind::Result), "contents"});
    view.status = "free";
    for (int width : {40, 80, 120}) {
        const auto lines = picture(view, width);
        REQUIRE(lines.size() == 12);
        CHECK(lines[0] == "main");
        CHECK(lines[1] == "iPad");
        CHECK(lines[2] == "hello");
        CHECK(lines[3] == "● read(file)");
        CHECK(lines[4] == "  ⎿ contents");
        CHECK(lines[10] == "free");
        CHECK(lines[11] == "> /");
    }
}

TEST_CASE("agent view drawing: full tool results at 40, 80 and 120 columns") {
    View view;
    view.screen = ScreenKind::Conversation;
    view.selected_agent = Id{1};
    view.agents.push_back({Id{1}, {}, {}, "main", {}});
    view.entries.push_back({Id{2}, Id{1}, 1, uint8_t(agents::Kind::Result), "one\ntwo\nthree\nfour"});
    for (int width : {40, 80, 120}) {
        view.full = false;
        auto lines = picture(view, width);
        CHECK(lines[1] == "  ⎿ one");
        CHECK(lines[2] == "two");
        CHECK(lines[3] == "three");
        CHECK(lines[4].empty());
        view.full = true;
        lines = picture(view, width);
        CHECK(lines[4] == "four");
    }
}

TEST_CASE("agent view drawing: agent list and tree at 40, 80 and 120 columns") {
    View view;
    view.agents.push_back({Id{1}, {}, {}, "main", {}});
    view.agents.push_back({Id{2}, Id{1}, {}, "worker", {}});
    for (int width : {40, 80, 120}) {
        view.screen = ScreenKind::Agents;
        auto lines = picture(view, width);
        CHECK(lines[0] == "Agents");
        CHECK(lines[1] == "> main  free");
        CHECK(lines[2] == "  worker  free");
        view.screen = ScreenKind::Tree;
        lines = picture(view, width);
        CHECK(lines[0] == "Agent tree");
        CHECK(lines[1] == "main");
        CHECK(lines[2] == "main → worker");
    }
}
