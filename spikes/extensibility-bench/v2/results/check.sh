V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18
ls -la $L/lib | grep -E 'libclang-cpp|libLLVM'
nm -D --defined-only $L/lib/libclang-cpp.so.18* 2>/dev/null | grep -c 'Interpreter' 
nm -D --defined-only $L/lib/libclang-cpp.so.18* 2>/dev/null | c++filt | grep -E 'clang::Interpreter::(create|Undo|Parse|getSymbolAddress)' | head
ls $L/bin | grep -E 'wasm-ld|lld|llvm-config'
ls $L/lib/clang/18/include | head -3
ls $P/usr/bin; ls $P/usr/lib/x86_64-linux-gnu | head
ls $L/include/clang/Interpreter/
grep -n 'convertTo\|getCompilerInstance\|Undo\|getSymbolAddress' $L/include/clang/Interpreter/Interpreter.h $L/include/clang/Interpreter/Value.h | head -20
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
ldd $L/lib/libLLVM.so.1 | grep -i 'not found'
$L/bin/clang++ --version | head -1
which git cmake lua lua5.4
lscpu | grep -E 'Model name|^CPU\(s\)|Thread'
