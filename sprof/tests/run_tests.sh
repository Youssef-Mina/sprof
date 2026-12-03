#!/usr/bin/env bash
# Automatic tests for sprof. Run with:  make test
# Each test runs sprof on a demo program whose profile we KNOW in advance,
# then checks the report.

cd "$(dirname "$0")/.." || exit 1
OUT=tests/out
rm -rf "$OUT"
mkdir -p "$OUT"

pass=0
fail=0
ok()  { echo "  PASS  $1"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $1"; fail=$((fail + 1)); }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

# self% of a function in a report:  self_pct FILE NAME  -> e.g. 61
self_pct() { awk -v f="$2" '$NF == f && /%/ { sub("%", "", $1); print int($1); exit }' "$1"; }

echo "1. single-threaded program with a known profile"
./sprof -F 199 -f "$OUT/hot.folded" -- ./examples/hot 1500 >/dev/null 2>"$OUT/hot.txt"
heavy=$(self_pct "$OUT/hot.txt" heavy_math)
check "heavy_math is the top function"        "grep -A1 '^ *self%' $OUT/hot.txt | tail -1 | grep -q heavy_math"
check "heavy_math is about 60% (got ${heavy}%)" "[ \"${heavy:-0}\" -ge 45 ] && [ \"${heavy:-0}\" -le 75 ]"
check "light_loop is found"                   "grep -q light_loop $OUT/hot.txt"
check "full path main > work > heavy_math"    "grep -q 'main > work > heavy_math' $OUT/hot.txt"
check "program exit code is reported"         "grep -q 'exited with code 0' $OUT/hot.txt"

echo "2. folded stacks file (flame graph input)"
samples=$(awk '/^samples/ { print $3 }' "$OUT/hot.txt")
sum=$(awk '{ s += $NF } END { print s }' "$OUT/hot.folded")
check "every line is 'a;b;c COUNT'"           "! grep -qvE '^[^ ]+ [0-9]+$' $OUT/hot.folded"
check "counts add up to $samples samples"     "[ \"$sum\" = \"$samples\" ]"
check "no temp file left behind (atomic save)" "! ls $OUT | grep -q '\.tmp\.'"

echo "3. multithreaded program"
./sprof -- ./examples/threads 1500 >/dev/null 2>"$OUT/threads.txt"
fast=$(grep -E '^ +[0-9]+ +fast ' "$OUT/threads.txt" | awk '{ print $3 }')
slow=$(grep -E '^ +[0-9]+ +slow ' "$OUT/threads.txt" | awk '{ print $3 }')
check "worker_fast seen"                      "grep -q worker_fast $OUT/threads.txt"
check "worker_slow seen"                      "grep -q worker_slow $OUT/threads.txt"
check "slow thread has more samples ($slow > $fast)" "[ \"${slow:-0}\" -gt \"${fast:-0}\" ]"

echo "4. attach to a running process, cpu vs wall mode"
./examples/server >/dev/null &
SP=$!
sleep 0.5
./sprof -p "$SP" -d 1.5 2>"$OUT/attach_cpu.txt"
./sprof -p "$SP" -d 1.5 --wall 2>"$OUT/attach_wall.txt"
check "attach finds hash_bytes"               "grep -q hash_bytes $OUT/attach_cpu.txt"
# The thread state can change between reading it and stopping the thread,
# so cpu mode may catch a few samples in the sleep; it must stay small.
cpu_sleep=$(self_pct "$OUT/attach_cpu.txt" clock_nanosleep)
wall_sleep=$(self_pct "$OUT/attach_wall.txt" clock_nanosleep)
check "cpu mode: sleep is under 15% (got ${cpu_sleep:-0}%)"  "[ \"${cpu_sleep:-0}\" -lt 15 ]"
check "wall mode: sleep is over 40% (got ${wall_sleep:-0}%)" "[ \"${wall_sleep:-0}\" -gt 40 ]"
check "target still running after detach"     "kill -0 $SP"
kill "$SP" 2>/dev/null
wait "$SP" 2>/dev/null

echo "5. redirection (-O) and errors"
./sprof -O "$OUT/prog_stdout.txt" -- ./examples/hot 100 >"$OUT/redir_report.txt" 2>/dev/null
check "program output went to the file (dup2)" "grep -q 'hot: done' $OUT/prog_stdout.txt"
check "report went to stdout"                 "grep -q 'sprof report' $OUT/redir_report.txt"
./sprof -- ./does-not-exist >/dev/null 2>&1
check "missing program -> exit code 1"        "[ $? -eq 1 ]"
./sprof -p 999999 >/dev/null 2>&1
check "bad pid -> exit code 1"                "[ $? -eq 1 ]"
./sprof >/dev/null 2>&1
check "no arguments -> usage, exit code 2"    "[ $? -eq 2 ]"

echo
echo "passed: $pass   failed: $fail"
[ "$fail" -eq 0 ]
