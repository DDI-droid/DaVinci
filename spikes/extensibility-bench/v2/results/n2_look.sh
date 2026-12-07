ls /tmp/sshcfg >/dev/null || { echo "no sshcfg"; exit 1; }
ssh -F /tmp/sshcfg -o ConnectTimeout=15 sutradhar-n2 'bash -s' <<'REMOTE'
S=~/Documents/Anshul/davinci/spikes/extensibility-bench
B=$S/llvm-project/build
uname -m; nproc; free -g | head -2; uptime
ls $S
ls $B | head -30
ls $B/bin 2>/dev/null | grep -E '^(clang|clang\+\+|clang-repl|clang-1[0-9]|llvm-config|lld|wasm-ld|ld.lld)$'
ls $B/lib 2>/dev/null | grep -E 'Interpreter|libclang-cpp|libLLVM\.so|libLLVM-' | head
ls $B/lib 2>/dev/null | grep -c '\.a$'
grep -E '^(CMAKE_BUILD_TYPE|LLVM_TARGETS_TO_BUILD|LLVM_ENABLE_PROJECTS|BUILD_SHARED_LIBS|LLVM_LINK_LLVM_DYLIB|LLVM_BUILD_LLVM_DYLIB|LLVM_ENABLE_ASSERTIONS|LLVM_ENABLE_RTTI|LLVM_USE_LINKER)' $B/CMakeCache.txt
$B/bin/clang --version 2>/dev/null | head -1
which gcc g++ lua5.4 lua git cmake 2>/dev/null
g++ --version | head -1
nvidia-smi --query-gpu=utilization.gpu,memory.used --format=csv 2>/dev/null
REMOTE
