#!/usr/bin/env python3
"""Benchmarks for ccserver. Run inside the server's container against 127.0.0.1:8080.

usage: python3 bench/bench.py --mode throughput|concurrency|waiters|isolation [--json out]
  isolation needs the server started with CC_LLM_STUB_DIR=/src/bench/stub CC_LLM_STUB_DELAY_MS=5000
"""
import argparse
import json
import os
import statistics
import sys
import threading
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tests", "regression"))
from cases import GEN_AB, ORACLE_AB  # noqa: E402

BASE = "http://127.0.0.1:8080"

GEN_SORT = r'''#include <iostream>
#include <random>
int main() {
    unsigned long long s; std::cin >> s; std::mt19937_64 g(s);
    std::uniform_int_distribution<int> d(-1000000000, 1000000000);
    int n = 1000; std::cout << n << "\n";
    for (int i = 0; i < n; i++) std::cout << d(g) << (i + 1 < n ? ' ' : '\n');
}
'''
ORACLE_SORT = r'''#include <iostream>
#include <vector>
int main() {  // insertion sort: O(n^2), obviously correct
    int n; std::cin >> n; std::vector<int> a(n); for (auto &x : a) std::cin >> x;
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && a[j - 1] > a[j]; j--) std::swap(a[j - 1], a[j]);
    for (int i = 0; i < n; i++) std::cout << a[i] << (i + 1 < n ? ' ' : '\n');
}
'''
CAND_SORT = r'''#include <algorithm>
#include <cstdio>
#include <vector>
int main() {
    int n; if (scanf("%d", &n) != 1) return 0; std::vector<int> a(n); for (auto &x : a) scanf("%d", &x);
    std::sort(a.begin(), a.end());
    for (int i = 0; i < n; i++) printf("%d%c", a[i], i + 1 < n ? ' ' : '\n');
}
'''
CAND_SLOW_AB = r'''#include <iostream>
#include <thread>
#include <chrono>
int main() { long long a, b; std::cin >> a >> b; std::this_thread::sleep_for(std::chrono::milliseconds(2)); std::cout << a + b << "\n"; }
'''


def post(path, body, timeout=1800):
    req = urllib.request.Request(BASE + path, data=json.dumps(body).encode(), headers={"Content-Type": "application/json"})
    t0 = time.monotonic()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            doc = json.load(r)
    except urllib.error.HTTPError as e:
        doc = json.load(e)
    return time.monotonic() - t0, doc


def get(path, timeout=1800):
    t0 = time.monotonic()
    with urllib.request.urlopen(BASE + path, timeout=timeout) as r:
        return time.monotonic() - t0, json.load(r)


def job(candidate, oracle, generator, tests, **extra):
    body = dict(candidate_code=candidate, oracle_code=oracle, generator_code=generator, tests=tests, seed="42")
    body.update(extra)
    return body


def server_pid():
    for pid in os.listdir("/proc"):
        if pid.isdigit():
            try:
                if open(f"/proc/{pid}/comm").read().strip() == "ccserver":
                    return int(pid)
            except OSError:
                pass
    return None


def proc_status(pid):
    out = {}
    for line in open(f"/proc/{pid}/status"):
        k, _, v = line.partition(":")
        if k in ("Threads", "VmRSS"):
            out[k] = v.strip()
    fields = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    out["cpu_ticks"] = int(fields[11]) + int(fields[12])  # utime + stime of the whole server process
    return out


def mode_throughput(_):
    rows = []
    workloads = [("a+b", ORACLE_AB, ORACLE_AB, GEN_AB), ("sort-1000", CAND_SORT, ORACLE_SORT, GEN_SORT)]
    for name, cand, oracle, gen in workloads:
        for tests, repeats in ((100, 5), (10000, 3)):
            runs = []
            for _ in range(repeats):
                secs, doc = post("/api/submit", job(cand, oracle, gen, tests))
                assert doc["status"] == "ACCEPTED", doc
                st = doc["stats"]
                runs.append(dict(seconds=secs, compile_ms=st["compile_ms"], exec_ms=st["exec_ms"],
                                 mean_test_wall_us=st["mean_test_wall_us"], tests_per_sec=st["tests_per_sec"],
                                 mean_candidate_cpu_us=st["mean_candidate_cpu_us"]))
            med = {k: statistics.median(r[k] for r in runs) for k in runs[0]}
            rows.append(dict(workload=name, tests=tests, repeats=repeats, median=med, runs=runs))
            print(f"{name:<10} tests={tests:<6} median end-to-end {med['seconds']:.2f}s | compile {med['compile_ms']:.0f} ms | "
                  f"exec {med['exec_ms']:.0f} ms | {med['mean_test_wall_us']:.0f} us/test | {med['tests_per_sec']:.0f} tests/s",
                  flush=True)
    return rows


def mode_concurrency(_):
    rows = []
    for n in (1, 2, 4, 8):
        results = [None] * n

        def run(k):
            results[k] = post("/api/submit", job(ORACLE_AB, ORACLE_AB, GEN_AB, 10000))

        t0 = time.monotonic()
        threads = [threading.Thread(target=run, args=(k,)) for k in range(n)]
        [t.start() for t in threads]
        [t.join() for t in threads]
        wall = time.monotonic() - t0
        verdicts = [r[1]["status"] for r in results]
        lat = sorted(r[0] for r in results)
        jobs = [dict(latency_s=round(r[0], 3), exec_ms=r[1].get("stats", {}).get("exec_ms"),
                     compile_ms=r[1].get("stats", {}).get("compile_ms")) for r in results]
        rows.append(dict(concurrent=n, wall_seconds=wall, latencies=lat, accepted=verdicts.count("ACCEPTED"),
                         total_tests=sum(r[1].get("tests_run", 0) for r in results), jobs=jobs))
        max_exec = max(j["exec_ms"] or 0 for j in jobs)
        print(f"{n} concurrent 10,000-test jobs: {verdicts.count('ACCEPTED')}/{n} ACCEPTED | wall {wall:.2f}s | "
              f"latency min {lat[0]:.2f}s max {lat[-1]:.2f}s | slowest job exec {max_exec} ms | "
              f"{rows[-1]['total_tests'] / wall:.0f} tests/s overall", flush=True)
    return rows


def mode_waiters(args):
    n = args.waiters
    _, doc = post("/api/submit", job(CAND_SLOW_AB, ORACLE_AB, GEN_AB, 2000, wait=False))
    ticket = doc["ticket"]
    pid = server_pid()
    got = [None] * n

    def wait(k):
        got[k] = get(f"/api/tickets/{ticket}?wait=1")

    t0 = time.monotonic()
    threads = [threading.Thread(target=wait, args=(k,)) for k in range(n)]
    [t.start() for t in threads]
    time.sleep(1.0)
    during = proc_status(pid) if pid else {}
    [t.join() for t in threads]
    wall = time.monotonic() - t0
    statuses = [g[1]["status"] for g in got]
    spread = max(g[0] for g in got) - min(g[0] for g in got)
    row = dict(waiters=n, job_seconds=wall, all_got_verdict=statuses.count("ACCEPTED") == n, http_requests=n + 1,
               equivalent_2s_poll_requests=int(n * wall / 2), server_threads_during_wait=during.get("Threads"),
               server_rss_during_wait=during.get("VmRSS"), delivery_spread_seconds=spread)
    print(json.dumps(row, indent=2))
    return row


def mode_isolation(_):
    ref = job(ORACLE_AB, ORACLE_AB, GEN_AB, 2000)

    def timed():
        secs, d = post("/api/submit", ref)
        st = d.get("stats", {})
        return dict(client_s=round(secs, 3), status=d.get("status"),
                    **{k: st.get(k) for k in ("queued_ms", "compile_ms", "exec_ms", "server_total_ms")})

    baseline = [timed() for _ in range(3)]
    llm_tickets = []
    t_llm = time.monotonic()
    for _ in range(24):  # each stub LLM call blocks an AI thread for CC_LLM_STUB_DELAY_MS
        _, d = post("/api/submit", dict(problem_statement="a+b", candidate_code=ORACLE_AB, tests=2000, wait=False))
        llm_tickets.append(d["ticket"])
    under_load = [timed() for _ in range(3)]
    _, h = get("/healthz")
    llm_done = [get(f"/api/tickets/{t}?wait=1")[1]["status"] for t in llm_tickets]
    row = dict(reference_job_baseline_s=baseline, reference_job_during_24_llm_calls_s=under_load,
               llm_jobs_accepted=llm_done.count("ACCEPTED"), llm_jobs_total_s=time.monotonic() - t_llm, healthz_mid_load=h)
    print(json.dumps(row, indent=2))
    return row


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["throughput", "concurrency", "waiters", "isolation"], required=True)
    ap.add_argument("--waiters", type=int, default=500)
    ap.add_argument("--json")
    args = ap.parse_args()
    rows = globals()["mode_" + args.mode](args)
    if args.json:
        with open(args.json, "w") as f:
            json.dump(rows, f, indent=2)


if __name__ == "__main__":
    main()
