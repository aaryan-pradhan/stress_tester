/* Process-wide context shared by the master thread, client waiters and both worker pools. */
#ifndef CC_SERVER_H
#define CC_SERVER_H

#include <mqueue.h>
#include <stdatomic.h>

#include "jobtable.h"

typedef struct {
    cc_jobtable_t jobs;
    mqd_t         q_ai;   /* AI generation task queue */
    mqd_t         q_exec; /* execution task queue */
    long          q_depth;
    char          fs_lib[4096];   /* absolute path of libccfs.so */
    long          pipe_size;      /* F_SETPIPE_SZ for the six IPC pipes of each job */
    long          output_limit_mb;
    long          compile_timeout_ms;
    int           ai_threads;
    int           exec_threads;
    atomic_int    waiters;        /* client waiter threads currently alive */
    atomic_ulong  tests_executed; /* across all jobs, for /healthz */
} cc_server_t;

/* Worker pool entry points; arg is the cc_server_t. */
void *cc_exec_worker(void *arg);
void *cc_ai_worker(void *arg);

/* Builds the terminal result document for a job that never reached the engine (e.g. LLM or
 * queue failures). Returns a malloc'd JSON string. */
char *cc_simple_result(const char *ticket, job_state_t state, const char *message);

#endif
