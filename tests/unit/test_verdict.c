#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "verdict.h"

/* Linux wait-status encodings. */
#define EXITED(code)   ((code) << 8)
#define SIGNALED(sig)  (sig)

static cc_run_result_t run(int status) {
    cc_run_result_t r;
    memset(&r, 0, sizeof r);
    r.wait_status = status;
    r.cpu_us = 1000;
    return r;
}

static job_state_t judge(cc_run_result_t oracle, cc_run_result_t cand, const char *exp, const char *got) {
    cc_verdict_t v;
    if (!cc_judge_test(&oracle, &cand, exp, strlen(exp), got, strlen(got), 7, 1000, 0, &v)) return ST_ACCEPTED;
    return v.state;
}

int main(void) {
    cc_run_result_t ok = run(EXITED(0));

    assert(judge(ok, ok, "5\n", "5") == ST_ACCEPTED);
    assert(judge(ok, ok, "5\n", "6\n") == ST_WRONG_ANSWER);
    assert(judge(ok, run(SIGNALED(SIGSEGV)), "5", "") == ST_RUNTIME_ERROR);
    assert(judge(ok, run(SIGNALED(SIGFPE)), "5", "") == ST_RUNTIME_ERROR);
    assert(judge(ok, run(EXITED(1)), "5", "5") == ST_RUNTIME_ERROR); /* correct output, non-zero exit */
    assert(judge(ok, run(SIGNALED(SIGXFSZ)), "5", "5") == ST_OUTPUT_LIMIT);

    cc_run_result_t oom = run(SIGNALED(SIGABRT));
    oom.bad_alloc = 1;
    assert(judge(ok, oom, "5", "") == ST_MEMORY_LIMIT);
    assert(judge(ok, run(SIGNALED(SIGABRT)), "5", "") == ST_RUNTIME_ERROR);

    cc_run_result_t slow = run(EXITED(0));
    slow.cpu_us = 1500000;
    assert(judge(ok, slow, "5", "5") == ST_TIME_LIMIT);
    cc_run_result_t stalled = run(SIGNALED(SIGKILL));
    stalled.timed_out = 1;
    assert(judge(ok, stalled, "5", "") == ST_TIME_LIMIT);
    assert(judge(ok, run(SIGNALED(SIGXCPU)), "5", "") == ST_TIME_LIMIT);
    assert(judge(ok, run(SIGNALED(SIGPROF)), "5", "") == ST_TIME_LIMIT);

    /* oracle failures are never blamed on the candidate... */
    assert(judge(stalled, ok, "", "5") == ST_REFERENCE_ERROR);
    assert(judge(run(EXITED(3)), slow, "", "5") == ST_REFERENCE_ERROR);
    /* ...but a candidate crash is a bug whatever the oracle did */
    assert(judge(stalled, run(SIGNALED(SIGSEGV)), "", "") == ST_RUNTIME_ERROR);

    cc_verdict_t v;
    cc_run_result_t gen_crash = run(SIGNALED(SIGSEGV));
    assert(cc_judge_generator(&gen_crash, 3, 1000, &v) == 1 && v.state == ST_REFERENCE_ERROR);
    assert(cc_judge_generator(&ok, 3, 1000, &v) == 0);

    cc_run_result_t o = ok, c = ok;
    cc_judge_test(&o, &c, "1 2 3", 5, "1 9 3", 5, 42, 1000, 0, &v);
    assert(strstr(v.message, "test 42") && strstr(v.message, "token 2"));

    puts("test_verdict: all passed");
    return 0;
}
