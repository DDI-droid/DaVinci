#include "agent/model_transport.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <strings.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

#include "agent/agents.hpp"
#include "davinci/bytes.hpp"

namespace dv::agents {

std::vector<std::byte> encode_model_settings(const ModelSettings& settings) {
    Writer out;
    out.u32(0x324d5644);
    out.str(settings.provider);
    out.str(settings.model);
    out.str(settings.effort);
    out.str(settings.instructions);
    out.str(settings.tools_json);
    out.str(settings.form_json);
    return std::move(out.buf());
}

std::vector<std::byte> encode_model_routes(const ModelRoutes& routes) {
    Writer out;
    out.str(routes.claude.key);
    out.str(routes.claude.base_url);
    out.str(routes.claude.error);
    out.str(routes.openai.key);
    out.str(routes.openai.base_url);
    out.str(routes.openai.error);
    return std::move(out.buf());
}

bool decode_model_routes(std::span<const std::byte> bytes, ModelRoutes& routes) {
    Reader in(bytes);
    auto read = [&](std::string& value) {
        const auto [data, size] = in.bytes();
        value.assign(size ? reinterpret_cast<const char*>(data) : "", size);
    };
    ModelRoutes parsed;
    read(parsed.claude.key);
    read(parsed.claude.base_url);
    read(parsed.claude.error);
    read(parsed.openai.key);
    read(parsed.openai.base_url);
    read(parsed.openai.error);
    if (in.failed() || !in.done()) return false;
    routes = std::move(parsed);
    return true;
}

ModelFactory model_factory(ModelSettings defaults, std::shared_ptr<const ModelRoutes> routes) {
    return [defaults = std::move(defaults), routes = std::move(routes)](std::span<const std::byte> bytes) -> std::unique_ptr<Model> {
        ModelSettings settings = defaults;
        if (!bytes.empty()) {
            Reader in(bytes);
            if (in.u32() != 0x324d5644) return {};
            settings = {};
            auto read = [&](std::string& out) {
                const auto [data, size] = in.bytes();
                if (size) out.assign(reinterpret_cast<const char*>(data), size);
            };
            read(settings.provider);
            read(settings.model);
            read(settings.effort);
            read(settings.instructions);
            read(settings.tools_json);
            read(settings.form_json);
            if (in.failed() || !in.done()) return {};
        }
        if (settings.model.empty()) return {};
        if (settings.provider == "claude") return claude_model(std::move(settings), routes ? routes->claude : ModelRoute{});
        if (settings.provider == "openai") return openai_model(std::move(settings), routes ? routes->openai : ModelRoute{});
        return {};
    };
}

std::string base64(std::span<const std::byte> bytes) {
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve(((bytes.size() + 2) / 3) * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const unsigned a = unsigned(bytes[i]);
        const unsigned b = i + 1 < bytes.size() ? unsigned(bytes[i + 1]) : 0;
        const unsigned c = i + 2 < bytes.size() ? unsigned(bytes[i + 2]) : 0;
        result.push_back(alphabet[a >> 2]);
        result.push_back(alphabet[((a & 3) << 4) | (b >> 4)]);
        result.push_back(i + 1 < bytes.size() ? alphabet[((b & 15) << 2) | (c >> 6)] : '=');
        result.push_back(i + 2 < bytes.size() ? alphabet[c & 63] : '=');
    }
    return result;
}

namespace {
std::vector<const Line*> collect_lines(const std::shared_ptr<const HistoryChunk>& tail, const std::vector<Line>& entries) {
    std::vector<const HistoryChunk*> chunks;
    for (auto chunk = tail; chunk; chunk = chunk->previous) chunks.push_back(chunk.get());
    std::vector<const Line*> result;
    for (auto it = chunks.rbegin(); it != chunks.rend(); ++it)
        for (const auto& entry : (*it)->entries) result.push_back(&entry);
    for (const auto& entry : entries) result.push_back(&entry);
    return result;
}
} // namespace

std::vector<const Line*> lines(const ModelRequest& request) { return collect_lines(request.tail, request.entries); }
std::vector<const Line*> lines(const ConversationSnapshot& conversation) { return collect_lines(conversation.tail, conversation.entries); }

void ordered_lines(const std::vector<const Line*>& history, const std::function<void(const Line&)>& emit) {
    const auto answer = [](Kind kind) { return kind == Kind::Reasoning || kind == Kind::Answer || kind == Kind::Tool; };
    std::vector<bool> used(history.size());
    for (size_t i = 0; i < history.size(); ++i) {
        if (used[i]) continue;
        if (!answer(Kind(history[i]->kind))) { emit(*history[i]); continue; }
        size_t end = i;
        bool closed = false;
        for (; end < history.size(); ++end) {
            const auto kind = Kind(history[end]->kind);
            if (kind == Kind::End || kind == Kind::Stop) { ++end; closed = true; break; }
        }
        if (!closed) {
            bool has_tool = false, after_result = false, after_message = false;
            for (end = i; end < history.size(); ++end) {
                const auto kind = Kind(history[end]->kind);
                if (end != i && answer(kind) && (after_result || (after_message && !has_tool))) break;
                if (kind == Kind::Tool) has_tool = true;
                if (kind == Kind::Result) after_result = true;
                if (kind == Kind::Message || kind == Kind::Said) after_message = true;
            }
        }
        std::vector<uint64_t> calls;
        for (size_t j = i; j < end; ++j) {
            const auto kind = Kind(history[j]->kind);
            if (!used[j] && answer(kind)) {
                emit(*history[j]);
                used[j] = true;
                if (kind == Kind::Tool) calls.push_back(history[j]->call);
            }
        }
        std::vector<bool> found(calls.size());
        for (size_t j = i; j < history.size(); ++j) {
            if (j >= end && answer(Kind(history[j]->kind))) break;
            if (used[j] || Kind(history[j]->kind) != Kind::Result) continue;
            for (size_t k = 0; k < calls.size(); ++k) if (!found[k] && history[j]->call == calls[k]) {
                emit(*history[j]);
                used[j] = true;
                found[k] = true;
                break;
            }
        }
        for (size_t k = 0; k < calls.size(); ++k) if (!found[k]) {
            Line missing;
            missing.kind = uint8_t(Kind::Result);
            missing.call = calls[k];
            missing.text = "Interrupted.";
            emit(missing);
        }
    }
}

namespace {

using Clock = std::chrono::steady_clock;
struct Call;
struct Shared {
    std::mutex mutex;
    uint64_t next = 0;
    std::unordered_map<uint64_t, std::shared_ptr<Call>> calls;
    std::vector<ModelEvent> events;
};

// Reads only a top-level JSON string named say; the ordinary form text remains untouched.
struct FormSpeech {
    int depth = 0;
    bool started = false, quoted = false, escaped = false, key = false, value = false;
    bool expect_key = false, say = false, spoken = false;
    std::string literal;

    std::string feed(std::string_view text) {
        for (char c : text) {
            if (quoted) {
                literal.push_back(c);
                if (escaped) { escaped = false; continue; }
                if (c == '\\') { escaped = true; continue; }
                if (c != '"') continue;
                quoted = false;
                auto decoded = nlohmann::json::parse(literal, nullptr, false);
                if (key) say = decoded.is_string() && decoded.get<std::string>() == "say";
                if (value && !spoken && decoded.is_string()) {
                    spoken = true;
                    return decoded.get<std::string>();
                }
                continue;
            }
            if (!started) {
                if (c == '{') { started = true; depth = 1; expect_key = true; }
                continue;
            }
            if (c == '"') {
                quoted = true;
                key = depth == 1 && expect_key;
                value = depth == 1 && !expect_key && say;
                literal.assign(1, c);
            } else if (c == '{' || c == '[') ++depth;
            else if (c == '}' || c == ']') --depth;
            else if (depth == 1 && c == ':') expect_key = false;
            else if (depth == 1 && c == ',') { expect_key = true; say = false; }
        }
        return {};
    }
};

struct Call {
    uint64_t id = 0;
    std::shared_ptr<Shared> owner;
    std::shared_ptr<const ModelRequest> request;
    std::shared_ptr<const ModelSettings> settings;
    std::shared_ptr<const ModelRoute> route;
    StreamFactory factory;
    std::unique_ptr<ModelStream> stream;
    CURL* easy = nullptr;
    curl_slist* headers = nullptr;
    std::string body, line, data, error_body;
    long status = 0;
    double retry_after = -1;
    unsigned tries = 0;
    bool delivered = false, bad_stream = false, retry_milliseconds = false, speak_form = false;
    FormSpeech form_speech;
    std::atomic<bool> cancelled{false};
    std::mutex done_mutex;
    std::condition_variable done_cv;
    bool done = false;
    Clock::time_point retry_at{};

    void emit(ModelPiece piece, ModelUsage usage = {}) {
        if (cancelled) return;
        delivered = true;
        std::string speech;
        if (speak_form && piece.kind == ModelEventKind::Text) speech = form_speech.feed(piece.text);
        std::lock_guard lock(owner->mutex);
        if (!cancelled) {
            owner->events.push_back({id, request, std::move(piece), usage});
            if (!speech.empty()) owner->events.push_back({id, request, {ModelEventKind::Speech, {}, std::move(speech)}, {}});
        }
    }

    void finish() {
        {
            std::lock_guard lock(owner->mutex);
            owner->calls.erase(id);
        }
        {
            std::lock_guard lock(done_mutex);
            done = true;
        }
        done_cv.notify_all();
    }

    void error(const std::string& message) {
        emit({ModelEventKind::Error, {}, message});
        emit({ModelEventKind::End, {}, {}});
    }
};

std::string ca_file() {
    if (const char* named = std::getenv("SSL_CERT_FILE"); named && *named) return named;
    for (const char* path : {"/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", "/etc/ssl/certs/ca-certificates.crt",
                             "/etc/pki/tls/certs/ca-bundle.crt", "/usr/share/ssl/certs/ca-bundle.crt",
                             "/usr/local/share/certs/ca-root-nss.crt", "/etc/ssl/cert.pem"}) {
        if (std::ifstream(path).good()) return path;
    }
    return {};
}

bool quota(const Call& call) {
    const Json body = Json::parse(call.error_body, nullptr, false);
    if (body.is_discarded() || !body.contains("error") || !body["error"].is_object()) return false;
    const Json& error = body["error"];
    const std::string code = error.contains("code") && error["code"].is_string() ? error["code"].get<std::string>() : "";
    const std::string type = error.contains("type") && error["type"].is_string() ? error["type"].get<std::string>() : "";
    if (type == "insufficient_quota" || type == "billing_error" || code.find("spend_limit") != std::string::npos ||
        code.find("usage_limit") != std::string::npos || code == "credit_balance_exhausted") return true;
    if (error.contains("details") && error["details"].is_object()) {
        const Json& details = error["details"];
        return details.contains("error_code") && details["error_code"].is_string() && details["error_code"] == "enforced_spend_limit_reached";
    }
    return false;
}

std::string error_text(const Call& call, CURLcode code) {
    if (call.status == 401 || call.status == 403) return "The model key is invalid or lacks permission.";
    if (call.status == 402 || quota(call)) return "The model account has no available credit or has reached its spending limit.";
    if (call.status == 429) return "The model service received too many requests; try again later.";
    if (call.status == 529 || call.status == 503) return "The model service is overloaded; try again later.";
    if (code != CURLE_OK) return call.delivered ? "The connection was lost during the model response." : "Could not connect to the model service.";
    if (call.status >= 400) return "The model service rejected the request.";
    return "The model response ended before it was complete.";
}

size_t read_header(char* bytes, size_t size, size_t count, void* user) {
    auto& call = *static_cast<Call*>(user);
    const size_t length = size * count;
    std::string_view line(bytes, length);
    if (line.starts_with("HTTP/")) {
        const size_t space = line.find(' ');
        const std::string header(line);
        if (space != std::string_view::npos) call.status = std::strtol(header.c_str() + space + 1, nullptr, 10);
        call.retry_after = -1;
        call.retry_milliseconds = false;
        call.error_body.clear();
    } else {
        const std::string header(line);
        const bool milliseconds = header.size() >= 15 && strncasecmp(header.c_str(), "retry-after-ms:", 15) == 0;
        const bool seconds = header.size() >= 12 && strncasecmp(header.c_str(), "retry-after:", 12) == 0;
        if (milliseconds || (seconds && !call.retry_milliseconds)) {
            const char* start = header.c_str() + (milliseconds ? 15 : 12);
            char* end = nullptr;
            const double value = std::strtod(start, &end);
            if (end != start && std::isfinite(value) && value >= 0) {
                call.retry_after = milliseconds ? value / 1000.0 : value;
                call.retry_milliseconds = milliseconds;
            } else if (seconds) {
                const time_t date = curl_getdate(start, nullptr);
                if (date >= 0) call.retry_after = std::max(0.0, std::difftime(date, std::time(nullptr)));
            }
        }
    }
    return length;
}

size_t on_header(char* bytes, size_t size, size_t count, void* user) noexcept {
    try { return read_header(bytes, size, count, user); }
    catch (...) { static_cast<Call*>(user)->bad_stream = true; return 0; }
}

size_t on_data(char* bytes, size_t size, size_t count, void* user) noexcept {
    auto& call = *static_cast<Call*>(user);
    const size_t length = size * count;
    if (call.cancelled) return 0;
    try {
        if (call.status != 200) {
            if (call.error_body.size() < 65536) call.error_body.append(bytes, std::min(length, size_t(65536) - call.error_body.size()));
            return length;
        }
        for (size_t i = 0; i < length; ++i) {
            if (bytes[i] != '\n') { call.line.push_back(bytes[i]); continue; }
            if (!call.line.empty() && call.line.back() == '\r') call.line.pop_back();
            if (call.line.empty()) {
                if (!call.data.empty() && call.data != "[DONE]") {
                    Json event = Json::parse(call.data, nullptr, false);
                    if (event.is_discarded()) { call.bad_stream = true; return 0; }
                    call.stream->event(event, [&](ModelPiece piece, ModelUsage usage) { call.emit(std::move(piece), usage); });
                }
                call.data.clear();
            } else if (call.line.starts_with("data:")) {
                if (!call.data.empty()) call.data.push_back('\n');
                size_t start = 5;
                if (start < call.line.size() && call.line[start] == ' ') ++start;
                call.data.append(call.line, start, std::string::npos);
            }
            call.line.clear();
        }
    } catch (...) {
        call.bad_stream = true;
        return 0;
    }
    return length;
}

class Network {
public:
    static Network& instance() { static Network network; return network; }
    uint64_t poll_returns() const { return poll_returns_.load(std::memory_order_relaxed); }
    void add(std::shared_ptr<Call> call) {
        {
            std::lock_guard lock(mutex_);
            incoming_.push_back(std::move(call));
        }
        curl_multi_wakeup(multi_);
    }
    void cancel(const std::shared_ptr<Call>& call) {
        call->cancelled = true;
        {
            std::lock_guard lock(mutex_);
            cancelled_.push_back(call);
        }
        curl_multi_wakeup(multi_);
        std::unique_lock lock(call->done_mutex);
        call->done_cv.wait(lock, [&] { return call->done; });
    }
private:
    Network() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        multi_ = curl_multi_init();
        worker_ = std::thread([this] { run(); });
    }
    ~Network() {
        stopping_ = true;
        curl_multi_wakeup(multi_);
        worker_.join();
        curl_multi_cleanup(multi_);
        curl_global_cleanup();
    }
    void cleanup(const std::shared_ptr<Call>& call) {
        if (call->easy) {
            curl_multi_remove_handle(multi_, call->easy);
            active_.erase(call->easy);
            curl_easy_cleanup(call->easy);
            call->easy = nullptr;
        }
        if (call->headers) { curl_slist_free_all(call->headers); call->headers = nullptr; }
    }
    void begin(const std::shared_ptr<Call>& call) {
        if (call->cancelled) { call->finish(); return; }
        std::string key = call->route->key;
        if (key.empty()) {
            call->error(call->route->error.empty() ? "The model key is missing; configure it at node startup." : call->route->error);
            call->finish();
            return;
        }
        try {
            call->stream = call->factory();
            call->body = call->stream->request(*call->request, *call->settings).dump();
        } catch (...) {
            call->error("The model request could not be prepared.");
            call->finish();
            return;
        }
        call->status = 0;
        call->line.clear();
        call->data.clear();
        call->error_body.clear();
        call->bad_stream = false;
        call->retry_after = -1;
        ++call->tries;
        call->easy = curl_easy_init();
        if (!call->easy) { call->error("The model connection could not be started."); call->finish(); return; }
        std::string base = call->route->base_url;
        if (base.empty()) base = call->settings->provider == "claude" ? "https://api.anthropic.com" : "https://api.openai.com";
        CURLU* parsed = curl_url();
        char *scheme = nullptr, *host = nullptr, *user = nullptr;
        const bool parsed_ok = parsed && curl_url_set(parsed, CURLUPART_URL, base.c_str(), 0) == CURLUE_OK &&
            curl_url_get(parsed, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK && curl_url_get(parsed, CURLUPART_HOST, &host, 0) == CURLUE_OK;
        const bool has_user = parsed && curl_url_get(parsed, CURLUPART_USER, &user, 0) == CURLUE_OK;
        const bool local = parsed_ok && (std::string_view(host) == "127.0.0.1" || std::string_view(host) == "[::1]" || std::string_view(host) == "::1");
        const bool loopback = local && std::string_view(scheme) == "http";
        const bool secure = parsed_ok && std::string_view(scheme) == "https";
        curl_free(scheme);
        curl_free(host);
        curl_free(user);
        if (parsed) curl_url_cleanup(parsed);
        if (has_user || (!secure && !loopback)) {
            curl_easy_cleanup(call->easy);
            call->easy = nullptr;
            call->error("The model address must use HTTPS, except on loopback.");
            call->finish();
            return;
        }
        while (!base.empty() && base.back() == '/') base.pop_back();
        base += call->settings->provider == "claude" ? "/v1/messages" : "/v1/responses";
        call->headers = curl_slist_append(call->headers, "content-type: application/json");
        if (call->settings->provider == "claude") {
            call->headers = curl_slist_append(call->headers, "anthropic-version: 2026-10-21");
            call->headers = curl_slist_append(call->headers, ("x-api-key: " + key).c_str());
        } else call->headers = curl_slist_append(call->headers, ("authorization: Bearer " + key).c_str());
        std::fill(key.begin(), key.end(), '\0');
        curl_easy_setopt(call->easy, CURLOPT_URL, base.c_str());
        curl_easy_setopt(call->easy, CURLOPT_HTTPHEADER, call->headers);
        curl_easy_setopt(call->easy, CURLOPT_POSTFIELDS, call->body.c_str());
        curl_easy_setopt(call->easy, CURLOPT_POSTFIELDSIZE_LARGE, curl_off_t(call->body.size()));
        curl_easy_setopt(call->easy, CURLOPT_WRITEFUNCTION, on_data);
        curl_easy_setopt(call->easy, CURLOPT_WRITEDATA, call.get());
        curl_easy_setopt(call->easy, CURLOPT_HEADERFUNCTION, on_header);
        curl_easy_setopt(call->easy, CURLOPT_HEADERDATA, call.get());
        curl_easy_setopt(call->easy, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(call->easy, CURLOPT_SSL_VERIFYHOST, 2L);
        if (secure) {
            const std::string bundle = ca_file();
            if (!bundle.empty()) curl_easy_setopt(call->easy, CURLOPT_CAINFO, bundle.c_str());
        }
        if (local) curl_easy_setopt(call->easy, CURLOPT_NOPROXY, "*");
        curl_easy_setopt(call->easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(call->easy, CURLOPT_PROTOCOLS_STR, "http,https");
        active_[call->easy] = call;
        if (curl_multi_add_handle(multi_, call->easy) != CURLM_OK) {
            cleanup(call);
            call->error("The model connection could not be started.");
            call->finish();
        }
    }
    void complete(const std::shared_ptr<Call>& call, CURLcode code) {
        const bool again = !call->cancelled && !call->delivered && call->status == 429 && !quota(*call) && call->tries == 1 && call->retry_after >= 0;
        cleanup(call);
        if (call->cancelled) { call->finish(); return; }
        if (again) {
            call->retry_at = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(call->retry_after));
            waiting_.push_back(call);
            return;
        }
        if (code != CURLE_OK || call->bad_stream || call->status != 200 || !call->stream->ended()) call->error(error_text(*call, code));
        call->finish();
    }
    void fail(const std::shared_ptr<Call>& call) noexcept {
        try { cleanup(call); } catch (...) {}
        try { call->error("The model connection encountered an unexpected error."); } catch (...) {}
        try { call->finish(); } catch (...) {}
    }
    void run() noexcept {
        while (!stopping_) {
            std::deque<std::shared_ptr<Call>> incoming, cancelled;
            try {
                {
                    std::lock_guard lock(mutex_);
                    incoming.swap(incoming_);
                    cancelled.swap(cancelled_);
                }
                while (!cancelled.empty()) {
                    auto call = cancelled.front();
                    cancelled.pop_front();
                    try { cleanup(call); std::erase(waiting_, call); call->finish(); }
                    catch (...) { fail(call); }
                }
                while (!incoming.empty()) {
                    auto call = incoming.front();
                    incoming.pop_front();
                    try {
                        bool done = false;
                        { std::lock_guard lock(call->done_mutex); done = call->done; }
                        if (!done) begin(call);
                    } catch (...) { fail(call); }
                }
                const auto now = Clock::now();
                for (auto it = waiting_.begin(); it != waiting_.end();) {
                    if ((*it)->retry_at > now) { ++it; continue; }
                    auto call = *it;
                    it = waiting_.erase(it);
                    try { begin(call); } catch (...) { fail(call); }
                }
                int running = 0;
                curl_multi_perform(multi_, &running);
                int remaining = 0;
                while (CURLMsg* message = curl_multi_info_read(multi_, &remaining)) {
                    if (message->msg != CURLMSG_DONE) continue;
                    auto found = active_.find(message->easy_handle);
                    if (found != active_.end()) {
                        auto call = found->second;
                        try { complete(call, message->data.result); } catch (...) { fail(call); }
                    }
                }
                int timeout = std::numeric_limits<int>::max();
                const auto before_wait = Clock::now();
                for (const auto& call : waiting_) {
                    const auto delay = std::chrono::ceil<std::chrono::milliseconds>(call->retry_at - before_wait).count();
                    timeout = std::min(timeout, int(std::clamp<int64_t>(delay, 0, std::numeric_limits<int>::max())));
                }
                curl_multi_poll(multi_, nullptr, 0, timeout, nullptr);
                poll_returns_.fetch_add(1, std::memory_order_relaxed);
            } catch (...) {
                for (const auto& call : incoming) fail(call);
                for (const auto& call : cancelled) fail(call);
                while (!active_.empty()) { auto call = active_.begin()->second; fail(call); }
                for (const auto& call : waiting_) fail(call);
                waiting_.clear();
            }
        }
        while (!active_.empty()) { auto call = active_.begin()->second; call->cancelled = true; fail(call); }
        for (const auto& call : waiting_) { call->cancelled = true; fail(call); }
    }
    CURLM* multi_ = nullptr;
    std::thread worker_;
    std::atomic<bool> stopping_{false};
    std::atomic<uint64_t> poll_returns_{0};
    std::mutex mutex_;
    std::deque<std::shared_ptr<Call>> incoming_, cancelled_;
    std::unordered_map<CURL*, std::shared_ptr<Call>> active_;
    std::vector<std::shared_ptr<Call>> waiting_;
};

class StreamingModel final : public Model {
public:
    StreamingModel(ModelSettings settings, ModelRoute route, StreamFactory factory)
        : settings_(std::make_shared<const ModelSettings>(std::move(settings))), route_(std::make_shared<const ModelRoute>(std::move(route))),
          factory_(std::move(factory)), shared_(std::make_shared<Shared>()) {
        const auto form = nlohmann::json::parse(settings_->form_json, nullptr, false);
        if (form.is_object() && form.contains("properties") && form["properties"].is_object())
            speak_form_ = form["properties"].contains("say");
    }
    ~StreamingModel() override {
        std::vector<uint64_t> calls;
        { std::lock_guard lock(shared_->mutex); for (const auto& [id, call] : shared_->calls) { (void)call; calls.push_back(id); } }
        for (uint64_t id : calls) cancel(id);
    }
    uint64_t start(std::shared_ptr<const ModelRequest> request) override {
        if (!request) return 0;
        auto call = std::make_shared<Call>();
        call->owner = shared_;
        call->request = std::move(request);
        call->settings = settings_;
        call->route = route_;
        call->factory = factory_;
        call->speak_form = speak_form_;
        {
            std::lock_guard lock(shared_->mutex);
            call->id = ++shared_->next;
            shared_->calls.emplace(call->id, call);
        }
        Network::instance().add(call);
        return call->id;
    }
    void cancel(uint64_t id) override {
        std::shared_ptr<Call> call;
        {
            std::lock_guard lock(shared_->mutex);
            auto found = shared_->calls.find(id);
            if (found != shared_->calls.end()) { call = found->second; call->cancelled = true; }
            std::erase_if(shared_->events, [&](const ModelEvent& event) { return event.call == id; });
        }
        if (call) Network::instance().cancel(call);
    }
    std::vector<ModelEvent> poll() override {
        std::lock_guard lock(shared_->mutex);
        std::vector<ModelEvent> result;
        result.swap(shared_->events);
        return result;
    }
    bool active() const override { std::lock_guard lock(shared_->mutex); return !shared_->calls.empty() || !shared_->events.empty(); }
private:
    std::shared_ptr<const ModelSettings> settings_;
    std::shared_ptr<const ModelRoute> route_;
    StreamFactory factory_;
    std::shared_ptr<Shared> shared_;
    bool speak_form_ = false;
};

} // namespace

uint64_t network_poll_returns() { return Network::instance().poll_returns(); }

std::unique_ptr<Model> streaming_model(ModelSettings settings, ModelRoute route, StreamFactory factory) {
    return std::make_unique<StreamingModel>(std::move(settings), std::move(route), std::move(factory));
}

} // namespace dv::agents
