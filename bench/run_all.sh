#!/usr/bin/env bash
# Reproducible benchmark run. Builds the image, runs every benchmark in a fresh container (code baked
# into the image, not mounted), and flags any step during which the host machine slept: a sleeping
# host freezes the VM and inflates every client-side latency.
#
# usage (macOS host, keep the machine awake and preferably on power):
#   caffeinate -dims bash bench/run_all.sh
set -euo pipefail
cd "$(dirname "$0")/.."

OUT=bench/results
LOG=$OUT/run_log.txt
IMG=ccserver
mkdir -p "$OUT"
: > "$LOG"

docker build -q -t "$IMG" . > /dev/null
OLD_SRC=$(mktemp)
git show d5ae371:fuzzer.c > "$OLD_SRC" # the original fork+exec engine (last commit before the rewrite)

start() { # start <name> [docker run options...]
    local name=$1
    shift
    docker rm -f "$name" > /dev/null 2>&1 || true
    docker run -d --name "$name" --sysctl fs.mqueue.msg_max=64 "$@" -v "$PWD/$OUT":/app/bench/results "$IMG" > /dev/null
    docker exec "$name" python3 -c '
import time, urllib.request
for _ in range(100):
    try:
        urllib.request.urlopen("http://127.0.0.1:8080/healthz", timeout=1)
        break
    except Exception:
        time.sleep(0.1)'
    docker cp "$OLD_SRC" "$name":/tmp/old_fuzzer.c
}

step() { # step <container> <label> <command...>
    local c=$1 label=$2
    shift 2
    local t0
    t0=$(date '+%Y-%m-%d %H:%M:%S')
    echo "== $label | host loadavg $(sysctl -n vm.loadavg) | $t0" >> "$LOG"
    docker exec -w /app "$c" "$@" >> "$LOG" 2>&1 || echo "!! $label exited non-zero" >> "$LOG"
    local sleeps
    sleeps=$(pmset -g log | awk -v t0="$t0" 'substr($0, 1, 19) >= t0 && / Sleep  /' | wc -l | tr -d ' ')
    if [ "$sleeps" = 0 ]; then
        echo "-- $label: host stayed awake" >> "$LOG"
    else
        echo "-- $label: CONTAMINATED, host slept $sleeps time(s) during this step; rerun it" >> "$LOG"
    fi
}

start ccs
step ccs regression        python3 tests/regression/run.py --json bench/results/new_regression.json
step ccs old-regression    python3 bench/old_engine.py --source /tmp/old_fuzzer.c --mode regression --json bench/results/old_regression.json
step ccs old-concurrency   python3 bench/old_engine.py --source /tmp/old_fuzzer.c --mode concurrency --json bench/results/old_concurrency.json
step ccs new-throughput    python3 bench/bench.py --mode throughput --json bench/results/new_throughput.json
step ccs new-concurrency   python3 bench/bench.py --mode concurrency --json bench/results/new_concurrency.json
step ccs new-waiters       python3 bench/bench.py --mode waiters --json bench/results/new_waiters.json
step ccs old-timing        python3 bench/old_engine.py --source /tmp/old_fuzzer.c --mode timing --json bench/results/old_timing.json
docker logs ccs > "$OUT/server_log.txt" 2>&1

start ccs-stub -e CC_LLM_STUB_DIR=/app/bench/stub -e CC_LLM_STUB_DELAY_MS=5000
step ccs-stub new-isolation python3 bench/bench.py --mode isolation --json bench/results/new_isolation.json

docker rm -f ccs ccs-stub > /dev/null
rm -f "$OLD_SRC"
echo "done" >> "$LOG"
grep -E '^(==|--|!!)|passed|exact verdicts|concurrent|median|old engine tests=' "$LOG"
