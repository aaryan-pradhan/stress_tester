#!/usr/bin/env python3
"""Submits every regression case to a running ccserver and checks the verdict.

usage: python3 tests/regression/run.py [--base http://127.0.0.1:8080] [--only NAME] [--json out.json]
"""
import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cases import CASES  # noqa: E402


def submit(base, case, timeout=900):
    body = {
        "candidate_code": case["candidate"],
        "oracle_code": case["oracle"],
        "generator_code": case["generator"],
        "tests": case.get("tests", 1000),
        "time_limit_ms": case.get("time_limit_ms", 1000),
        "memory_limit_mb": case.get("memory_limit_mb", 256),
        "float_tolerance": case.get("float_tolerance", 0),
        "seed": str(case.get("seed", 20260912)),
    }
    req = urllib.request.Request(base + "/api/submit", data=json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json"})
    t0 = time.monotonic()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            doc = json.load(r)
    except urllib.error.HTTPError as e:
        doc = json.load(e)
    return time.monotonic() - t0, doc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", default="http://127.0.0.1:8080")
    ap.add_argument("--only")
    ap.add_argument("--json")
    args = ap.parse_args()

    rows, failures = [], 0
    for case in CASES:
        if args.only and case["name"] != args.only:
            continue
        secs, doc = submit(args.base, case)
        status = doc.get("status", "HTTP_ERROR")
        stats = doc.get("stats", {})
        ok = status == case["expect"]
        if ok and "max_distinct_inputs" in case:
            ok = stats.get("distinct_inputs", 1 << 30) <= case["max_distinct_inputs"]
        failures += not ok
        rows.append(dict(name=case["name"], expect=case["expect"], got=status, ok=ok, seconds=round(secs, 3),
                         tests_run=doc.get("tests_run"), message=doc.get("message", doc.get("error")), stats=stats))
        print(f"{'PASS' if ok else 'FAIL'}  {case['name']:<30} expect {case['expect']:<16} got {status:<16} "
              f"{secs:6.2f}s  tests_run={doc.get('tests_run')}  {doc.get('message', doc.get('error', ''))}", flush=True)

    print(f"\n{len(rows) - failures}/{len(rows)} cases passed")
    if args.json:
        with open(args.json, "w") as f:
            json.dump(rows, f, indent=2)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
