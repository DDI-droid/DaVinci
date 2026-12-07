set -e
V2=~/davinci/spikes/extensibility-bench/v2
mkdir -p $V2/debs $V2/prefix && cd $V2/debs
for p in clang-tools-18 libclang-18-dev libclang-cpp18 libclang-cpp18-dev llvm-18-dev libllvm18 llvm-18 libclang-common-18-dev clang-18 lld-18 liblld-18 liblua5.4-dev liblua5.4-0 lua5.4 libz3-4 libz3-dev; do
  apt-get download $p >/dev/null 2>&1 && echo "got $p" || echo "MISSING $p"
done
ls -la
for d in *.deb; do dpkg-deb -x "$d" ../prefix; done
cd ../prefix && ls usr/lib/llvm-18/lib | grep -E 'libclang-cpp|libLLVM|Interpreter' | head; ls usr/lib/llvm-18/bin | grep -E 'clang|wasm|lld' | head -20
dpkg -l | grep -E 'clang|llvm|lua|z3' | awk '{print $2, $3}' | head -30
nproc; free -g | head -2
