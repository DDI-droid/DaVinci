// In the place of Claude Code in the tests: speaks the documented stream-json and MCP, and plays the turns in $HOME/script.
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

extern char** environ;

namespace {

using Json = nlohmann::json;

std::string home() { return std::getenv("HOME"); }

std::mutex g_lines;
void note(const std::string& file, const Json& line) {
    std::lock_guard lock(g_lines);
    std::ofstream(home() + "/" + file, std::ios::app) << line.dump() << std::endl;
}

void say(const Json& message) { std::cout << message.dump() << std::endl; }

// What comes on stdin while a turn runs or none does.
class Input {
public:
    void read() {
        for (std::string line; std::getline(std::cin, line);) {
            std::lock_guard lock(mutex_);
            messages_.push_back(Json::parse(line));
            changed_.notify_all();
        }
        std::lock_guard lock(mutex_);
        ended_ = true;
        changed_.notify_all();
    }
    // The next of this type, left in its place for others; null at the end.
    Json next(const std::string& type) {
        std::unique_lock lock(mutex_);
        for (;;) {
            for (auto at = messages_.begin(); at != messages_.end(); ++at) {
                if ((*at)["type"] != type) continue;
                const Json message = *at;
                messages_.erase(at);
                return message;
            }
            if (ended_) return {};
            changed_.wait(lock);
        }
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Json> messages_;
    bool ended_ = false;
};

struct Answer {
    int status = 0;
    Json body;
};

struct Door {
    uint16_t port = 0;
    std::string authorization;

    Answer post(const Json& message, const std::string& as) const {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) std::_Exit(3);
        const std::string body = message.dump();
        const std::string request = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n" + (as.empty() ? "" : "Authorization: " + as + "\r\n") +
            "Accept: application/json, text/event-stream\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        for (size_t sent = 0; sent < request.size();) sent += size_t(send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL));
        std::string reply;
        char buffer[4096];
        size_t size = 0, head = std::string::npos;
        while (head == std::string::npos || reply.size() < head + 4 + size) {
            const ssize_t got = recv(fd, buffer, sizeof(buffer), 0);
            if (got <= 0) std::_Exit(4);
            reply.append(buffer, size_t(got));
            head = reply.find("\r\n\r\n");
            if (head != std::string::npos) size = std::strtoul(reply.c_str() + reply.find("Content-Length: ") + 16, nullptr, 10);
        }
        close(fd);
        return {std::atoi(reply.c_str() + 9), Json::parse(reply.substr(head + 4), nullptr, false)};
    }
    Json ask(const std::string& method, const Json& parameters) const {
        return post({{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}, {"params", parameters}}, authorization).body.at("result");
    }
};

void stream(const Json& event) { say({{"type", "stream_event"}, {"parent_tool_use_id", nullptr}, {"event", event}}); }
void begin_message() { stream({{"type", "message_start"}, {"message", {{"role", "assistant"}, {"usage", {{"input_tokens", 10}, {"cache_read_input_tokens", 200}, {"cache_creation_input_tokens", nullptr}}}}}}); }
void end_message(const char* reason) {
    stream({{"type", "message_delta"}, {"delta", {{"stop_reason", reason}}}, {"usage", {{"output_tokens", 7}}}});
    stream({{"type", "message_stop"}});
}
// Each block comes whole too, as an assistant message of its own.
void block(int index, const Json& start, const char* delta, const char* field, const std::string& content, const Json& whole) {
    stream({{"type", "content_block_start"}, {"index", index}, {"content_block", start}});
    for (size_t from = 0; from < content.size(); from += 8)
        stream({{"type", "content_block_delta"}, {"index", index}, {"delta", {{"type", delta}, {field, content.substr(from, 8)}}}});
    say({{"type", "assistant"}, {"parent_tool_use_id", nullptr}, {"message", {{"role", "assistant"}, {"content", Json::array({whole})}}}});
    stream({{"type", "content_block_stop"}, {"index", index}});
}

struct StandIn {
    Input input;
    Door door;
    std::string session;
    Json read = Json::array();

    void hear(const Json& message) {
        read.push_back(message.at("uuid"));
        note("told", message);
    }

    void call(const Json& step) {
        begin_message();
        int index = 0;
        const int turn = int(std::hash<std::string>{}(read.dump()) % 100000);
        for (const Json& tool : step.at("call")) {
            const std::string name = "mcp__davinci__" + tool.at("name").get<std::string>(), id = "toolu_" + std::to_string(turn) + "_" + std::to_string(index);
            block(index++, {{"type", "tool_use"}, {"id", id}, {"name", name}, {"input", Json::object()}}, "input_json_delta", "partial_json", tool.at("arguments").dump(),
                  {{"type", "tool_use"}, {"id", id}, {"name", name}, {"input", tool.at("arguments")}});
        }
        end_message("tool_use");
        std::vector<std::thread> calls;
        for (const Json& tool : step.at("call")) {
            calls.emplace_back([this, tool] {
                const Json result = door.ask("tools/call", {{"name", tool.at("name")}, {"arguments", tool.at("arguments")}});
                note("results", {{"arguments", tool.at("arguments")}, {"text", result.at("content").at(0).at("text")}});
            });
            if (step.contains("one_by_one")) calls.back().join();
        }
        for (std::thread& one : calls) if (one.joinable()) one.join();
    }

    void result(Json more) {
        Json message = {{"type", "result"}, {"subtype", "success"}, {"is_error", false}, {"session_id", session}, {"result", ""}, {"user_message_uuids", read}};
        if (!more.is_null()) message.update(more);
        say(message);
    }

    void turn(const Json& message, const Json& steps) {
        read = Json::array();
        hear(message);
        std::ofstream(home() + "/sessions/" + session) << "kept";
        say({{"type", "system"}, {"subtype", "init"}, {"session_id", session}, {"mcp_servers", Json::array({{{"name", "davinci"}, {"status", "connected"}}})}});
        for (const Json& step : steps) {
            if (step.contains("say")) {
                const std::string text = step["say"];
                begin_message();
                block(0, {{"type", "thinking"}, {"thinking", ""}}, "thinking_delta", "thinking", "A short thought.", {{"type", "thinking"}, {"thinking", "A short thought."}});
                block(1, {{"type", "text"}, {"text", ""}}, "text_delta", "text", text, {{"type", "text"}, {"text", text}});
                end_message("end_turn");
            } else if (step.contains("call")) {
                call(step);
                if (step.contains("hears")) hear(input.next("user"));
            } else if (step.contains("hang")) {
                begin_message();
                block(0, {{"type", "text"}, {"text", ""}}, "text_delta", "text", "Half a", {{"type", "text"}, {"text", "Half a"}});
                const Json request = input.next("control_request");
                if (request.is_null()) std::_Exit(0);
                note("interrupts", request);
                say({{"type", "control_response"}, {"response", {{"subtype", "success"}, {"request_id", request.at("request_id")}, {"response", {{"still_queued", Json::array()}}}}}});
                end_message("end_turn");
                return result({{"subtype", "error_during_execution"}, {"is_error", true}, {"errors", Json::array({"interrupted"})}});
            } else if (step.contains("knock")) {
                const Json message_to_it = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}, {"params", Json::object()}};
                note("knocks", door.post(message_to_it, "").status);
                note("knocks", door.post(message_to_it, "Bearer 0123456789abcdef").status);
                note("knocks", door.post(message_to_it, door.authorization).status);
            } else if (step.contains("die")) {
                std::_Exit(9);
            } else if (step.contains("error")) {
                say({{"type", "assistant"}, {"error", step["error"]}, {"message", {{"role", "assistant"}, {"content", Json::array({{{"type", "text"}, {"text", step["text"]}}})}}}});
                return result({{"is_error", true}, {"result", step["text"]}});
            }
        }
        result({});
    }
};

} // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    Json environment = Json::array();
    for (char** entry = environ; *entry; ++entry) environment.push_back(*entry);
    note("starts", {{"arguments", arguments}, {"environment", environment}, {"folder", std::filesystem::current_path().string()}, {"pid", getpid()}});

    StandIn self;
    self.session = "session-" + std::to_string(getpid());
    for (size_t i = 0; i + 1 < arguments.size(); ++i) {
        if (arguments[i] == "--resume") {
            self.session = arguments[i + 1];
            if (!std::filesystem::exists(home() + "/sessions/" + self.session)) {
                std::cerr << "No conversation found with session ID: " << self.session << std::endl;
                return 1;
            }
        }
        if (arguments[i] == "--mcp-config") {
            const Json server = Json::parse(std::ifstream(arguments[i + 1])).at("mcpServers").at("davinci");
            const std::string url = server.at("url");
            self.door = {uint16_t(std::atoi(url.c_str() + std::strlen("http://127.0.0.1:"))), server.at("headers").at("Authorization")};
        }
    }
    std::filesystem::create_directories(home() + "/sessions");
    self.door.ask("initialize", {{"protocolVersion", "2025-11-25"}, {"capabilities", Json::object()}, {"clientInfo", {{"name", "stand-in"}, {"version", "1"}}}});
    if (self.door.post({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}, self.door.authorization).status != 202) return 5;
    note("listed", self.door.ask("tools/list", Json::object()));

    std::thread([&] { self.input.read(); }).detach();
    for (Json message; !(message = self.input.next("user")).is_null();) {
        // Turns go on from one process to the next.
        size_t done = 0;
        std::ifstream(home() + "/done") >> done;
        std::ofstream(home() + "/done") << done + 1;
        self.turn(message, Json::parse(std::ifstream(home() + "/script")).at(done));
    }
    std::_Exit(0);
}
