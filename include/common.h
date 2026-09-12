/* Shared definitions for ccserver: one multi-threaded server process that owns two POSIX
 * message queues (AI tasks, execution tasks) and an in-memory job state table. */
#ifndef CC_COMMON_H
#define CC_COMMON_H

#include <mqueue.h>
#include <stddef.h>
#include <stdint.h>

#define CC_MQ_AI      "/ccs_ai_tasks"   /* master thread -> network-bound AI pool */
#define CC_MQ_EXEC    "/ccs_exec_tasks" /* master thread or AI pool -> CPU-bound execution pool */
#define CC_MQ_MAXMSG  64                /* needs fs.mqueue.msg_max >= 64, else falls back to 10 */
#define CC_MQ_MSGSIZE 256

#define CC_TICKET_LEN        36 /* UUID text, without the NUL */
#define CC_DEFAULT_WORK_ROOT "/tmp/ccserver"

typedef enum {
    ST_QUEUED = 0,
    ST_GENERATING,      /* waiting on the LLM for the oracle and generator */
    ST_COMPILING,
    ST_RUNNING,
    /* terminal states from here on */
    ST_ACCEPTED,
    ST_WRONG_ANSWER,
    ST_RUNTIME_ERROR,
    ST_TIME_LIMIT,
    ST_MEMORY_LIMIT,
    ST_OUTPUT_LIMIT,
    ST_COMPILE_ERROR,
    ST_REFERENCE_ERROR, /* oracle or generator failed: nothing is known about the candidate */
    ST_LLM_ERROR,
    ST_INTERNAL_ERROR,
    ST__COUNT
} job_state_t;

const char *cc_state_name(job_state_t s);
static inline int cc_state_terminal(job_state_t s) { return s >= ST_ACCEPTED && s < ST__COUNT; }

#define CC_TASK_HAS_REFERENCE 0x1u /* oracle.cpp and gen.cpp were supplied; skip the AI pool */

/* The only thing that travels through the message queues. Code lives in the ticket directory. */
typedef struct {
    char     ticket[CC_TICKET_LEN + 1];
    uint32_t flags;
    uint32_t tests;
    uint32_t time_limit_ms;
    uint32_t memory_limit_mb;
    uint64_t seed;
    uint64_t submitted_us;    /* CLOCK_MONOTONIC when the master thread accepted the job */
    double   float_tolerance; /* 0 = exact token match */
} cc_task_t;

void        cc_uuid4(char out[CC_TICKET_LEN + 1]);
int         cc_valid_ticket(const char *s);
const char *cc_work_root(void);
/* <root>/<ticket> when file is NULL, otherwise <root>/<ticket>/<file>. 0 on success. */
int         cc_ticket_path(char *buf, size_t n, const char *ticket, const char *file);
int         cc_mkdir_p(const char *path);
int         cc_rm_rf(const char *path);
/* Deletes a ticket directory once its verdict is in memory, unless CC_KEEP_TICKETS=1. */
void        cc_discard_ticket_dir(const char *ticket);
/* Opens a queue read-write, creating it if needed. *maxmsg_out receives the depth obtained. */
mqd_t       cc_mq_open(const char *name, long *maxmsg_out);

int      cc_write_file(const char *path, const char *data, size_t len);
char    *cc_read_file(const char *path, size_t *len_out, size_t max); /* NUL-terminated, malloc'd */
int      cc_file_exists(const char *path);
uint64_t cc_now_us(void);
uint64_t cc_random_u64(void);
uint64_t cc_mix64(uint64_t x); /* splitmix64 finalizer: per-test seed = cc_mix64(job_seed + k) */
long     cc_env_long(const char *name, long def);
const char *cc_env_str(const char *name, const char *def);
void     cc_log(const char *who, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#endif
