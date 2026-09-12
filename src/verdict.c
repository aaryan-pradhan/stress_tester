#include "verdict.h"

#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>

#include "compare.h"

const char *cc_signal_name(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV (segmentation fault)";
    case SIGBUS:  return "SIGBUS (bus error)";
    case SIGFPE:  return "SIGFPE (arithmetic exception)";
    case SIGABRT: return "SIGABRT (abort, failed assert or uncaught exception)";
    case SIGILL:  return "SIGILL (illegal instruction)";
    case SIGKILL: return "SIGKILL";
    case SIGXCPU: return "SIGXCPU (CPU limit)";
    case SIGPROF: return "SIGPROF (CPU time limit)";
    case SIGXFSZ: return "SIGXFSZ (output limit)";
    case SIGPIPE: return "SIGPIPE";
    case SIGTRAP: return "SIGTRAP";
    default:      return "signal";
    }
}

cc_outcome_t cc_run_outcome(const cc_run_result_t *r, uint32_t time_limit_ms) {
    if (r->wait_status == -1) return RUN_SPAWN_FAILED;
    int st = r->wait_status;
    if (r->timed_out || r->cpu_us > (uint64_t)time_limit_ms * 1000ULL ||
        (WIFSIGNALED(st) && (WTERMSIG(st) == SIGXCPU || WTERMSIG(st) == SIGPROF)))
        return RUN_TIME_LIMIT;
    if (WIFSIGNALED(st)) {
        if (WTERMSIG(st) == SIGXFSZ) return RUN_OUTPUT_LIMIT;
        if (WTERMSIG(st) == SIGABRT && r->bad_alloc) return RUN_MEMORY_LIMIT;
        return RUN_SIGNAL;
    }
    if (WIFEXITED(st) && WEXITSTATUS(st) != 0) return RUN_EXIT_CODE;
    return RUN_OK;
}

void cc_describe_outcome(const cc_run_result_t *r, uint32_t time_limit_ms, char *buf, size_t n) {
    int st = r->wait_status;
    switch (cc_run_outcome(r, time_limit_ms)) {
    case RUN_OK:
        snprintf(buf, n, "exited normally");
        break;
    case RUN_TIME_LIMIT:
        if (r->timed_out)
            snprintf(buf, n, "killed after %llu ms wall time (CPU limit %u ms)",
                     (unsigned long long)(r->wall_us / 1000), time_limit_ms);
        else
            snprintf(buf, n, "used %llu ms CPU time (limit %u ms)", (unsigned long long)(r->cpu_us / 1000),
                     time_limit_ms);
        break;
    case RUN_MEMORY_LIMIT:
        snprintf(buf, n, "threw std::bad_alloc (address-space limit reached)");
        break;
    case RUN_OUTPUT_LIMIT:
        snprintf(buf, n, "exceeded the output limit (SIGXFSZ)");
        break;
    case RUN_SIGNAL:
        snprintf(buf, n, "killed by signal %d: %s%s", WTERMSIG(st), cc_signal_name(WTERMSIG(st)),
                 WTERMSIG(st) == SIGKILL ? ", possibly out of memory" : "");
        break;
    case RUN_EXIT_CODE:
        snprintf(buf, n, "exited with code %d", WEXITSTATUS(st));
        break;
    case RUN_SPAWN_FAILED:
        snprintf(buf, n, "could not be started (fork failed)");
        break;
    }
}

int cc_judge_generator(const cc_run_result_t *gen, uint32_t test_no, uint32_t time_limit_ms, cc_verdict_t *v) {
    if (cc_run_outcome(gen, time_limit_ms) == RUN_OK) return 0;
    char why[200];
    cc_describe_outcome(gen, time_limit_ms, why, sizeof why);
    v->state = ST_REFERENCE_ERROR;
    snprintf(v->message, sizeof v->message, "Generator %s on test %u.", why, test_no);
    return 1;
}

static void quote_token(char *buf, size_t n, const char *tok, size_t len) {
    if (!tok) {
        snprintf(buf, n, "<end of output>");
        return;
    }
    if (len > 60) len = 60;
    snprintf(buf, n, "\"%.*s\"", (int)len, tok);
}

int cc_judge_test(const cc_run_result_t *oracle, const cc_run_result_t *cand, const char *expected,
                  size_t expected_len, const char *got, size_t got_len, uint32_t test_no,
                  uint32_t time_limit_ms, double tolerance, cc_verdict_t *v) {
    char why[200];
    cc_outcome_t co = cc_run_outcome(cand, time_limit_ms);
    cc_outcome_t oo = cc_run_outcome(oracle, time_limit_ms);

    if (co == RUN_SIGNAL || co == RUN_EXIT_CODE || co == RUN_MEMORY_LIMIT || co == RUN_OUTPUT_LIMIT ||
        co == RUN_SPAWN_FAILED) {
        cc_describe_outcome(cand, time_limit_ms, why, sizeof why);
        v->state = co == RUN_MEMORY_LIMIT ? ST_MEMORY_LIMIT
                 : co == RUN_OUTPUT_LIMIT ? ST_OUTPUT_LIMIT
                 : co == RUN_SPAWN_FAILED ? ST_INTERNAL_ERROR
                                          : ST_RUNTIME_ERROR;
        snprintf(v->message, sizeof v->message, "Candidate %s on test %u.", why, test_no);
        return 1;
    }
    if (oo != RUN_OK) {
        cc_describe_outcome(oracle, time_limit_ms, why, sizeof why);
        v->state = ST_REFERENCE_ERROR;
        snprintf(v->message, sizeof v->message,
                 "Oracle (reference solution) %s on test %u, so the candidate can't be judged.", why, test_no);
        return 1;
    }
    if (co == RUN_TIME_LIMIT) {
        cc_describe_outcome(cand, time_limit_ms, why, sizeof why);
        v->state = ST_TIME_LIMIT;
        snprintf(v->message, sizeof v->message, "Candidate %s on test %u.", why, test_no);
        return 1;
    }
    cc_cmp_result_t cmp;
    if (!cc_compare_tokens(expected, expected_len, got, got_len, tolerance, &cmp)) {
        char e[80], g[80];
        quote_token(e, sizeof e, cmp.expected, cmp.expected_len);
        quote_token(g, sizeof g, cmp.got, cmp.got_len);
        v->state = ST_WRONG_ANSWER;
        snprintf(v->message, sizeof v->message, "Wrong answer on test %u: token %zu expected %s, got %s.",
                 test_no, cmp.token_index, e, g);
        return 1;
    }
    return 0;
}
