#include <dlfcn.h>
#include <sys/stat.h>

#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "agent/api.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/text.hpp"

std::filesystem::path programs() { return std::filesystem::read_symlink("/proc/self/exe").parent_path(); }

std::string caught() {
    try {
        throw std::runtime_error("thrown in agent code");
    } catch (const std::exception& e) {
        return e.what();
    }
}

// The C++ library this process runs with, seen from its programs' folder.
std::string cxx_library() {
    Dl_info info{};
    dladdr(dlsym(RTLD_DEFAULT, "_ZSt9terminatev"), &info);
    return std::filesystem::relative(info.dli_fname, programs()).string();
}

// Whether a file the node had open when it started this process is open here too.
bool reached_by(const std::filesystem::path& file) {
    for (const auto& descriptor : std::filesystem::directory_iterator("/proc/self/fd")) {
        std::error_code closed;
        if (std::filesystem::read_symlink(descriptor.path(), closed) == file) return true;
    }
    return false;
}

dv::board_process::once([](dv::World& w) {
    const std::filesystem::path font_file = programs() / "fonts" / "InterVariable.ttf";
    std::ifstream in(font_file, std::ios::binary);
    const std::vector<char> font{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    struct stat status{};
    const bool whole = stat(font_file.c_str(), &status) == 0 && size_t(status.st_size) == font.size();

    std::vector<dv::ink::Sample> line;
    for (int i = 0; i <= 30; ++i) line.push_back({float(i) * 3, 0, 0.5f, float(i) * 4});
    const dv::Id stroke = dv::ink::create(w, line, dv::ink::Brush{});
    const dv::Id words = dv::text::create(w, "hello", dv::text::add_font(w, font.data(), font.size()));
    std::string third;
    std::thread([&] { third = std::format("{:.3f}", 1.0 / 3); }).join();

    dv::board_process::print("hello from the board process\n");
    dv::board_process::print(std::format("ink: {} samples, text: {} glyphs\n", dv::ink::samples(w, stroke).size(), dv::text::glyph_runs(w, words).glyphs.size()));
    dv::board_process::print(std::format("caught: {}\n", caught()));
    dv::board_process::print(std::format("a third from a thread: {}, font read whole: {}\n", third, whole));
    dv::board_process::print(std::format("the node's open file reached agent code: {}\n", reached_by("/programs.tar.gz")));
    dv::board_process::print(std::format("headers: GCC {}, glibc {}.{}\n", _GLIBCXX_RELEASE, __GLIBC__, __GLIBC_MINOR__));
    dv::board_process::print(std::format("C++ library: {}\n", cxx_library()));
});
