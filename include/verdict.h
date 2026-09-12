/* Signal monitor and verdict rules: turns raw wait statuses and outputs into a job state. */
#ifndef CC_VERDICT_H
#define CC_VERDICT_H

#include <stddef.h>
#include <stdint.h>

#include "common.h"
#include "fsproto.h"

typedef enum { RUN_OK, RUN_TIME_LIMIT, RUN_MEMORY_LIMIT, RUN_OUTPUT_LIMIT, RUN_SIGNAL, RUN_EXIT_CODE, RUN_SPAWN_FAILED } cc_outcome_t;

typedef struct {
    job_state_t state;
    char        message[512];
} cc_verdict_t;

const char  *cc_signal_name(int sig);
/* Classifies one program run against the per-test CPU time limit. */
cc_outcome_t cc_run_outcome(const cc_run_result_t *r, uint32_t time_limit_ms);
/* Human-readable reason, e.g. "killed by SIGSEGV (segmentation fault)". */
void         cc_describe_outcome(const cc_run_result_t *r, uint32_t time_limit_ms, char *buf, size_t n);

/* Generator run for test test_no. Returns 1 and fills *v with REFERENCE_ERROR if it failed. */
int cc_judge_generator(const cc_run_result_t *gen, uint32_t test_no, uint32_t time_limit_ms, cc_verdict_t *v);

/* One test. Rules, in order:
 *   1. candidate crashed, exited non-zero, or hit the memory/output limit -> that verdict
 *      (a crash is a bug whatever the oracle does);
 *   2. oracle failed in any way                                        -> REFERENCE_ERROR;
 *   3. candidate exceeded the time limit                               -> TIME_LIMIT;
 *   4. token comparison differs                                        -> WRONG_ANSWER;
 * Returns 1 if the test failed (v filled), 0 if it passed. */
int cc_judge_test(const cc_run_result_t *oracle, const cc_run_result_t *cand, const char *expected,
                  size_t expected_len, const char *got, size_t got_len, uint32_t test_no,
                  uint32_t time_limit_ms, double tolerance, cc_verdict_t *v);

#endif
