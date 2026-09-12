#define _GNU_SOURCE
#include "jobtable.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static size_t bucket_of(const cc_jobtable_t *t, const char *ticket) {
    uint64_t h = 1469598103934665603ULL; /* FNV-1a */
    for (const char *p = ticket; *p; p++) {
        h ^= (unsigned char)*p;
        h *= 1099511628211ULL;
    }
    return (size_t)(h & (t->nbuckets - 1));
}

int cc_jt_init(cc_jobtable_t *t, size_t nbuckets, size_t max_jobs) {
    size_t n = 1;
    while (n < nbuckets) n <<= 1; /* power of two so the hash can be masked */
    t->buckets = calloc(n, sizeof *t->buckets);
    if (!t->buckets) return -1;
    t->nbuckets = n;
    t->count = 0;
    t->max_jobs = max_jobs;
    return pthread_rwlock_init(&t->lock, NULL);
}

static void free_job(cc_job_t *j) {
    pthread_cond_destroy(&j->cv);
    pthread_mutex_destroy(&j->mu);
    free(j->result_json);
    free(j);
}

void cc_jt_destroy(cc_jobtable_t *t) {
    for (size_t i = 0; i < t->nbuckets; i++) {
        cc_job_t *j = t->buckets[i];
        while (j) {
            cc_job_t *next = j->next;
            free_job(j);
            j = next;
        }
    }
    free(t->buckets);
    pthread_rwlock_destroy(&t->lock);
}

cc_job_t *cc_jt_create(cc_jobtable_t *t, const char *ticket, uint32_t tests_total) {
    cc_job_t *j = calloc(1, sizeof *j);
    if (!j) return NULL;
    memcpy(j->ticket, ticket, CC_TICKET_LEN);
    j->ticket[CC_TICKET_LEN] = '\0';
    pthread_mutex_init(&j->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC); /* timed waits immune to wall-clock jumps */
    pthread_cond_init(&j->cv, &ca);
    pthread_condattr_destroy(&ca);
    j->state = ST_QUEUED;
    j->tests_total = tests_total;
    j->created_us = cc_now_us();
    atomic_init(&j->refs, 1);

    pthread_rwlock_wrlock(&t->lock);
    if (t->count >= t->max_jobs) {
        pthread_rwlock_unlock(&t->lock);
        free_job(j);
        return NULL;
    }
    size_t b = bucket_of(t, j->ticket);
    j->next = t->buckets[b];
    t->buckets[b] = j;
    t->count++;
    pthread_rwlock_unlock(&t->lock);
    return j;
}

cc_job_t *cc_jt_acquire(cc_jobtable_t *t, const char *ticket) {
    pthread_rwlock_rdlock(&t->lock);
    cc_job_t *j = t->buckets[bucket_of(t, ticket)];
    while (j && strcmp(j->ticket, ticket) != 0) j = j->next;
    if (j) atomic_fetch_add(&j->refs, 1);
    pthread_rwlock_unlock(&t->lock);
    return j;
}

void cc_jt_release(cc_job_t *job) {
    if (job) atomic_fetch_sub(&job->refs, 1);
}

void cc_jt_set_state(cc_job_t *job, job_state_t state) {
    pthread_mutex_lock(&job->mu);
    if (!cc_state_terminal(job->state)) job->state = state;
    pthread_mutex_unlock(&job->mu);
}

void cc_jt_set_progress(cc_job_t *job, uint32_t tests_done) {
    pthread_mutex_lock(&job->mu);
    job->tests_done = tests_done;
    pthread_mutex_unlock(&job->mu);
}

void cc_jt_publish(cc_job_t *job, job_state_t terminal_state, char *result_json) {
    pthread_mutex_lock(&job->mu);
    if (cc_state_terminal(job->state)) {
        pthread_mutex_unlock(&job->mu);
        free(result_json);
        return;
    }
    job->state = terminal_state;
    job->result_json = result_json;
    job->finished_us = cc_now_us();
    pthread_cond_broadcast(&job->cv);
    pthread_mutex_unlock(&job->mu);
}

int cc_jt_wait(cc_job_t *job, long timeout_ms, char **result_copy) {
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    if (timeout_ms >= 0) {
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }
    pthread_mutex_lock(&job->mu);
    /* The predicate is re-checked after every wake-up: spurious wake-ups are allowed, and the
     * check happens under job->mu, so a publish can't slip in between the check and the wait. */
    while (!cc_state_terminal(job->state)) {
        int rc = timeout_ms < 0 ? pthread_cond_wait(&job->cv, &job->mu)
                                : pthread_cond_timedwait(&job->cv, &job->mu, &deadline);
        if (rc == ETIMEDOUT && !cc_state_terminal(job->state)) {
            pthread_mutex_unlock(&job->mu);
            return 0;
        }
    }
    *result_copy = job->result_json ? strdup(job->result_json) : NULL;
    pthread_mutex_unlock(&job->mu);
    return 1;
}

void cc_jt_snapshot(cc_job_t *job, cc_job_view_t *view, char **result_copy) {
    pthread_mutex_lock(&job->mu);
    view->state = job->state;
    view->tests_done = job->tests_done;
    view->tests_total = job->tests_total;
    *result_copy = (cc_state_terminal(job->state) && job->result_json) ? strdup(job->result_json) : NULL;
    pthread_mutex_unlock(&job->mu);
}

size_t cc_jt_evict(cc_jobtable_t *t, uint64_t ttl_ms) {
    size_t freed = 0;
    uint64_t now = cc_now_us();
    pthread_rwlock_wrlock(&t->lock);
    for (size_t i = 0; i < t->nbuckets; i++) {
        cc_job_t **link = &t->buckets[i];
        while (*link) {
            cc_job_t *j = *link;
            /* No new reference can appear while we hold the write lock, so refs == 0 is stable. */
            pthread_mutex_lock(&j->mu);
            int expired = cc_state_terminal(j->state) && now - j->finished_us > ttl_ms * 1000ULL;
            pthread_mutex_unlock(&j->mu);
            if (expired && atomic_load(&j->refs) == 0) {
                *link = j->next;
                free_job(j);
                t->count--;
                freed++;
            } else {
                link = &j->next;
            }
        }
    }
    pthread_rwlock_unlock(&t->lock);
    return freed;
}

size_t cc_jt_count(cc_jobtable_t *t) {
    pthread_rwlock_rdlock(&t->lock);
    size_t n = t->count;
    pthread_rwlock_unlock(&t->lock);
    return n;
}
