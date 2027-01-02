#pragma once

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "agent/view_read.hpp"
#include "agent/view_state.hpp"
#include "ftxui/dom/elements.hpp"
#include "dv_view_opening.hpp"

namespace dv::agent_view {

enum class ScreenKind { Home, Conversation, Agents, Tree, Boards, Ecs, Help };

struct View {
    ScreenKind screen = ScreenKind::Home;
    std::vector<AgentInfo> agents;
    std::vector<ReadEntry> entries;
    std::vector<std::string> boards;
    std::map<uint64_t, std::string> since;
    Id selected_agent;
    size_t selected = 0, scroll = 0;
    bool full = false;
    int opening_frame = opening::frames - 1, terminal_width = 80;
    std::string board, status, notice;
};

inline std::string name_of(const View& view, Id id) {
    for (const auto& agent : view.agents) if (agent.id == id) return agent.name;
    return id ? "agent " + std::to_string(id.v) : "iPad";
}

inline std::string state_of(const agents::History& history) {
    if (history.talking || history.words) return "listening";
    if (history.input != history.answered) return "working";
    return "free";
}

// Fill this from Entry once the worker records an entry time.
inline std::string entry_time(const ReadEntry&) { return {}; }

inline ftxui::Element draw(const View& view, ftxui::Element input) {
    using namespace ftxui;
    Elements rows;
    if (view.screen == ScreenKind::Home) {
        if (view.terminal_width < opening::width) rows.push_back(text("DaVinci Engine") | bold);
        else for (const auto& line : opening::frame(view.opening_frame)) rows.push_back(text(line) | bold);
        rows.push_back(text(""));
        rows.push_back(text("Cluster status unavailable"));
    } else if (view.screen == ScreenKind::Conversation) {
        rows.push_back(text(name_of(view, view.selected_agent)) | bold);
        for (const auto& entry : view.entries) {
            const auto kind = agents::Kind(entry.kind);
            if (kind == agents::Kind::End) continue;
            if (kind == agents::Kind::Tool) {
                rows.push_back(paragraph("● " + entry.text));
            } else if (kind == agents::Kind::Result) {
                std::string result = entry.text;
                if (!view.full) {
                    size_t at = 0;
                    for (int i = 0; i < 3; ++i) {
                        at = result.find('\n', at);
                        if (at == std::string::npos) break;
                        if (i == 2) { result.resize(at); break; }
                        ++at;
                    }
                }
                rows.push_back(paragraph("  ⎿ " + result));
            } else if (kind == agents::Kind::Message || kind == agents::Kind::Said || kind == agents::Kind::Heard) {
                rows.push_back(text(name_of(view, entry.from) + entry_time(entry)) | bold);
                rows.push_back(paragraph(entry.text));
            } else if (kind == agents::Kind::Error) {
                rows.push_back(paragraph("Error: " + entry.text));
            } else {
                rows.push_back(paragraph(entry.text));
            }
        }
    } else if (view.screen == ScreenKind::Agents) {
        rows.push_back(text("Agents") | bold);
        for (size_t i = 0; i < view.agents.size(); ++i) {
            const auto& agent = view.agents[i];
            const auto since = view.since.find(agent.id.v);
            const std::string duration = since == view.since.end() ? "" : "  " + since->second;
            rows.push_back(paragraph(std::string(i == view.selected ? "> " : "  ") + agent.name + "  " + state_of(agent.history) + duration));
        }
    } else if (view.screen == ScreenKind::Tree) {
        rows.push_back(text("Agent tree") | bold);
        for (const auto& agent : view.agents) {
            std::string parent;
            for (const auto& other : view.agents) if (other.id == agent.parent) parent = other.name + " → ";
            rows.push_back(paragraph(parent + agent.name + (agent.ipad ? " (iPad " + std::to_string(agent.ipad.device()) + ")" : "")));
        }
    } else if (view.screen == ScreenKind::Boards) {
        rows.push_back(text("Boards") | bold);
        for (size_t i = 0; i < view.boards.size(); ++i)
            rows.push_back(paragraph(std::string(i == view.selected ? "> " : "  ") + view.boards[i]));
    } else if (view.screen == ScreenKind::Ecs) {
        rows.push_back(text("ECS") | bold);
        rows.push_back(text("The ECS view is not available yet."));
    } else {
        rows.push_back(text("Commands") | bold);
        rows.push_back(paragraph("/board  /main  /agents  /agent-tree  /ecs  /help  /exit"));
        rows.push_back(paragraph("Ctrl+O: full results  Esc: back  Ctrl+C: exit"));
    }
    if (rows.empty()) rows.push_back(text(""));
    const size_t focus_at = rows.size() - 1 - std::min(view.scroll, rows.size() - 1);
    rows[focus_at] = rows[focus_at] | focus;
    Elements bottom;
    if (!view.notice.empty()) bottom.push_back(paragraph(view.notice));
    bottom.push_back(text(view.status) | dim);
    bottom.push_back(std::move(input));
    Element body = vbox(std::move(rows)) | frame | flex;
    if (!view.board.empty()) body = vbox({hbox({filler(), text(view.board) | bold}), body});
    return vbox({body, separator(), vbox(std::move(bottom))});
}

} // namespace dv::agent_view
