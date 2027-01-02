#pragma once

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace model_test {

struct Reply {
    std::string body;
    int status = 200;
    std::string extra_headers;
    bool cut = false;
    std::vector<std::string> chunks;
};

struct Captured {
    std::string line, body;
    std::chrono::steady_clock::time_point first_byte, received, replied;
};

class Server {
public:
    explicit Server(std::string body, bool cut = false) : Server(std::vector<Reply>{{std::move(body), 200, {}, cut}}) {}
    explicit Server(std::vector<Reply> replies) : replies_(std::move(replies)), requests_(replies_.size()) {
        listener_ = socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ < 0) return;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || listen(listener_, 32) != 0) return;
        socklen_t length = sizeof(address);
        if (getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0) return;
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this] { serve(); });
    }

    ~Server() {
        stopping_ = true;
        if (worker_.joinable()) worker_.join();
        if (listener_ >= 0) close(listener_);
    }

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    bool ready() const { return port_ != 0; }
    size_t received() const { return received_; }
    size_t sent() const { return sent_; }
    size_t chunks_sent() const { return chunks_sent_; }
    bool peer_closed() const { return peer_closed_; }
    void release(size_t count = size_t(-1)) { released_ = count; }
    void release_chunks(size_t count) { released_chunks_ = count; }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }
    Captured request(size_t index) const { std::lock_guard lock(mutex_); return requests_.at(index); }
    std::string request_line() const { return request(0).line; }

private:
    static bool send_bytes(int fd, const std::string& bytes, bool single) {
        for (size_t sent = 0; sent < bytes.size();) {
            const size_t length = single ? 1 : bytes.size() - sent;
#ifdef MSG_NOSIGNAL
            const auto count = send(fd, bytes.data() + sent, length, MSG_NOSIGNAL);
#else
            const auto count = send(fd, bytes.data() + sent, length, 0);
#endif
            if (count <= 0) return false;
            sent += size_t(count);
        }
        return true;
    }

    bool receive(int fd, std::string& buffer) {
        while (!stopping_) {
            pollfd wait{fd, POLLIN, 0};
            const int result = poll(&wait, 1, 50);
            if (result == 0) continue;
            if (result < 0 || !(wait.revents & POLLIN)) return false;
            char bytes[4096];
            const auto count = recv(fd, bytes, sizeof(bytes), 0);
            if (count <= 0) return false;
            buffer.append(bytes, size_t(count));
            return buffer.size() <= 16 * 1024 * 1024;
        }
        return false;
    }

    void answer(int peer, size_t index) {
#ifdef SO_NOSIGPIPE
        int enabled = 1;
        setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
        std::string bytes;
        auto first_byte = std::chrono::steady_clock::time_point{};
        while (bytes.find("\r\n\r\n") == std::string::npos) {
            if (!receive(peer, bytes)) { close(peer); return; }
            if (first_byte == std::chrono::steady_clock::time_point{}) first_byte = std::chrono::steady_clock::now();
        }
        const size_t body_start = bytes.find("\r\n\r\n") + 4;
        std::string headers = bytes.substr(0, body_start);
        std::transform(headers.begin(), headers.end(), headers.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        const size_t field = headers.find("\r\ncontent-length:");
        const size_t length = field == std::string::npos ? 0 : std::strtoull(headers.c_str() + field + 17, nullptr, 10);
        if (length > 16 * 1024 * 1024) { close(peer); return; }
        while (bytes.size() - body_start < length) if (!receive(peer, bytes)) { close(peer); return; }
        {
            std::lock_guard lock(mutex_);
            requests_[index].line = bytes.substr(0, bytes.find("\r\n"));
            requests_[index].body = bytes.substr(body_start, length);
            requests_[index].first_byte = first_byte;
            requests_[index].received = std::chrono::steady_clock::now();
        }
        ++received_;
        while (!stopping_ && released_ <= index) {
            pollfd wait{peer, POLLIN, 0};
            if (poll(&wait, 1, 0) > 0) {
                if (wait.revents & (POLLHUP | POLLERR)) peer_closed_ = true;
                if (wait.revents & POLLIN) {
                    char byte = 0;
                    if (recv(peer, &byte, 1, MSG_PEEK) <= 0) peer_closed_ = true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!stopping_) {
            const Reply& reply = replies_[index];
            size_t body_size = reply.body.size();
            for (const auto& chunk : reply.chunks) body_size += chunk.size();
            const std::string response = "HTTP/1.1 " + std::to_string(reply.status) + " fixture\r\nContent-Type: " +
                (reply.status == 200 ? "text/event-stream" : "application/json") + "\r\nConnection: close\r\n" + reply.extra_headers +
                "Content-Length: " + std::to_string(body_size + (reply.cut ? 101 : 0)) + "\r\n\r\n";
            {
                std::lock_guard lock(mutex_);
                requests_[index].replied = std::chrono::steady_clock::now();
            }
            bool connected = send_bytes(peer, response, false) && send_bytes(peer, reply.body, true);
            for (size_t i = 0; connected && i < reply.chunks.size(); ++i) {
                while (!stopping_ && released_chunks_ <= i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                if (stopping_) break;
                connected = send_bytes(peer, reply.chunks[i], true);
                ++chunks_sent_;
            }
            ++sent_;
        }
        shutdown(peer, SHUT_RDWR);
        close(peer);
    }

    void serve() {
        std::vector<std::thread> peers;
        while (!stopping_ && peers.size() < replies_.size()) {
            pollfd wait{listener_, POLLIN, 0};
            if (poll(&wait, 1, 50) <= 0 || !(wait.revents & POLLIN)) continue;
            const int peer = accept(listener_, nullptr, nullptr);
            if (peer >= 0) peers.emplace_back([this, peer, index = peers.size()] { answer(peer, index); });
        }
        for (auto& peer : peers) peer.join();
    }

    int listener_ = -1;
    unsigned port_ = 0;
    std::atomic<bool> stopping_{false}, peer_closed_{false};
    std::atomic<size_t> received_{0}, sent_{0}, released_{0}, chunks_sent_{0}, released_chunks_{0};
    std::vector<Reply> replies_;
    mutable std::mutex mutex_;
    std::vector<Captured> requests_;
    std::thread worker_;
};

} // namespace model_test
