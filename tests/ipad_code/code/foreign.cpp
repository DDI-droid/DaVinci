#include "agent/api.hpp"

__attribute__((import_module("wasi_snapshot_preview1"), import_name("fd_write"))) int fd_write(int file, const void* pieces, int n, int* written);

dv::code_process::system("foreign", [](dv::World&) {
    int written = 0;
    fd_write(1, nullptr, 0, &written);
});
