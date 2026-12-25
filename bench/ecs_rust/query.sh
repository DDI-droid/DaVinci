#!/usr/bin/env bash
# The public query's full pass, from copies of core/include under ./build with one thing changed in Query::run at a time.
# run.sh goes first: it leaves the objects this links. Usage: ./query.sh [entities]
set -euo pipefail
cd "$(dirname "$0")"
N=${1:-1000000}
CXX=${CXX:-g++}
case $(uname -m) in
    arm64 | aarch64) NATIVE="-mcpu=native" ;;
    *) NATIVE="-march=native" ;;
esac
OBJECTS=()
for f in blake3 blake3_dispatch blake3_portable arena store world payloads; do OBJECTS+=("build/obj/$f.o"); done

# always_inline on visit, and on the lambda inside it that calls the caller's function.
VISIT='s/(auto visit = \[&\]\(Table& tb, const std::array<Column\*, N>& cols, uint32_t row\)) \{/$1 __attribute__((always_inline)) {/'
CALL='s/(\[&\]<size_t\.\.\. I>\(std::index_sequence<I\.\.\.>\)) (\{\s*if constexpr \(Tracked\))/$1 __attribute__((always_inline)) $2/'
# No component is sparse here, so these branches always go the same way.
PLACE='s/if \(!sparse_\[k\]\) \{(\s*ptr\[k\])/if (true) {$1/'
MARK='s/if \(sparse_\[k\] && pools\[k\]->elem\)/if (false)/'
MARK_TABLE='s/else if \(!sparse_\[k\] && check_sparse/else if (check_sparse/'

build() { # name, then the changes to world.hpp
    local dir=build/query/$1 name=$1 before
    shift
    rm -rf "$dir" && mkdir -p "$dir" && cp -R ../../core/include/. "$dir"
    for change in "$@"; do
        before=$(cksum < "$dir/davinci/world.hpp")
        perl -0pi -e "$change" "$dir/davinci/world.hpp"
        [ "$before" != "$(cksum < "$dir/davinci/world.hpp")" ] || { echo "nothing to change: $change" >&2; exit 1; }
    done
    $CXX -std=c++20 -O3 -g $NATIVE -DNDEBUG -pthread -DXXH_INLINE_ALL -I../ecs -I"$dir" -Ibuild/deps/xxhash -Ibuild/deps/blake3/c \
        cpp/split.cpp "${OBJECTS[@]}" -o "build/bin/query_$name"
    objdump -d -l -C --no-show-raw-insn "build/bin/query_$name" > "build/query/$name.s"
}

build as_it_is
build visit_inlined "$VISIT" "$CALL"
build no_sparse_branches "$PLACE" "$MARK" "$MARK_TABLE"
build both "$VISIT" "$CALL" "$PLACE" "$MARK" "$MARK_TABLE"
for round in 1 2 3; do
    for name in as_it_is visit_inlined no_sparse_branches both; do
        "build/bin/query_$name" --variant query --n "$N" --frames 60 | sed "s/^PART/QUERY $name/"
    done
done
echo "--- parts of Query::run the compiler left as functions of their own, as it is"
nm -C build/bin/query_as_it_is | grep "Query<.*::run<" || echo "none"
