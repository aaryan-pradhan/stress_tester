# Concurrent Code Evaluation Server

A multi-threaded C server that stress-tests a competitive-programming C++ solution. You submit your solution (the **candidate**) plus a problem statement. An LLM writes a brute-force **oracle** and a seeded test **generator**, or you supply both. The server then runs all three programs on thousands of generated inputs and reports the first input on which your solution crashes, times out, or disagrees with the oracle.

Linux only: it uses `epoll`, POSIX message queues, `memfd_create`, `pidfd_open` and `F_SETPIPE_SZ`. Build and run it in Docker on macOS.

## Architecture

One server process (`bin/ccserver`) plus three persistent child processes per running job.

```
 client ──TCP/HTTP──► Master TCP thread ──► Ticket ID (UUIDv4) ──► Job State Table (insert QUEUED)
                          │                                             ▲  pthread_rwlock_t over the map,
                          │ hands the socket to                         │  mutex + condvar per ticket
                          ▼                                             │
                   Client Waiter thread ── pthread_cond_wait ───────────┘◄── pthread_cond_broadcast
                                                                             (Verdict Publisher)
 Master ──mq_send──► POSIX mq /ccs_ai_tasks ──► AI thread pool (32, network-bound)
    │                                               │ LLM writes oracle.cpp + gen.cpp
    └──mq_send (oracle supplied)──► POSIX mq /ccs_exec_tasks ◄──┘
                                          │
                                          ▼
                     Execution thread pool (cores / 2, CPU-bound), per job:
                       1. g++ candidate, oracle, generator (sequentially)
                       2. spawn each binary ONCE with LD_PRELOAD=libccfs.so → 3 persistent fork servers
                       3. single-threaded epoll loop over 6 non-blocking pipes (1 MiB kernel buffers):
                            seed ─► generator ─► input ─► oracle    ─► expected ┐
                                                      └─► candidate ─► output   ┴► verdict module
                       4. signal monitor + token comparator; first failure or all tests passed
                       5. publish verdict to the Job State Table → waiters wake up
```

### Why fork servers

A normal solution reads one test and exits, so it can't simply loop over 10,000 tests inside one process: globals would leak between tests, `while (cin >> x)` would never see EOF, and one crash would end the run. `libccfs.so` has a constructor that runs before `main()` and turns the process into a fork server. The binary is executed once; for each test the server forks a child that returns from the constructor into the program's own static initialisers and `main()`, with that test's input on stdin. Each test gets fresh globals, a real EOF, its own exit status and its own resource limits, without paying for an `exec` per test.

### Fork-server protocol (`include/fsproto.h`)

- request pipe (worker → server): `uint32` length, then the stdin bytes;
- response pipe (server → worker): `---READY-<nonce>---` once, then per test the child's stdout followed by `---EOF-<nonce>--- <wait_status> <timed_out> <cpu_us> <wall_us> <maxrss_kb> <bad_alloc>`.

The nonce is 16 random hex digits per job, so program output can't forge the delimiter. Child stdin and stdout are `memfd`s: the child never blocks on a full pipe, and `RLIMIT_FSIZE` enforces the output limit.

### Verdicts

| Verdict | Rule |
|---|---|
| `ACCEPTED` | every test's candidate output matched the oracle token by token |
| `WRONG_ANSWER` | first differing token (whitespace ignored; optional float tolerance, integers always exact) |
| `RUNTIME_ERROR` | killed by a signal (SIGSEGV, SIGABRT, ...) or non-zero exit code |
| `TIME_LIMIT` | CPU time over the limit (`ITIMER_PROF` at limit + 50 ms), or wall-clock backstop at 2 × limit + 200 ms |
| `MEMORY_LIMIT` | `std::bad_alloc` under `RLIMIT_AS` |
| `OUTPUT_LIMIT` | `SIGXFSZ` from `RLIMIT_FSIZE` on the stdout memfd |
| `COMPILE_ERROR` | candidate failed to compile (compiler output returned) |
| `REFERENCE_ERROR` | oracle or generator failed, so the candidate can't be judged (a candidate crash still counts as its own verdict) |
| `LLM_ERROR`, `INTERNAL_ERROR` | reference generation or infrastructure failure |

## API

| Method and path | Behaviour |
|---|---|
| `POST /api/submit` | JSON: `candidate_code` (required), `problem_statement`, `oracle_code` + `generator_code` (optional, together), `tests` (1–100000, default 10000), `time_limit_ms` (50–10000, default 1000), `memory_limit_mb` (default 256), `float_tolerance` (default 0), `seed`, `wait` (default `true`). With `wait`, the connection stays open until the verdict; otherwise `202 {"ticket": ...}`. |
| `GET /api/tickets/<ticket>` | Current state, or the full verdict document once finished. Add `?wait=1` to block until the verdict. |
| `GET /healthz` | Jobs in memory, waiting clients, queue depths, thread counts, tests executed. |
| `GET /` | Web page (`public/index.html`). |

A generator must read one unsigned 64-bit seed from stdin and print one test. Test *k* gets seed `splitmix64(job_seed + k)`, so any failure can be reproduced from the returned `test_seed`.

## Build, run, test

```bash
docker build -t ccserver .                       # compiles and runs the unit tests
docker run --rm -p 8080:8080 --sysctl fs.mqueue.msg_max=64 -e GEMINI_API_KEY=... ccserver
# open http://localhost:8080
```

Without `GEMINI_API_KEY`, submit `oracle_code` and `generator_code` yourself, or set `CC_LLM_STUB_DIR` to a directory holding `oracle.cpp` and `gen.cpp`.

Development loop with the source mounted:

```bash
docker build --target deps -t ccdeps .
docker run --rm -v "$PWD":/src -w /src ccdeps make all test
docker run -d --name ccs --sysctl fs.mqueue.msg_max=64 -e CC_PUBLIC_DIR=/src/public \
  -v "$PWD":/src -w /src -p 8080:8080 ccdeps ./bin/ccserver
docker exec ccs python3 tests/regression/run.py     # 25 end-to-end verdict cases
docker exec ccs python3 bench/bench.py --mode throughput
```

| Environment variable | Default | Meaning |
|---|---|---|
| `CC_PORT` | 8080 | listen port |
| `CC_AI_THREADS` | 32 | network-bound AI pool size |
| `CC_EXEC_THREADS` | online CPUs / 2 | CPU-bound execution pool size (each job runs oracle and candidate at once) |
| `CC_PIPE_SIZE` | 1048576 | `F_SETPIPE_SZ` for every IPC pipe |
| `CC_OUTPUT_LIMIT_MB` | 64 | per-test output limit |
| `CC_MAX_JOBS`, `CC_JOB_TTL_S` | 100000, 3600 | job table capacity and eviction age for finished jobs |
| `CC_MAX_WAITERS` | 1024 | concurrent client waiter threads |
| `CC_GEMINI_MODEL`, `GEMINI_API_KEY` | gemini-2.5-flash | LLM settings |
| `CC_LLM_STUB_DIR`, `CC_LLM_STUB_DELAY_MS` | unset, 0 | offline LLM stand-in with simulated latency |
| `CC_KEEP_TICKETS` | 0 | keep ticket directories (sources, logs) for debugging |

## Results

All numbers come from `bench/run_all.sh`, run on 2026-09-12 in one Debian bookworm container (gcc 12.2) on a 4-vCPU, 4 GB Colima VM (Apple M3 host, arm64). Execution pool: 2 threads. The host stayed awake for every step (the script checks `pmset` and flags contaminated steps). Single runs unless noted; raw output is in `bench/results/`.

**Verdict correctness.** 25 regression cases (`tests/regression/cases.py`), each with a known correct verdict:

| Engine | Exact verdict | Correct pass / candidate-fail / reference-fail class |
|---|---|---|
| original fork+exec engine (`fuzzer.c`, same container) | 15 / 25 | 17 / 25 |
| this server | **25 / 25** | **25 / 25** |

The original engine's misses: byte-exact comparison (trailing space, missing newline, float formatting), an ignored non-zero exit code, a missed bug that fails on 1 input in 1,000 (100 tests), SIGPIPE on large inputs and outputs (65,535-byte buffers), memory and output limits reported as generic runtime errors, and a wrong last line hidden behind a SIGPIPE on the oracle.

**Throughput.** One job at a time. Median of 5 runs at 100 tests and 3 runs at 10,000 tests:

| Workload | Tests | End to end | Compile | Execution | Per test |
|---|---|---|---|---|---|
| a+b | 100 | 0.51 s | 464 ms | 39 ms | 397 µs |
| a+b | 10,000 | 4.36 s | 463 ms | 3,896 ms | 390 µs |
| sort 1,000 ints vs O(n²) oracle | 10,000 | 10.12 s | 476 ms | 9,641 ms | 964 µs |
| original engine, a+b | 100 | 0.55 s | — | — | — |
| original engine, a+b (loop bound patched to 10,000) | 10,000 | 8.97 s | — | — | — |

Fitting a line through the 100-test and 10,000-test runs gives about 0.85 ms per test for the original engine (a fork+exec of three programs per test) and 0.39 ms for fork servers (one fork per program per test).

**Concurrency.** N simultaneous 10,000-test jobs, 2 execution threads: 1 → 4.44 s, 2 → 4.66 s, 4 → 9.28 s, 8 → 18.40 s wall time. All ACCEPTED, and each job's execution time stayed at 4.1–4.2 s; extra jobs wait in the execution queue. Overall throughput: 2,250 tests/s with one job, ≈4,300 tests/s with two or more.

**Waiting without polling.** 500 clients waited on one 2,000-test job via `GET /api/tickets/<id>?wait=1`. All 500 received the verdict, within 0.10 s of each other. That took 501 HTTP requests in total; a 2-second poll over the same 8.4 s would have taken about 2,096. While waiting, the server had 536 threads and 15.6 MB resident memory.

**LLM isolation.** Simulated LLM calls (`CC_LLM_STUB_DELAY_MS=5000`; the real Gemini API was not called in these runs). A 2,000-test job with a supplied oracle took 1,239–1,246 ms server-side alone and 1,250–1,255 ms while 24 LLM calls were in flight, with 0 ms queue wait both times, because those jobs bypass the AI queue.

## Limitations

- **Not a security sandbox.** Programs run with resource limits only: no namespaces, seccomp or cgroups. Use it only with code you trust.
- **In-memory state.** Tickets are lost when the server restarts. Finished tickets are evicted after `CC_JOB_TTL_S`.
- **One thread per waiting client.** Each waiter holds a 256 KiB stack. A client that disconnects keeps its waiter asleep until the verdict.
- **Serial request reads.** The master thread reads each request itself, bounded by a 5 s receive timeout, so a silent client delays the next accept by up to 5 s, and a client that trickles bytes (resetting the per-`recv` timeout each time) can hold the master thread until the 16 KiB header or 2 MiB body limit is reached.
- **Random testing can miss bugs.** A bug triggered by a fraction *p* of inputs survives *n* tests with probability (1 − *p*)ⁿ. The result reports `distinct_inputs` so a generator that ignores its seed is visible.
- **The oracle is only as good as its author.** An LLM-written brute force can share the candidate's misunderstanding of the problem.
- **Undefined behaviour depends on the compiler.** For example, `g++ -O2` removed a null-pointer write outright, so that program exited normally instead of crashing.
