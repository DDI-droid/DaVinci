#include "agent/file_worker.hpp"

#include "agent/file_enclosure.hpp"

#include <cerrno>
#include <cstdint>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

namespace dv::agents {
namespace {

constexpr size_t kMaxFile = 8 * 1024 * 1024;
using Json = nlohmann::json;

struct File {
    int fd = -1;
    ~File() { if (fd >= 0) close(fd); }
};

bool content_of(int fd, std::string& content) {
    char buffer[8192];
    for (;;) {
        const ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (!n) return true;
        if (content.size() + size_t(n) > kMaxFile) return false;
        content.append(buffer, size_t(n));
    }
}

bool put_content(int fd, const std::string& content) {
    if (ftruncate(fd, 0) != 0 || lseek(fd, 0, SEEK_SET) < 0) return false;
    size_t done = 0;
    while (done < content.size()) {
        const ssize_t n = write(fd, content.data() + done, content.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += size_t(n);
    }
    return true;
}

bool was_read(const Json& grants, const struct stat& info) {
    if (!grants.is_array()) return false;
    for (const auto& grant : grants) {
        if (!grant.is_object() || !grant.contains("device") || !grant.contains("inode") ||
            !grant["device"].is_number_unsigned() || !grant["inode"].is_number_unsigned()) continue;
        if (grant["device"].get<uint64_t>() == uint64_t(info.st_dev) && grant["inode"].get<uint64_t>() == uint64_t(info.st_ino)) return true;
    }
    return false;
}

std::string run(const Json& request) {
    if (!request.is_object() || !request.contains("name") || !request["name"].is_string() ||
        !request.contains("arguments") || !request["arguments"].is_object()) return "Error: invalid file request.";
    const std::string name = request["name"].get<std::string>();
    const auto& args = request["arguments"];
    if (!args.contains("file_path") || !args["file_path"].is_string()) return "Error: provide file_path.";
    const std::string path = args["file_path"].get<std::string>();
    if (path.empty() || path.find('\0') != std::string::npos) return "Error: invalid file_path.";
    if (name != "read" && name != "write" && name != "edit") return "Error: invalid file operation.";
    if (name == "write" && (!args.contains("content") || !args["content"].is_string())) return "Error: provide content.";
    if (name == "write" && args["content"].get_ref<const std::string&>().size() > kMaxFile) return "Error: file is too large.";
    if (name == "edit" && (!args.contains("old_string") || !args["old_string"].is_string() ||
                            !args.contains("new_string") || !args["new_string"].is_string())) return "Error: provide old_string and new_string.";
    File file, reference;
    bool created = false;
    const int flags = (name == "read" ? O_RDONLY : O_RDWR) | O_CLOEXEC | O_NONBLOCK;
    reference.fd = open(path.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW);
    if (reference.fd < 0 && name == "write" && errno == ENOENT) {
        file.fd = open(path.c_str(), flags | O_NOFOLLOW | O_CREAT | O_EXCL, 0600);
        created = file.fd >= 0;
    } else if (reference.fd >= 0) {
        struct stat reference_info{};
        if (fstat(reference.fd, &reference_info) != 0 || !S_ISREG(reference_info.st_mode) || reference_info.st_nlink != 1)
            return "Error: not a singly linked regular file.";
        const std::string reference_path = "/proc/self/fd/" + std::to_string(reference.fd);
        file.fd = open(reference_path.c_str(), flags);
    }
    if (file.fd < 0) return "Error: file cannot be opened in the enclosure.";
    struct stat info{};
    if (fstat(file.fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1) return "Error: not a singly linked regular file.";
    if (name != "read" && !created && !was_read(request.value("grants", Json::array()), info))
        return "Error: read this existing file before changing it.";
    if (name == "write") {
        const std::string text = args["content"].get<std::string>();
        if (text.size() > kMaxFile || !put_content(file.fd, text)) return "Error: cannot write file.";
        return "File written.";
    }
    std::string text;
    if (!content_of(file.fd, text)) return "Error: cannot read file or file is too large.";
    if (name == "edit") {
        const std::string old = args["old_string"].get<std::string>(), replacement = args["new_string"].get<std::string>();
        if (old.empty()) return "Error: old_string must not be empty.";
        const auto first = text.find(old);
        if (first == std::string::npos) return "Error: old_string was not found.";
        if (args.contains("replace_all") && !args["replace_all"].is_boolean()) return "Error: replace_all must be boolean.";
        const bool all = args.value("replace_all", false);
        if (!all && text.find(old, first + 1) != std::string::npos) return "Error: old_string is not unique.";
        size_t at = first;
        do {
            text.replace(at, old.size(), replacement);
            if (text.size() > kMaxFile) return "Error: edited file is too large.";
            at = all ? text.find(old, at + replacement.size()) : std::string::npos;
        } while (at != std::string::npos);
        if (!put_content(file.fd, text)) return "Error: cannot edit file.";
        return "File edited.";
    }
    uint64_t offset = 1, limit = 2000;
    if (args.contains("offset")) {
        if (!args["offset"].is_number_unsigned()) return "Error: offset must be positive.";
        offset = args["offset"].get<uint64_t>();
        if (!offset) return "Error: offset must be positive.";
    }
    if (args.contains("limit")) {
        if (!args["limit"].is_number_unsigned()) return "Error: limit must be nonnegative.";
        limit = args["limit"].get<uint64_t>();
    }
    std::ostringstream out;
    out << "[read-file " << uint64_t(info.st_dev) << ' ' << uint64_t(info.st_ino) << "]\n";
    std::istringstream in(text);
    std::string line;
    uint64_t number = 0, emitted = 0;
    while (std::getline(in, line)) {
        ++number;
        if (number < offset) continue;
        if (emitted++ >= limit) break;
        out << number << "\t" << line << '\n';
    }
    return out.str();
}

} // namespace

int file_worker(const char* directory) {
    if (!enclose_file_worker(directory) || chdir(directory) != 0) {
        std::cout << "Error: file enclosure unavailable.";
        return 1;
    }
    std::string input;
    char buffer[8192];
    while (std::cin) {
        std::cin.read(buffer, sizeof(buffer));
        const auto n = std::cin.gcount();
        if (input.size() + size_t(n) > kMaxFile * 2) { std::cout << "Error: file request too large."; return 1; }
        input.append(buffer, size_t(n));
    }
    try { std::cout << run(Json::parse(input)); }
    catch (const std::exception&) { std::cout << "Error: invalid file request."; return 1; }
    return 0;
}

} // namespace dv::agents
