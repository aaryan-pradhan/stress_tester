#!/usr/bin/env python3
"""Runs the original fork+exec engine (fuzzer.c from commit d5ae371, before the rewrite) in the same container as
ccserver, on the same regression cases and workloads, for a like-for-like comparison.

usage: python3 bench/old_engine.py --source /tmp/old_fuzzer.c --mode regression|timing|concurrency [--json out]
"""
import argparse
import json
import os
import re
import socket
import statistics
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tests", "regression"))
from cases import CASES, GEN_AB, ORACLE_AB  # noqa: E402

WORK = "/tmp/oldengine"
NODE_CLIENT_TIMEOUT_S = 30  # fuzzer.js gave the C engine 30 s before reporting "TCP Timeout"


def verdict_class(v):
    if v == "ACCEPTED":
        return "PASS"
    if v in ("REFERENCE_ERROR", "LLM_ERROR", "INTERNAL_ERROR", "NO_RESPONSE"):
        return "REFERENCE"
    return "CANDIDATE_FAIL"


def normalize(resp):
    if not resp:
        return "NO_RESPONSE"
    if resp.startswith("ACCEPTED"):
        return "ACCEPTED"
    if resp.startswith("WRONG ANSWER"):
        return "WRONG_ANSWER"
    if resp.startswith("COMPILATION ERROR: Your"):
        return "COMPILE_ERROR"
    if resp.startswith("COMPILATION ERROR") or resp.startswith("GENERATOR ERROR"):
        return "REFERENCE_ERROR"
    if resp.startswith("TIME LIMIT") or resp.startswith("RUNTIME ERROR"):
        if "in Brute Force" in resp:
            return "REFERENCE_ERROR"
        return "TIME_LIMIT" if resp.startswith("TIME LIMIT") else "RUNTIME_ERROR"
    return "UNKNOWN"


class OldEngine:
    def __init__(self, source, tests):
        os.makedirs(WORK, exist_ok=True)
        code = open(source).read()
        if tests != 100:
            code, n = re.subn(r"i <= 100;", f"i <= {tests};", code)
            assert n == 1, "loop bound not found"
        src = os.path.join(WORK, f"fuzzer_{tests}.c")
        open(src, "w").write(code)
        self.binary = os.path.join(WORK, f"fuzzer_{tests}.out")
        subprocess.run(["gcc", "-O2", src, "-o", self.binary], check=True)
        self.log = open(os.path.join(WORK, f"server_{tests}.log"), "w")
        self.proc = subprocess.Popen([self.binary], cwd=WORK, stdin=subprocess.DEVNULL, stdout=self.log,
                                     stderr=subprocess.STDOUT)
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", 5000), timeout=0.2).close()
                break
            except OSError:
                time.sleep(0.05)
        time.sleep(0.3)

    def stop(self):
        self.proc.terminate()
        self.proc.wait()
        self.log.close()

    @staticmethod
    def ticket(tid, candidate, oracle, generator):
        d = os.path.join(WORK, f"temp_ticket_{tid}")
        os.makedirs(d, exist_ok=True)
        for name, code in (("user.cpp", candidate), ("brute.cpp", oracle), ("gen.cpp", generator)):
            open(os.path.join(d, name), "w").write(code)

    @staticmethod
    def ask(tid, timeout=1800):
        t0 = time.monotonic()
        s = socket.create_connection(("127.0.0.1", 5000))
        s.settimeout(timeout)
        s.sendall(f"{tid}\n".encode())
        chunks = []
        while True:
            d = s.recv(65536)
            if not d:
                break
            chunks.append(d)
        s.close()
        return time.monotonic() - t0, b"".join(chunks).decode(errors="replace").strip()


def mode_regression(args):
    eng = OldEngine(args.source, 100)
    rows = []
    try:
        for i, case in enumerate(CASES, start=1):
            OldEngine.ticket(i, case["candidate"], case["oracle"], case["generator"])
            secs, resp = OldEngine.ask(i)
            got = normalize(resp)
            rows.append(dict(name=case["name"], expect=case["expect"], got=got, strict=got == case["expect"],
                             same_class=verdict_class(got) == verdict_class(case["expect"]), seconds=round(secs, 3),
                             response=resp.splitlines()[0] if resp else ""))
            print(f"{case['name']:<30} expect {case['expect']:<16} got {got:<16} {secs:6.2f}s  {rows[-1]['response'][:70]}",
                  flush=True)
    finally:
        eng.stop()
    print(f"\nold engine: {sum(r['strict'] for r in rows)}/{len(rows)} exact verdicts, "
          f"{sum(r['same_class'] for r in rows)}/{len(rows)} correct pass/fail/blame class")
    return rows


def mode_timing(args):
    rows = []
    for tests, repeats in ((100, 5), (10000, 3)):
        eng = OldEngine(args.source, tests)
        try:
            for r in range(repeats):
                tid = 900000 + tests + r
                OldEngine.ticket(tid, ORACLE_AB, ORACLE_AB, GEN_AB)
                secs, resp = OldEngine.ask(tid)
                rows.append(dict(tests=tests, seconds=round(secs, 3), verdict=normalize(resp),
                                 over_node_timeout=secs > NODE_CLIENT_TIMEOUT_S))
                print(f"old engine a+b tests={tests} run={r + 1}: {secs:.2f}s {normalize(resp)}", flush=True)
        finally:
            eng.stop()
    for tests in (100, 10000):
        secs = [x["seconds"] for x in rows if x["tests"] == tests]
        print(f"old engine tests={tests}: median {statistics.median(secs):.2f}s end to end "
              f"({statistics.median(secs) / tests * 1e3:.2f} ms/test incl. compile)")
    return rows


def mode_concurrency(args):
    eng = OldEngine(args.source, 100)
    rows = []
    try:
        for n in (1, 5, 8):
            results = {}

            def run(tid):
                results[tid] = OldEngine.ask(tid)

            tids = [800000 + n * 100 + k for k in range(n)]
            for tid in tids:
                OldEngine.ticket(tid, ORACLE_AB, ORACLE_AB, GEN_AB)
            t0 = time.monotonic()
            threads = [threading.Thread(target=run, args=(tid,)) for tid in tids]
            [t.start() for t in threads]
            [t.join() for t in threads]
            wall = time.monotonic() - t0
            verdicts = [normalize(results[t][1]) for t in tids]
            rows.append(dict(concurrent=n, wall_seconds=round(wall, 3), verdicts=verdicts,
                             accepted=verdicts.count("ACCEPTED")))
            print(f"old engine {n} concurrent correct tickets: {verdicts.count('ACCEPTED')}/{n} ACCEPTED, "
                  f"wall {wall:.2f}s, verdicts {verdicts}", flush=True)
    finally:
        eng.stop()
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source", required=True)
    ap.add_argument("--mode", choices=["regression", "timing", "concurrency"], required=True)
    ap.add_argument("--json")
    args = ap.parse_args()
    rows = {"regression": mode_regression, "timing": mode_timing, "concurrency": mode_concurrency}[args.mode](args)
    if args.json:
        with open(args.json, "w") as f:
            json.dump(rows, f, indent=2)


if __name__ == "__main__":
    main()
