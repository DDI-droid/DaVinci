#pragma once
#include <stdlib.h>
#include <unistd.h>

#include <filesystem>
#include <string>

// A fresh directory for one test, removed with everything in it afterwards.
struct ScratchDir {
    std::string path;
    ScratchDir() {
        char tmpl[] = "/tmp/dvtest-XXXXXX";
        path = mkdtemp(tmpl);
    }
    ~ScratchDir() { std::filesystem::remove_all(path); }
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;
};
