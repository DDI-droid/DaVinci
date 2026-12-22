// The old and the new read of /proc/<pid>/stat, with the process reaped between the open and the read, as a zombie, alive, and gone.
#include <csignal>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

bool old_ended(pid_t pid, const std::function<void()>& between) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    if (!stat) return true;
    between();
    std::string all((std::istreambuf_iterator<char>(stat)), {});
    size_t paren = all.rfind(')');
    return paren != std::string::npos && paren + 2 < all.size() && all[paren + 2] == 'Z';
}

bool new_ended(pid_t pid, const std::function<void()>& between) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    between();
    std::string all;
    if (!std::getline(stat, all)) return true;
    size_t paren = all.rfind(')');
    return paren != std::string::npos && paren + 2 < all.size() && all[paren + 2] == 'Z';
}

int main() {
    int wrong = 0;
    for (bool fresh : {false, true}) {
        auto ended = fresh ? new_ended : old_ended;
        auto say = [&](const char* what, pid_t pid, const std::function<void()>& between, bool want) {
            try {
                const bool got = ended(pid, between);
                std::printf("PROOF %s %s: %s\n", fresh ? "new" : "old", what, got ? "ended" : "alive");
                if (fresh && got != want) ++wrong;
            } catch (const std::exception& e) {
                std::printf("PROOF %s %s: threw \"%s\"\n", fresh ? "new" : "old", what, e.what());
                if (fresh) ++wrong;
            }
        };
        pid_t alive = fork();
        if (!alive) { pause(); _exit(0); }
        say("alive", alive, [] {}, false);
        kill(alive, SIGKILL);
        siginfo_t info;
        waitid(P_PID, id_t(alive), &info, WEXITED | WNOWAIT);
        say("zombie", alive, [] {}, true);
        say("reaped between open and read", alive, [&] { waitpid(alive, nullptr, 0); }, true);
        say("gone", alive, [] {}, true);
    }
    return wrong;
}
