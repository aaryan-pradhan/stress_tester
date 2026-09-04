# Distributed OS Fuzzer / Stress Tester

An automated stress-testing pipeline for competitive-programming C++ submissions. You paste a problem statement and your solution; the system uses Gemini to generate a brute-force reference solution and a randomized test-case generator, then runs your code against the brute force across 100 test cases in an isolated C sandbox, comparing outputs, timing, and crashes.

## Architecture

```
Browser (public/stress.html)
   │  POST /stress-test
   ▼
Express API (stress_api.js) ──► PostgreSQL (job ticket + status)
   │  enqueue job
   ▼
BullMQ / Redis queue ("StressTests")
   │
   ▼
Node Worker (stress_worker.js)
   │  1. Ask Gemini for [[BRUTE]] + [[GEN]] C++ code
   │  2. Write user/brute/gen .cpp into temp_ticket_<id>/
   │  3. Hand off over TCP (stress_api.js -> fuzzer.js)
   ▼
C TCP Fuzzer Engine (fuzzer.c, port 5000)
   - compiles gen.cpp, brute.cpp, user.cpp with g++
   - runs 100 rounds: generate input -> run user & brute in parallel
     (2s alarm each) -> diff outputs
   - returns ACCEPTED / WRONG ANSWER / TLE / RE / compile error
   ▼
Worker writes verdict back to PostgreSQL
   ▲
Browser polls GET /status/:id every 2s until "Completed"
```

## Components

- **`stress_api.js`** — Express server (port 4000). Serves the frontend, creates job tickets in Postgres, and enqueues them on a BullMQ queue.
- **`stress_worker.js`** — BullMQ worker. Calls Gemini to generate a brute-force solution and test generator for the given problem, then hands the three C++ files off to the C engine over TCP and stores the verdict.
- **`fuzzer.c`** — Multi-process TCP server. For each ticket it compiles all three programs and forks generator/user/brute pairs per test case, enforcing a 2s time limit per program via `alarm()`, and stops on the first mismatch, crash, or timeout.
- **`fuzzer.js`** — Thin TCP client wrapper (`runStressTest`) used by the worker to talk to `fuzzer.c`.
- **`public/stress.html`** — Single-page frontend: submit problem + code, poll for status, render the verdict.

## Requirements

- Node.js
- `g++` / `gcc` on `PATH`
- PostgreSQL (running locally, database `postgres`)
- Redis (running locally, default port `6379`)
- A Gemini API key

## Setup

```bash
npm install
```

Create a `.env` file:

```
DB_PASSWORD=your_postgres_password
GEMINI_API_KEY=your_gemini_api_key
```

Create the jobs table in Postgres:

```sql
CREATE TABLE stress_jobs (
    id SERIAL PRIMARY KEY,
    problem_statement TEXT NOT NULL,
    user_code TEXT NOT NULL,
    status TEXT NOT NULL,
    result TEXT
);
```

## Running

Start the API server (also serves the frontend at `/`):

```bash
node stress_api.js
```

Start the worker (compiles and launches `fuzzer.c` on port 5000 automatically):

```bash
node stress_worker.js
```

Then open `http://localhost:4000`, paste a problem statement and your C++ solution, and submit.

## Notes

- `fuzzer.out`, `user.out`, `brute.out`, `gen.out` and `temp_ticket_*/` sandbox directories are build artifacts and are gitignored.
- The C engine has no sandboxing beyond a 2-second `alarm()` per process — treat it as trusted-input only, not a secure code execution sandbox for untrusted users.
