/* Thread-safe in-memory job state table.
 *
 * Locking:
 *   table->lock (pthread_rwlock_t) protects the bucket chains and the count. Lookups take it
 *   shared, so many threads can find tickets at once; create and evict take it exclusively.
 *   job->mu (pthread_mutex_t) protects that job's state fields. job->cv is paired with job->mu,
 *   because a condition variable can only wait on a mutex, never on an rwlock.
 *   Lock order is always table->lock before job->mu, and nothing holds job->mu while taking
 *   table->lock.
 *
 * Lifetime: a job found through the table is returned with its refcount raised. Eviction runs
 * under the exclusive lock and frees only terminal jobs whose refcount is zero, so a pointer
 * returned by cc_jt_acquire() stays valid until cc_jt_release(). */
#ifndef CC_JOBTABLE_H
#define CC_JOBTABLE_H

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "common.h"

typedef struct cc_job {
    char            ticket[CC_TICKET_LEN + 1];
    pthread_mutex_t mu;
    pthread_cond_t  cv; /* broadcast by the verdict publisher when the job becomes terminal */
    job_state_t     state;
    uint32_t        tests_done;
    uint32_t        tests_total;
    uint64_t        created_us;
    uint64_t        finished_us;
    char           *result_json; /* final verdict document, set once when terminal */
    atomic_int      refs;
    struct cc_job  *next;
} cc_job_t;

typedef struct {
    pthread_rwlock_t lock;
    cc_job_t       **buckets;
    size_t           nbuckets;
    size_t           count;
    size_t           max_jobs;
} cc_jobtable_t;

typedef struct {
    job_state_t state;
    uint32_t    tests_done;
    uint32_t    tests_total;
} cc_job_view_t;

int  cc_jt_init(cc_jobtable_t *t, size_t nbuckets, size_t max_jobs);
void cc_jt_destroy(cc_jobtable_t *t);

/* Inserts a QUEUED job. Returns it with one reference held, or NULL if the table is full. */
cc_job_t *cc_jt_create(cc_jobtable_t *t, const char *ticket, uint32_t tests_total);
/* Finds a job and takes a reference. NULL if unknown. */
cc_job_t *cc_jt_acquire(cc_jobtable_t *t, const char *ticket);
void      cc_jt_release(cc_job_t *job);

/* Non-terminal updates (no wake-up: waiters only care about the final verdict). */
void cc_jt_set_state(cc_job_t *job, job_state_t state);
void cc_jt_set_progress(cc_job_t *job, uint32_t tests_done);

/* Verdict publisher: stores the terminal state and result (taking ownership of result_json),
 * then pthread_cond_broadcast()s every thread waiting on this ticket. Later calls are ignored. */
void cc_jt_publish(cc_job_t *job, job_state_t terminal_state, char *result_json);

/* Client waiter: sleeps in pthread_cond_timedwait() until the job is terminal. Returns 1 with a
 * malloc'd copy of the result, or 0 on timeout. timeout_ms < 0 waits forever. */
int  cc_jt_wait(cc_job_t *job, long timeout_ms, char **result_copy);

/* Consistent copy of the current state. *result_copy is set (malloc'd) only when terminal. */
void cc_jt_snapshot(cc_job_t *job, cc_job_view_t *view, char **result_copy);

/* Frees terminal, unreferenced jobs that finished more than ttl_ms ago. Returns the number freed. */
size_t cc_jt_evict(cc_jobtable_t *t, uint64_t ttl_ms);
size_t cc_jt_count(cc_jobtable_t *t);

#endif
