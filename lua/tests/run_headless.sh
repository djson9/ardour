#!/bin/bash
# run_headless.sh TEST.lua [TREE]
# Runs one test in a built tree's headless Lua runner (gtk2_ardour/arlua), prints
# its output, and stops the runner once the test prints DONE (it hangs on exit
# otherwise). TREE defaults to the checkout this file is in. Scratch sessions and
# output go in TREE/build/lua-tests. Exit status is 0 only when the test printed
# ALL PASS.
HERE=$(cd "$(dirname "$0")" && pwd)
TEST=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
TREE=${2:-$(cd "$HERE/../.." && pwd)}
export LUA_SCRIPTS_DIR=$(cd "$HERE/../scripts" && pwd)
export LUA_TEST_TMP=$TREE/build/lua-tests
mkdir -p "$LUA_TEST_TMP"
OUT=$LUA_TEST_TMP/$(basename "$TEST" .lua).out
: > "$OUT"
( cd "$TREE" && ./gtk2_ardour/arlua "$TEST" > "$OUT" 2>&1 ) &
for i in $(seq 1 120); do
  grep -q "^DONE\|rror:\|attempt to\|bad argument\|bad self" "$OUT" && break
  [ $i -gt 16 ] && ! pgrep -f "luasession $TEST" >/dev/null && break
  sleep 0.5
done
sleep 1
pkill -f "luasession $TEST" 2>/dev/null
grep -v "^$" "$OUT" | grep -v "lws_\|Falling back to Reasonable"
grep -q "^ALL PASS" "$OUT"
