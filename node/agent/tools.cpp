#include "agent/tools.hpp"

#include <cerrno>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/agents.hpp"
#include "davinci/copy.hpp"
#include "davinci/payloads.hpp"

#ifdef __linux__
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace dv::agents {
namespace {

struct Call { uint64_t number; std::string text; };

bool is_clang_call(const std::string& text) {
    const auto json = nlohmann::json::parse(text, nullptr, false);
    return json.is_object() && json.contains("name") && json["name"] == "clang_repl";
}

bool read_grants(World& w, Id agent, nlohmann::json& grants) {
    grants = nlohmann::json::array();
    const History* history = w.get<History>(agent);
    if (!history) return true;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> results;
    for (Id id = history->last; id;) {
        const Entry* entry = w.get<Entry>(id);
        if (!entry) return false;
        if (entry->kind == uint8_t(Kind::Result) || (entry->kind == uint8_t(Kind::Tool) && results.contains(entry->call))) {
            const PayloadBytes* bytes = w.payloads().fetch(entry->text, w.step_number());
            if (!bytes) return false;
            const std::string text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
            if (entry->kind == uint8_t(Kind::Result)) {
                if (text.starts_with("[read-file ")) {
                    std::istringstream in(text.substr(11));
                    uint64_t device = 0, inode = 0;
                    char end = 0;
                    if (in >> device >> inode >> end && end == ']') results.emplace(entry->call, std::make_pair(device, inode));
                }
            } else {
                const auto call = nlohmann::json::parse(text, nullptr, false);
                if (call.is_object() && call.contains("name") && call["name"] == "read") {
                    const auto& [device, inode] = results.at(entry->call);
                    grants.push_back({{"device", device}, {"inode", inode}});
                }
                results.erase(entry->call);
            }
        }
        id = entry->previous;
    }
    return true;
}

std::string run_file_worker(const std::string& directory, const nlohmann::json& request) {
#ifdef __linux__
    if (directory.empty()) return "Error: file enclosure unavailable.";
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) return "Error: cannot start file worker.";
    if (sockets[0] < 3 || sockets[1] < 3) { close(sockets[0]); close(sockets[1]); return "Error: cannot start file worker."; }
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) { close(sockets[0]); close(sockets[1]); return "Error: cannot start file worker."; }
    const bool actions_ok = posix_spawn_file_actions_adddup2(&actions, sockets[1], 0) == 0 &&
                            posix_spawn_file_actions_adddup2(&actions, sockets[1], 1) == 0 &&
                            posix_spawn_file_actions_addclose(&actions, 2) == 0 &&
                            posix_spawn_file_actions_addclosefrom_np(&actions, 3) == 0;
    char program[] = "/proc/self/exe", option[] = "--davinci-file-worker";
    char* argv[] = {program, option, const_cast<char*>(directory.c_str()), nullptr};
    char* env[] = {nullptr};
    pid_t pid = -1;
    const int spawned = actions_ok ? posix_spawn(&pid, program, &actions, nullptr, argv, env) : -1;
    posix_spawn_file_actions_destroy(&actions);
    close(sockets[1]);
    if (spawned != 0) { close(sockets[0]); return "Error: cannot start file worker."; }
    const std::string input = request.dump();
    size_t written = 0;
    while (written < input.size()) {
        const ssize_t n = ::send(sockets[0], input.data() + written, input.size() - written, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        written += size_t(n);
    }
    shutdown(sockets[0], SHUT_WR);
    std::string output;
    char buffer[8192];
    bool too_large = false;
    for (;;) {
        const ssize_t n = read(sockets[0], buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (output.size() + size_t(n) > 9 * 1024 * 1024) { too_large = true; break; }
        output.append(buffer, size_t(n));
    }
    close(sockets[0]);
    if (too_large) kill(pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (written != input.size() || too_large || !WIFEXITED(status) || (WEXITSTATUS(status) != 0 && output.empty()))
        return "Error: file worker failed.";
    return output;
#else
    (void)directory;
    (void)request;
    return "Error: file enclosure unavailable.";
#endif
}

std::string dispatch(World& w, Id agent, const std::string& directory, const std::string& text, bool& retry) {
    const auto json = nlohmann::json::parse(text, nullptr, false);
    if (!json.is_object() || !json.contains("name") || !json["name"].is_string() ||
        !json.contains("arguments") || !json["arguments"].is_object())
        return "Invalid tool call: expected a name and an arguments object.";
    const std::string name = json["name"].get<std::string>();
    const auto& args = json["arguments"];
    if (name == "read" || name == "write" || name == "edit") {
        nlohmann::json request = json;
        request.erase("grants");
        if (name != "read" && !read_grants(w, agent, request["grants"])) { retry = true; return {}; }
        return run_file_worker(directory, request);
    }
    if (name == "send" || name == "stop") {
        if (!args.contains("agent") || !args["agent"].is_number_unsigned())
            return "Provide a numeric agent ID.";
        if (name == "send" && (!args.contains("text") || !args["text"].is_string()))
            return "Invalid send: provide text.";
        const Id target{args["agent"].get<uint64_t>()};
        const Identity* identity = w.get<Identity>(target);
        if (!identity || identity->ipad || (w.parent(target) != agent && w.parent(agent) != target))
            return "No such related agent.";
        if (name == "stop") {
            if (!send(w, target, agent, "Stop.", 0, uint8_t(Kind::Stop))) return "Could not stop the agent.";
            return "Stop requested.";
        }
        if (!send(w, target, agent, args["text"].get<std::string>())) return "Could not send the message.";
        return "Message sent.";
    }
    return "Tool unavailable: " + name + ".";
}

} // namespace

void tools(World& w, Id agent, Id boundary, const std::string& directory) {
    if (!pull(w)) return;
    Id seen = boundary;
    while (w.alive(agent)) {
        const History* history = w.get<History>(agent);
        if (!history) {
            if (!wait(w, agent, kForever)) return;
            continue;
        }
        const Id last = history->last;
        std::vector<Call> calls;
        std::unordered_set<uint64_t> answered;
        bool complete = true, stopped = false;
        Payloads::For needed(w.payloads(), agent);
        for (Id id = last; id != seen;) {
            const Entry* entry = w.get<Entry>(id);
            if (!id || !entry) { complete = false; break; }
            if (entry->kind == uint8_t(Kind::Stop)) stopped = true;
            if (entry->kind == uint8_t(Kind::Result)) answered.insert(entry->call);
            if (!stopped && entry->kind == uint8_t(Kind::Tool)) {
                const PayloadBytes* bytes = w.payloads().fetch(entry->text, w.step_number());
                if (!bytes) { complete = false; break; }
                std::string text;
                if (!bytes->empty()) text.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
                calls.push_back({entry->call, std::move(text)});
            }
            id = entry->previous;
        }
        bool sent = false;
        if (complete) {
            for (auto it = calls.rbegin(); it != calls.rend(); ++it) {
                if (answered.contains(it->number) || is_clang_call(it->text)) continue;
                bool retry = false;
                const std::string result = dispatch(w, agent, directory, it->text, retry);
                if (retry) { complete = false; break; }
                send(w, agent, {}, result, it->number, uint8_t(Kind::Result));
                answered.insert(it->number);
                sent = true;
            }
            if (complete) seen = last;
        }
        if (sent) push(w);
        if (!wait(w, agent, complete ? kForever : 0.01)) return;
    }
}

} // namespace dv::agents
