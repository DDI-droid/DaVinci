#pragma once
#include <optional>
#include <string>

namespace dv {

// A file of the main node's own, held while it is read or changed, so what counts is always what the file had last, whichever program wrote it.
class KeptFile {
public:
    explicit KeptFile(std::string path);
    ~KeptFile();
    KeptFile(const KeptFile&) = delete;
    KeptFile& operator=(const KeptFile&) = delete;

    // Empty before it is first written; nothing if it can't be read whole, with errno saying why.
    std::optional<std::string> read() const;
    // The new text is whole on disk before it takes the old one's name, and counts once that name is on disk too.
    bool write(const std::string& text) const;

private:
    std::string path_;
    int folder_ = -1;
};

} // namespace dv
