#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include "agent/view_read.hpp"
#include "agent/view_state.hpp"
#include "ftxui/dom/elements.hpp"

namespace dv::agent_view {

enum class ScreenKind { Conversation, Agents, Tree, Boards, Help };

struct View {
    ScreenKind screen = ScreenKind::Conversation;
    std::vector<AgentInfo> agents;
    std::vector<ReadEntry> entries;
    std::vector<std::string> boards;
    Id selected_agent;
    size_t selected = 0, scroll = 0;
    bool full = false;
    std::string status, notice;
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

inline ftxui::Element draw(const View& view, ftxui::Element input) {
    using namespace ftxui;
    Elements rows;
    if (view.screen == ScreenKind::Conversation) {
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
                rows.push_back(text(name_of(view, entry.from)) | bold);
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
            rows.push_back(paragraph(std::string(i == view.selected ? "> " : "  ") + agent.name + "  " + state_of(agent.history)));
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
    } else {
        rows.push_back(text("Commands") | bold);
        rows.push_back(paragraph("/main-agent  /agents  /agent-tree  /boards  /help  /exit"));
        rows.push_back(paragraph("Ctrl+O: full results  Esc: back  Ctrl+C: exit"));
    }
    if (rows.empty()) rows.push_back(text(""));
    const size_t focus_at = rows.size() - 1 - std::min(view.scroll, rows.size() - 1);
    rows[focus_at] = rows[focus_at] | focus;
    Elements bottom;
    if (!view.notice.empty()) bottom.push_back(paragraph(view.notice));
    bottom.push_back(text(view.status) | dim);
    bottom.push_back(std::move(input));
    return vbox({vbox(std::move(rows)) | frame | flex, separator(), vbox(std::move(bottom))});
}

} // namespace dv::agent_view
