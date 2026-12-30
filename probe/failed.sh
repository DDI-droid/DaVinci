#!/bin/bash
# failed.sh <program> [arguments]: runs a test program, names each test that failed, and fails with it.
"$@" > failed.log 2>&1; code=$?
grep -E "PASSBENCH|PASSFILES|MESSAGE: (Vulkan|Metal) device" failed.log
awk '/TEST CASE:/{name=$0} /ERROR:/{if (name != last) print "FAILED " name; last=name; print "  " $0; getline; print "  " $0; getline; print "  " $0}' failed.log
grep "test cases:" failed.log || tail -20 failed.log
exit $code
