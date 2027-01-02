#include "agent/claude_code.hpp"

#if defined(__linux__)

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <list>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

#include "agent/agents.hpp"
#include "agent/model_transport.hpp"

namespace dv::agents {
namespace {

constexpr const char* kProvider = "claude-code";
constexpr const char* kNewestOpus = "claude-opus-5-6";
constexpr const char* kServer = "davinci";
constexpr std::string_view kToolPrefix = "mcp__davinci__";
constexpr const char* kNoSession = "No conversation found";
constexpr size_t kLargestHead = size_t(64) << 10;
// The longest that Claude Code waits for a tool by itself, and the most of a result that it passes on.
constexpr int kToolTimeoutMs = 100000000, kLargestResult = 500000;

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept { std::swap(fd_, other.fd_); return *this; }
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    int get() const { return fd_; }

private:
    int fd_;
};

int checked(int result) {
    if (result < 0) throw std::runtime_error(std::string("Claude Code could not be reached: ") + std::strerror(errno));
    return result;
}

std::string random_hex(size_t bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string random(bytes, '\0'), result;
    checked(::getentropy(random.data(), bytes));
    for (const char c : random) {
        result.push_back(digits[uint8_t(c) >> 4]);
        result.push_back(digits[uint8_t(c) & 15]);
    }
    return result;
}

std::string random_uuid() {
    std::string hex = random_hex(16);
    hex[12] = '4';
    hex[16] = '8';
    for (const size_t at : {20, 16, 12, 8}) hex.insert(at, "-");
    return hex;
}

uint64_t number(const Json& object, const char* name) { return object.contains(name) && object[name].is_number() ? object[name].get<uint64_t>() : 0; }

std::string written(const Json& json) { return json.dump(-1, ' ', false, Json::error_handler_t::replace); }

std::string variable(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}

// Only what the program needs to find its sign-in and the network: no key, and nothing that would change how it works.
std::vector<std::string> environment() {
    std::vector<std::string> result{"CLAUDE_CODE_DISABLE_CLAUDE_MDS=1", "CLAUDE_CODE_DISABLE_AUTO_MEMORY=1", "CLAUDE_CODE_DISABLE_NONSTREAMING_FALLBACK=1",
                                    "MCP_PROTOCOL_NEGOTIATION=legacy", "MCP_DISCOVERY_CACHE=0"};
    for (const char* name : {"HOME", "USER", "LOGNAME", "PATH", "SHELL", "LANG", "LC_ALL", "LC_CTYPE", "TZ", "TMPDIR", "XDG_CONFIG_HOME", "XDG_CACHE_HOME",
                             "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_RUNTIME_DIR", "CLAUDE_CONFIG_DIR", "HTTPS_PROXY", "https_proxy", "NO_PROXY", "no_proxy",
                             "SSL_CERT_FILE", "NODE_EXTRA_CA_CERTS"})
        if (const char* value = std::getenv(name)) result.push_back(std::string(name) + "=" + value);
    return result;
}

std::vector<char*> pointers(const std::vector<std::string>& texts) {
    std::vector<char*> result;
    for (const std::string& text : texts) result.push_back(const_cast<char*>(text.c_str()));
    result.push_back(nullptr);
    return result;
}

struct Launch {
    char* const* arguments;
    char* const* environment;
    const char* folder;
    int in, out, errors;
    pid_t parent;
};

// In the new process: system calls only, since another thread may have held any lock.
[[noreturn]] void become(const Launch& l) {
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (::getppid() != l.parent) ::_exit(127);
    ::setpgid(0, 0);
    ::dup2(l.in, STDIN_FILENO);
    ::dup2(l.out, STDOUT_FILENO);
    ::dup2(l.errors, STDERR_FILENO);
    ::syscall(SYS_close_range, 3u, UINT_MAX, 0);
    sigset_t none;
    ::sigemptyset(&none);
    ::sigprocmask(SIG_SETMASK, &none, nullptr);
    if (::chdir(l.folder) == 0) ::execve(l.arguments[0], l.arguments, l.environment);
    ::_exit(127);
}

// False once the other end is closed.
bool read_all(int fd, std::string& into) {
    char buffer[65536];
    for (;;) {
        const ssize_t size = ::read(fd, buffer, sizeof(buffer));
        if (size > 0) into.append(buffer, size_t(size));
        else if (size == 0) return false;
        else if (errno != EINTR) return errno == EAGAIN;
    }
}

void write_some(int fd, std::string& from) {
    while (!from.empty()) {
        const ssize_t size = ::write(fd, from.data(), from.size());
        if (size > 0) from.erase(0, size_t(size));
        else if (errno == EAGAIN) return;
        else if (errno != EINTR) from.clear();
    }
}

std::string first_line(std::string text) {
    text.erase(0, text.find_first_not_of(" \r\n\t"));
    return text.substr(0, text.find('\n'));
}

// What went wrong, and what the user does about it.
std::string explained(const std::string& error, const std::string& text) {
    if (error == "authentication_failed" || error == "oauth_org_not_allowed" || text.find("/login") != std::string::npos)
        return "Claude Code isn't signed in on the main node; run `claude auth login` there, then send a message to go on.";
    if (error == "rate_limit" || text.find("You've hit your") != std::string::npos) {
        constexpr std::string_view resets = "resets ";
        const size_t at = text.find(resets);
        if (at == std::string::npos) return "The Claude plan's limit is reached for now; send a message later to go on.";
        return "The Claude plan's limit is reached until " + first_line(text.substr(at + resets.size())) + "; send a message after that to go on.";
    }
    return "Claude Code could not answer on the main node: " + first_line(text);
}

// One process for one agent, and the door through which it calls DaVinci's tools. All of it is done on one thread.
class ClaudeCode final : public Model {
public:
    ClaudeCode(ModelSettings settings, std::string folder)
        : settings_(std::move(settings)), folder_(folder.empty() ? "." : std::move(folder)), environment_(environment()), places_(variable("PATH")),
          wake_(checked(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK))) {
        // Where its own installer puts it, which a service's PATH often lacks.
        if (const std::string home = variable("HOME"); !home.empty()) places_ += ":" + home + "/.local/bin";
    }
    ~ClaudeCode() override {
        stopping_ = true;
        wake();
        if (thread_.joinable()) thread_.join();
    }

    uint64_t start(std::shared_ptr<const ModelRequest> request) override {
        if (!request) return 0;
        std::lock_guard lock(mutex_);
        const uint64_t id = ++next_;
        if (!settings_.form_json.empty()) {
            events_.push_back({id, request, {ModelEventKind::Error, {}, "Claude Code can't answer in the fixed form that this agent needs; give it a model with an API key."}, {}});
            events_.push_back({id, request, {ModelEventKind::End, {}, {}}, {}});
            return id;
        }
        live_.insert(id);
        incoming_.push_back({id, std::move(request)});
        if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
        wake();
        return id;
    }
    void cancel(uint64_t id) override {
        std::lock_guard lock(mutex_);
        live_.erase(id);
        std::erase_if(events_, [&](const ModelEvent& event) { return event.call == id; });
        std::erase_if(incoming_, [&](const Call& call) { return call.id == id; });
        wake();
    }
    std::vector<ModelEvent> poll() override {
        std::lock_guard lock(mutex_);
        return std::exchange(events_, {});
    }
    bool active() const override {
        std::lock_guard lock(mutex_);
        return !live_.empty() || !events_.empty();
    }

private:
    struct Call {
        uint64_t id = 0;
        std::shared_ptr<const ModelRequest> request;
    };
    struct Tool {
        std::string id, name;
        Json arguments;
        std::optional<std::string> result;
        bool answered = false;
    };
    // A connection to the door; it waits while its tool runs.
    struct Caller {
        Fd fd;
        std::string in, out, name;
        Json id, arguments;
        bool waits = false, leaves = false;
    };

    void wake() {
        const uint64_t one = 1;
        [[maybe_unused]] const ssize_t size = ::write(wake_.get(), &one, sizeof(one));
    }

    void run() {
        // A write to a program that has ended says so instead.
        sigset_t pipe;
        ::sigemptyset(&pipe);
        ::sigaddset(&pipe, SIGPIPE);
        ::pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
        while (!stopping_) {
            try {
                drop_cancelled();
                while (!call_ && (turn_.empty() || tools_wait_) && next_call()) begin();
                wait();
            } catch (const std::exception& e) {
                fail(e.what());
            }
        }
        end_process();
    }

    bool next_call() {
        std::lock_guard lock(mutex_);
        if (incoming_.empty()) return false;
        call_ = std::move(incoming_.front());
        incoming_.pop_front();
        return true;
    }

    void drop_cancelled() {
        {
            std::lock_guard lock(mutex_);
            if (!call_ || live_.contains(call_->id)) return;
        }
        call_.reset();
        interrupt();
    }

    void interrupt() { say({{"type", "control_request"}, {"request_id", random_hex(8)}, {"request", {{"subtype", "interrupt"}}}}); }

    void begin() {
        usage_ = {};
        answered_ = false;
        error_.clear();
        const std::vector<const Line*> history = lines(*call_->request);
        if (!pid_) {
            recall(history);
            if (!start_process()) return;
        }
        Json told = news(history);
        if (told.empty() && !tools_wait_) told.push_back({{"type", "text"}, {"text", "Continue."}});
        if (!told.empty()) {
            turn_ = random_uuid();
            say({{"type", "user"}, {"uuid", turn_}, {"parent_tool_use_id", nullptr}, {"client_composed", true}, {"message", {{"role", "user"}, {"content", std::move(told)}}}});
        }
        if (!tools_wait_) return;
        for (Tool& tool : tools_)
            if (!tool.result) tool.result = "Interrupted.";
        tools_wait_ = false;
        answer_callers();
    }

    // The session that an earlier process had, and how much of the history it knows.
    void recall(const std::vector<const Line*>& history) {
        session_.clear();
        seen_ = 0;
        heard_ = Json::object();
        if (lost_) return;
        for (auto line = history.rbegin(); line != history.rend(); ++line) {
            if ((*line)->state.provider != kProvider) continue;
            const Json state = Json::parse((*line)->state.data);
            session_ = state.at("session").get<std::string>();
            seen_ = std::min(state.at("seen").get<size_t>(), history.size());
            heard_ = state.at("heard");
            return;
        }
    }

    ProviderState state(const std::string& tool = {}) const {
        if (session_.empty()) return {};
        return {kProvider, written({{"session", session_}, {"seen", seen_}, {"heard", heard_}, {"tool", tool}})};
    }

    // What the session doesn't know yet, as one message of the user; the results of waiting tools go to those.
    Json news(const std::vector<const Line*>& history) {
        Json content = Json::array();
        const auto add = [&](const std::string& who, const std::string& text, bool goes_on = false) {
            if (text.empty()) return;
            if (content.empty() || content.back().at("type") != "text") content.push_back({{"type", "text"}, {"text", who + text}});
            else content.back()["text"] = content.back()["text"].get<std::string>() + (goes_on ? "" : "\n\n" + who) + text;
        };
        const bool retold = session_.empty() && std::any_of(history.begin(), history.end(), [](const Line* line) {
            return Kind(line->kind) == Kind::Answer || Kind(line->kind) == Kind::Tool;
        });
        if (retold) add("", "You work on this already. What was said and done so far:");
        std::unordered_map<uint64_t, const Line*> calls;
        bool speaking = false;
        for (size_t i = seen_; i < history.size(); ++i) {
            const Line& line = *history[i];
            const Kind kind = Kind(line.kind);
            if (kind == Kind::Message || kind == Kind::Said) {
                add(retold ? "To you: " : "", line.text);
                for (const ModelPicture& picture : line.pictures)
                    content.push_back({{"type", "image"}, {"source", {{"type", "base64"}, {"media_type", picture.media_type}, {"data", base64(picture.bytes)}}}});
            } else if (kind == Kind::Tool) {
                calls[line.call] = &line;
                if (retold) add("You called a tool: ", line.text);
            } else if (kind == Kind::Result) {
                const Line* const call = calls.contains(line.call) ? calls[line.call] : nullptr;
                if (Tool* const tool = waiting(call)) tool->result = line.text;
                else add(call ? "The result of " + call->text + ": " : "The result of a tool: ", line.text);
            } else if (kind == Kind::Answer && retold) {
                add("You: ", line.text, speaking);
            }
            speaking = kind == Kind::Answer;
        }
        seen_ = history.size();
        for (const ConversationSnapshot& conversation : call_->request->conversations) {
            const std::vector<const Line*> spoken = lines(conversation);
            const std::string key = std::to_string(conversation.interaction.v);
            for (size_t i = heard_.value(key, size_t(0)); i < spoken.size(); ++i)
                add(Kind(spoken[i]->kind) == Kind::Heard ? "The interaction agent said to the person: " : "The person said to the interaction agent: ", spoken[i]->text);
            heard_[key] = spoken.size();
        }
        return content;
    }

    Tool* waiting(const Line* call) {
        if (!tools_wait_ || !call || call->state.provider != kProvider) return nullptr;
        const std::string id = Json::parse(call->state.data).at("tool").get<std::string>();
        const auto found = std::find_if(tools_.begin(), tools_.end(), [&](const Tool& tool) { return tool.id == id; });
        return found == tools_.end() ? nullptr : &*found;
    }

    std::string program() const {
        for (size_t from = 0; from <= places_.size();) {
            const size_t to = std::min(places_.find(':', from), places_.size());
            const std::string path = places_.substr(from, to - from) + "/claude";
            if (to > from && ::access(path.c_str(), X_OK) == 0) return path;
            from = to + 1;
        }
        return {};
    }

    bool start_process() {
        const std::string found = program();
        if (found.empty()) {
            fail("Claude Code isn't installed on the main node; install it there, run `claude auth login`, then send a message to go on.");
            return false;
        }
        open_door();
        write_configuration();
        std::vector<std::string> arguments{found, "-p", "--input-format", "stream-json", "--output-format", "stream-json", "--verbose", "--include-partial-messages",
            "--setting-sources=", "--disable-slash-commands", "--tools", "", "--strict-mcp-config", "--mcp-config", configuration_,
            "--allowedTools", std::string(kToolPrefix) + "*", "--model", settings_.model.empty() ? kNewestOpus : settings_.model,
            "--system-prompt-snapshot", "off", "--system-prompt=" + settings_.instructions};
        if (!settings_.effort.empty()) arguments.insert(arguments.end(), {"--effort", settings_.effort});
        if (!session_.empty()) arguments.insert(arguments.end(), {"--resume", session_});

        int in[2], out[2], errors[2];
        checked(::pipe2(in, O_CLOEXEC));
        Fd its_in(in[0]), our_in(in[1]);
        checked(::pipe2(out, O_CLOEXEC));
        Fd our_out(out[0]), its_out(out[1]);
        checked(::pipe2(errors, O_CLOEXEC));
        Fd our_errors(errors[0]), its_errors(errors[1]);
        for (const Fd* fd : {&our_in, &our_out, &our_errors}) checked(::fcntl(fd->get(), F_SETFL, O_NONBLOCK));
        const std::vector<char*> argv = pointers(arguments), envp = pointers(environment_);
        const Launch launch{argv.data(), envp.data(), folder_.c_str(), its_in.get(), its_out.get(), its_errors.get(), ::getpid()};
        const long pid = ::syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
        if (pid == 0) become(launch);
        pid_ = pid_t(checked(int(pid)));
        ::setpgid(pid_, pid_);
        in_ = std::move(our_in);
        out_ = std::move(our_out);
        errors_ = std::move(our_errors);
        return true;
    }

    // With the secret in it, so it is the user's alone and goes once it has been read.
    void write_configuration() {
        const Json server = {{"type", "http"}, {"url", "http://127.0.0.1:" + std::to_string(port_) + "/mcp"}, {"headers", {{"Authorization", "Bearer " + secret_}}},
                             {"timeout", kToolTimeoutMs}, {"alwaysLoad", true}};
        const std::string folder = variable("TMPDIR");
        configuration_ = (folder.empty() ? "/tmp" : folder) + "/davinci-claude-XXXXXX.json";
        const Fd file(checked(::mkostemps(configuration_.data(), 5, O_CLOEXEC)));
        const std::string text = written({{"mcpServers", {{kServer, server}}}});
        if (::write(file.get(), text.data(), text.size()) != ssize_t(text.size())) throw std::runtime_error("Claude Code could not be started: its configuration could not be written");
    }

    void remove_configuration() {
        if (!configuration_.empty()) ::unlink(configuration_.c_str());
        configuration_.clear();
    }

    void end_process() {
        remove_configuration();
        if (pid_) {
            ::kill(-pid_, SIGTERM);
            for (int i = 0; i < 200 && ::waitpid(pid_, nullptr, WNOHANG) == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            ::kill(-pid_, SIGKILL);
            ::waitpid(pid_, nullptr, 0);
        }
        pid_ = 0;
        running_ = false;
        in_ = Fd();
        out_ = Fd();
        errors_ = Fd();
        input_.clear();
        output_.clear();
        said_wrong_.clear();
        turn_over();
    }

    void turn_over() {
        turn_.clear();
        tools_.clear();
        tools_wait_ = false;
        callers_.remove_if([](const Caller& caller) { return caller.waits; });
    }

    void wait() {
        std::vector<pollfd> places{{wake_.get(), POLLIN, 0}, {out_.get(), POLLIN, 0}, {errors_.get(), POLLIN, 0}, {input_.empty() ? -1 : in_.get(), POLLOUT, 0}, {door_.get(), POLLIN, 0}};
        for (const Caller& caller : callers_) places.push_back({caller.fd.get(), short(POLLIN | (caller.out.empty() ? 0 : POLLOUT)), 0});
        if (::poll(places.data(), places.size(), -1) < 0) return;
        if (places[0].revents) {
            uint64_t count;
            [[maybe_unused]] const ssize_t size = ::read(wake_.get(), &count, sizeof(count));
        }
        // Before the program's output, which can end the process and its callers.
        size_t place = 5;
        for (auto caller = callers_.begin(); caller != callers_.end(); ++place) {
            const bool stays = !places[place].revents || serve(*caller);
            caller = stays ? std::next(caller) : callers_.erase(caller);
        }
        if (places[4].revents) let_in();
        if (places[3].revents) write_some(in_.get(), input_);
        if (places[2].revents && !read_all(errors_.get(), said_wrong_)) errors_ = Fd();
        if (places[1].revents) read_output();
    }

    void say(const Json& message) {
        input_ += written(message) + "\n";
        write_some(in_.get(), input_);
    }

    void read_output() {
        const bool open = read_all(out_.get(), output_);
        const pid_t from = pid_;
        for (size_t end; pid_ == from && (end = output_.find('\n')) != std::string::npos;) {
            const Json message = Json::parse(output_.substr(0, end), nullptr, false);
            output_.erase(0, end + 1);
            if (message.is_object()) take(message);
        }
        if (!open && pid_ == from) gone();
    }

    void gone() {
        if (errors_.get() >= 0) read_all(errors_.get(), said_wrong_);
        if (!running_ && said_wrong_.find(kNoSession) != std::string::npos) return begin_anew();
        if (running_) fail("Claude Code stopped in the middle of its work on the main node; send a message to go on.");
        else fail("Claude Code could not start on the main node: " + first_line(said_wrong_));
    }

    // Its session is gone, so a new one is told the history.
    void begin_anew() {
        lost_ = true;
        if (call_) {
            std::lock_guard lock(mutex_);
            if (live_.contains(call_->id)) incoming_.push_front(std::move(*call_));
        }
        call_.reset();
        end_process();
    }

    void take(const Json& message) {
        const std::string type = message.value("type", std::string{});
        if (type == "system" && message.value("subtype", std::string{}) == "init") {
            session_ = message.at("session_id").get<std::string>();
            lost_ = false;
            running_ = true;
            remove_configuration();
            for (const Json& server : message.value("mcp_servers", Json::array()))
                if (server.value("name", std::string{}) == kServer && server.value("status", std::string{}) == "failed") return fail("Claude Code could not reach DaVinci's tools on the main node.");
        } else if (type == "stream_event") {
            stream(message.at("event"));
        } else if (type == "assistant" && message.contains("error")) {
            error_ = message["error"].get<std::string>();
        } else if (type == "result") {
            result(message);
        }
    }

    void stream(const Json& event) {
        const std::string type = event.value("type", std::string{});
        if (type == "message_start") {
            asked_.clear();
            stop_reason_.clear();
            const Json usage = event.at("message").value("usage", Json::object());
            usage_.fresh += number(usage, "input_tokens");
            usage_.cached += number(usage, "cache_read_input_tokens");
            usage_.written += number(usage, "cache_creation_input_tokens");
        } else if (type == "content_block_start") {
            block_ = event.at("content_block");
            streamed_.clear();
        } else if (type == "content_block_delta") {
            const Json& delta = event.at("delta");
            const std::string kind = delta.value("type", std::string{});
            if (kind == "text_delta") {
                answered_ = true;
                emit({ModelEventKind::Text, {}, delta.at("text").get<std::string>()});
            } else if (kind == "thinking_delta") streamed_ += delta.at("thinking").get<std::string>();
            else if (kind == "input_json_delta") streamed_ += delta.at("partial_json").get<std::string>();
        } else if (type == "content_block_stop") {
            const std::string kind = block_.value("type", std::string{});
            if (kind == "thinking" && !streamed_.empty()) emit({ModelEventKind::Reasoning, {}, streamed_});
            if (kind == "tool_use") ask(block_.at("id").get<std::string>(), block_.at("name").get<std::string>());
        } else if (type == "message_delta") {
            const Json reason = event.at("delta").value("stop_reason", Json());
            if (reason.is_string()) stop_reason_ = reason.get<std::string>();
            usage_.output += number(event.value("usage", Json::object()), "output_tokens");
            usage_.available = true;
        } else if (type == "message_stop" && stop_reason_ == "tool_use" && !asked_.empty() && call_) {
            call_tools();
        }
    }

    // One that DaVinci doesn't have is refused by Claude Code itself.
    void ask(std::string id, const std::string& name) {
        if (!name.starts_with(kToolPrefix)) return;
        std::string ours = name.substr(kToolPrefix.size());
        if (std::none_of(tools_offered().begin(), tools_offered().end(), [&](const Json& tool) { return tool.at("name") == ours; })) return;
        asked_.push_back({std::move(id), std::move(ours), streamed_.empty() ? Json::object() : Json::parse(streamed_), {}});
    }

    void call_tools() {
        tools_ = std::exchange(asked_, {});
        tools_wait_ = true;
        for (const Tool& tool : tools_) emit({ModelEventKind::Tool, {}, written({{"name", tool.name}, {"arguments", tool.arguments}}), state(tool.id)});
        finish(state());
    }

    void result(const Json& message) {
        const Json read = message.value("user_message_uuids", Json::array());
        // The last message came too late for this turn and has one of its own.
        if (!read.empty() && std::find(read.begin(), read.end(), Json(turn_)) == read.end()) {
            if (!call_ && !turn_.empty()) interrupt();
            return;
        }
        std::string text = message.value("result", std::string{});
        for (const Json& error : message.value("errors", Json::array())) text += error.get<std::string>() + "\n";
        if (text.find(kNoSession) != std::string::npos && !running_) return begin_anew();
        turn_over();
        if (!call_) return;
        if (message.value("is_error", false) || message.value("subtype", std::string{}) != "success") return fail(explained(error_, text));
        if (!answered_) emit({ModelEventKind::Error, {}, "The model returned an empty answer."});
        finish(state());
    }

    void emit(ModelPiece piece, ModelUsage usage = {}) {
        if (!call_) return;
        std::lock_guard lock(mutex_);
        if (live_.contains(call_->id)) events_.push_back({call_->id, call_->request, std::move(piece), usage});
    }

    void finish(ProviderState state) {
        emit({ModelEventKind::End, {}, {}, std::move(state)}, usage_);
        {
            std::lock_guard lock(mutex_);
            live_.erase(call_->id);
        }
        call_.reset();
    }

    // The next request goes on in a new process; without a state here it says again what this one may have missed.
    void fail(const std::string& why) {
        end_process();
        if (!call_) return;
        emit({ModelEventKind::Error, {}, why});
        finish({});
    }

    // The door is an MCP server on this machine; only who has the secret gets in.
    void open_door() {
        if (door_.get() >= 0) return;
        Fd door(checked(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(address);
        checked(::bind(door.get(), reinterpret_cast<const sockaddr*>(&address), size));
        checked(::listen(door.get(), 16));
        checked(::getsockname(door.get(), reinterpret_cast<sockaddr*>(&address), &size));
        port_ = ntohs(address.sin_port);
        secret_ = random_hex(32);
        door_ = std::move(door);
    }

    void let_in() {
        for (int fd; (fd = ::accept4(door_.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0;) callers_.emplace_back().fd = Fd(fd);
    }

    // False when the connection is over.
    bool serve(Caller& caller) {
        if (!read_all(caller.fd.get(), caller.in)) return false;
        while (!caller.waits && !caller.leaves) {
            const size_t head = caller.in.find("\r\n\r\n");
            if (head == std::string::npos) {
                if (caller.in.size() > kLargestHead) return false;
                break;
            }
            std::string header = caller.in.substr(0, head + 2);
            std::transform(header.begin(), header.end(), header.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; });
            constexpr std::string_view length = "\r\ncontent-length:";
            const size_t at = header.find(length);
            if (header.find("\r\nauthorization: bearer " + secret_ + "\r\n") == std::string::npos) refuse(caller, "401 Unauthorized");
            else if (!header.starts_with("post ") || at == std::string::npos) refuse(caller, "405 Method Not Allowed");
            else {
                const size_t size = std::strtoul(header.c_str() + at + length.size(), nullptr, 10);
                if (caller.in.size() - head - 4 < size) break;
                const Json message = Json::parse(caller.in.substr(head + 4, size), nullptr, false);
                caller.in.erase(0, head + 4 + size);
                answer(caller, message);
            }
        }
        write_some(caller.fd.get(), caller.out);
        return !caller.leaves || !caller.out.empty();
    }

    static void refuse(Caller& caller, const std::string& status) {
        caller.out += "HTTP/1.1 " + status + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        caller.leaves = true;
    }

    static void reply(Caller& caller, const Json& id, const char* kind, const Json& value) {
        const std::string body = written({{"jsonrpc", "2.0"}, {"id", id}, {kind, value}});
        caller.out += "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    void answer(Caller& caller, const Json& message) {
        if (!message.is_object() || !message.contains("id") || !message.contains("method")) {
            caller.out += "HTTP/1.1 202 Accepted\r\nContent-Length: 0\r\n\r\n";
            return;
        }
        const Json& id = message["id"];
        const Json parameters = message.value("params", Json::object());
        const std::string method = message["method"].get<std::string>();
        if (method == "initialize")
            reply(caller, id, "result", {{"protocolVersion", parameters.at("protocolVersion")}, {"capabilities", {{"tools", Json::object()}}}, {"serverInfo", {{"name", kServer}, {"version", "1"}}}});
        else if (method == "ping") reply(caller, id, "result", Json::object());
        else if (method == "tools/list") reply(caller, id, "result", {{"tools", tools_listed()}});
        else if (method == "tools/call") {
            caller.waits = true;
            caller.id = id;
            caller.name = parameters.at("name").get<std::string>();
            caller.arguments = parameters.value("arguments", Json::object());
            answer_callers();
        } else reply(caller, id, "error", {{"code", -32601}, {"message", "Method not found"}});
    }

    const Json& tools_offered() {
        if (offered_.is_null()) offered_ = settings_.tools_json.empty() ? Json::array() : Json::parse(settings_.tools_json);
        return offered_;
    }

    Json tools_listed() {
        Json listed = Json::array();
        for (const Json& tool : tools_offered())
            listed.push_back({{"name", tool.at("name")}, {"description", tool.value("description", std::string{})}, {"inputSchema", tool.at("input_schema")},
                              {"_meta", {{"anthropic/maxResultSizeChars", kLargestResult}}}});
        return listed;
    }

    // A call comes here once Claude Code gets to it: with the others of its answer, or after them.
    Tool* called(const Caller& caller) {
        Tool* same_name = nullptr;
        for (Tool& tool : tools_) {
            if (tool.answered || tool.name != caller.name) continue;
            if (tool.arguments == caller.arguments) return &tool;
            if (!same_name) same_name = &tool;
        }
        return same_name;
    }

    void answer_callers() {
        for (Caller& caller : callers_) {
            Tool* const tool = caller.waits ? called(caller) : nullptr;
            if (!tool || !tool->result) continue;
            tool->answered = true;
            caller.waits = false;
            reply(caller, caller.id, "result", {{"content", Json::array({{{"type", "text"}, {"text", *tool->result}}})}});
            write_some(caller.fd.get(), caller.out);
        }
    }

    const ModelSettings settings_;
    const std::string folder_;
    const std::vector<std::string> environment_;
    std::string places_;

    // What the agent's loop shares with the thread.
    mutable std::mutex mutex_;
    uint64_t next_ = 0;
    std::set<uint64_t> live_;
    std::deque<Call> incoming_;
    std::vector<ModelEvent> events_;
    std::atomic<bool> stopping_{false};
    Fd wake_;
    std::thread thread_;

    // The request that is answered now.
    std::optional<Call> call_;
    ModelUsage usage_;
    std::string error_;
    bool answered_ = false;

    // The process and its session.
    pid_t pid_ = 0;
    Fd in_, out_, errors_;
    std::string input_, output_, said_wrong_, configuration_, session_;
    size_t seen_ = 0;
    Json heard_ = Json::object();
    bool running_ = false, lost_ = false;

    // The turn is known by the message that it answers last; it waits while DaVinci runs its tools.
    std::string turn_, stop_reason_, streamed_;
    Json block_;
    std::vector<Tool> asked_, tools_;
    bool tools_wait_ = false;

    Fd door_;
    uint16_t port_ = 0;
    std::string secret_;
    std::list<Caller> callers_;
    Json offered_;
};

} // namespace

std::unique_ptr<Model> claude_code_model(ModelSettings settings, std::string folder) { return std::make_unique<ClaudeCode>(std::move(settings), std::move(folder)); }

} // namespace dv::agents

#else

namespace dv::agents {

// Agents run on the main node, which is a Linux machine.
std::unique_ptr<Model> claude_code_model(ModelSettings, std::string) { return {}; }

} // namespace dv::agents

#endif
