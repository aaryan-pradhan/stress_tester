# Concurrent Code Evaluation Server

A server that stress-tests a competitive-programming solution against a trusted brute force on thousands of generated inputs, and reports the first input where they disagree, crash, or run too long.

## Language

**Submission**:
One `POST /api/submit` request carrying a candidate and either a reference or a problem statement.

**Ticket**:
The random 36-character UUIDv4 naming one submission; also its directory name and job-table key.
_Avoid_: job ID, counter

**Job**:
The server's record of one ticket: state, progress, final result.
_Avoid_: task (a different thing)

**Task**:
The fixed 80-byte message that travels through a queue: ticket, limits, seed. Never contains code.
_Avoid_: job

**Candidate**:
The user's solution under test.
_Avoid_: user code (legacy alias in the API)

**Oracle**:
The trusted brute-force solution whose output is the expected answer.
_Avoid_: brute (legacy alias in the API)

**Generator**:
A program that reads one 64-bit seed and prints one valid test input.

**Reference**:
The oracle and generator together; supplied by the user or written by the LLM.

**Test**:
One round: seed → input → one run each of oracle and candidate → one comparison.

**Seed**:
A 64-bit number that fully determines a generated input; test *k* uses `splitmix64(job_seed + k)`.

**Fork server**:
A test program started once with `libccfs.so` preloaded, which forks a fresh child for every test.
_Avoid_: "server" alone (that means `ccserver`)

**Nonce**:
16 random hex digits chosen per job, embedded in end-of-output markers so programs can't forge them.

**Verdict**:
The terminal state of a job (`ACCEPTED`, `WRONG_ANSWER`, `RUNTIME_ERROR`, `TIME_LIMIT`, `MEMORY_LIMIT`, `OUTPUT_LIMIT`, `COMPILE_ERROR`, `REFERENCE_ERROR`, `LLM_ERROR`, `INTERNAL_ERROR`).
_Avoid_: status (includes non-terminal states)

**Reference error**:
The oracle or generator failed, so nothing is known about the candidate.

**Waiter**:
A thread that holds one client's connection and sleeps until that ticket's verdict is published.
_Avoid_: worker

**Worker**:
An AI or execution thread that takes tasks from a queue and does the work.
_Avoid_: waiter

## Relationships

- A **Submission** creates exactly one **Ticket** and one **Job**
- A **Job** is carried through the queues by one **Task** (at most twice: AI queue, then execution queue)
- A **Job** runs up to *n* **Tests**; each **Test** has one **Seed**
- A **Job** ends in exactly one **Verdict**; later publishes are ignored
- Zero or more **Waiters** wait on one **Job**; one broadcast wakes them all
- Each running **Job** owns three **Fork servers** (generator, oracle, candidate)

## Example dialogue

> **Dev:** "The oracle timed out on test 12 — do we report TIME_LIMIT?"
> **Domain expert:** "No — the **Oracle** failed, so it's a **Reference error**. Only a slow **Candidate** is TIME_LIMIT, and only if the oracle succeeded."

## Flagged ambiguities

- "job" was used for both the in-memory record and the queued message — resolved: **Job** is the record, **Task** is the message.
- "server" was used for both `ccserver` and a test program's fork-server loop — resolved: **Fork server** always says so.
- API aliases `user_code` / `brute_code` / `gen_code` remain accepted for old clients; the canonical names are **Candidate**, **Oracle**, **Generator**.
