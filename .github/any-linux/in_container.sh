#!/bin/sh
# The README's commands in a container that has the unpacked archive and nothing else of ours.
set -eu
. /etc/os-release
echo "system: $PRETTY_NAME, $(ldd --version 2>&1 | head -n 1), $(g++ --version 2>/dev/null | head -n 1 | grep . || echo 'no g++')"
cd /root
programs=./$(echo davinci-node-linux-*)

"$programs/davinci-node" --board board --all-interfaces --no-port-mapping 9< /any-linux/hello.txt > node.log 2>&1 &
node=$!
tries=0
until grep -qs davinci://join node.log && "$programs/davinci-clang" --board board --status 2>/dev/null | grep -q attached; do
    tries=$((tries + 1))
    if [ "$tries" -gt 90 ] || ! kill -0 "$node" 2>/dev/null; then
        cat node.log
        echo "the node did not start"
        exit 1
    fi
    sleep 1
done
grep -m 1 davinci://join node.log

for snippet in hello look; do
    "$programs/davinci-clang" --board board "/any-linux/$snippet.cpp" >> hello.out 2>&1 || { cat hello.out node.log; exit 1; }
done
cat hello.out
[ "$(cat hello.out)" = "$(cat /any-linux/hello.txt)" ] || { echo "that is not what hello.txt expects"; exit 1; }
"$programs/davinci-clang" --board board /any-linux/ipad.cpp > ipad.out 2>&1 || true
cat ipad.out
grep -q "this is no iPad" ipad.out || { echo "code for an iPad did not compile"; exit 1; }
