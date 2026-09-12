#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "jobtable.h"

#define JOBS       300
#define PUBLISHERS 4
#define READERS    4

static cc_jobtable_t T;
static char tickets[JOBS][CC_TICKET_LEN + 1];
static atomic_int stop_readers;

static void *waiter(void *arg) {
    long i = (long)arg;
    cc_job_t *job = cc_jt_acquire(&T, tickets[i]);
    assert(job);
    char *result = NULL;
    int got = cc_jt_wait(job, 20000, &result); /* generous: a lost wake-up would hit this timeout */
    assert(got == 1 && result && strstr(result, tickets[i]));
    free(result);
    cc_jt_release(job);
    return NULL;
}

static void *publisher(void *arg) {
    long p = (long)arg;
    for (long i = 0; i < JOBS; i++) {
        if (i % PUBLISHERS != p) continue;
        cc_job_t *job = cc_jt_acquire(&T, tickets[i]);
        cc_jt_set_state(job, ST_RUNNING);
        cc_jt_set_progress(job, 10);
        usleep((useconds_t)(rand() % 300));
        char *doc = malloc(64);
        snprintf(doc, 64, "{\"ticket\":\"%.36s\"}", tickets[i]);
        cc_jt_publish(job, (i % 2) ? ST_ACCEPTED : ST_WRONG_ANSWER, doc);
        cc_jt_release(job);
    }
    return NULL;
}

static void *reader(void *arg) {
    (void)arg;
    while (!atomic_load(&stop_readers)) {
        cc_job_t *job = cc_jt_acquire(&T, tickets[rand() % JOBS]);
        cc_job_view_t v;
        char *r = NULL;
        cc_jt_snapshot(job, &v, &r);
        assert((r != NULL) == cc_state_terminal(v.state));
        free(r);
        cc_jt_release(job);
    }
    return NULL;
}

int main(void) {
    assert(cc_jt_init(&T, 64, JOBS + 1) == 0);

    /* basics */
    cc_uuid4(tickets[0]);
    assert(cc_valid_ticket(tickets[0]));
    cc_job_t *j = cc_jt_create(&T, tickets[0], 5);
    assert(j && cc_jt_acquire(&T, tickets[0]) == j);
    cc_jt_release(j);
    char *r = NULL;
    uint64_t t0 = cc_now_us();
    assert(cc_jt_wait(j, 50, &r) == 0 && cc_now_us() - t0 >= 45000); /* times out, no busy loop */
    cc_jt_publish(j, ST_ACCEPTED, strdup("first"));
    cc_jt_publish(j, ST_WRONG_ANSWER, strdup("second")); /* ignored: verdicts are final */
    assert(cc_jt_wait(j, 0, &r) == 1 && strcmp(r, "first") == 0);
    free(r);
    assert(cc_jt_evict(&T, 0) == 0); /* still referenced */
    cc_jt_release(j);
    usleep(2000);
    assert(cc_jt_evict(&T, 0) == 1 && cc_jt_count(&T) == 0);
    assert(cc_jt_acquire(&T, tickets[0]) == NULL);

    /* table capacity */
    cc_jobtable_t small;
    cc_jt_init(&small, 8, 1);
    char a[CC_TICKET_LEN + 1], b[CC_TICKET_LEN + 1];
    cc_uuid4(a);
    cc_uuid4(b);
    cc_job_t *ja = cc_jt_create(&small, a, 1);
    assert(ja && cc_jt_create(&small, b, 1) == NULL);
    cc_jt_release(ja);
    cc_jt_destroy(&small);

    /* concurrency: one waiter thread per job, publishers racing with them, readers throughout */
    for (int i = 0; i < JOBS; i++) {
        cc_uuid4(tickets[i]);
        cc_job_t *job = cc_jt_create(&T, tickets[i], 10);
        assert(job);
        cc_jt_release(job);
    }
    pthread_t w[JOBS], p[PUBLISHERS], rd[READERS];
    for (long i = 0; i < READERS; i++) pthread_create(&rd[i], NULL, reader, NULL);
    for (long i = 0; i < JOBS; i++) pthread_create(&w[i], NULL, waiter, (void *)i);
    for (long i = 0; i < PUBLISHERS; i++) pthread_create(&p[i], NULL, publisher, (void *)i);
    for (int i = 0; i < PUBLISHERS; i++) pthread_join(p[i], NULL);
    for (int i = 0; i < JOBS; i++) pthread_join(w[i], NULL);
    atomic_store(&stop_readers, 1);
    for (int i = 0; i < READERS; i++) pthread_join(rd[i], NULL);

    usleep(2000);
    assert(cc_jt_evict(&T, 0) == JOBS && cc_jt_count(&T) == 0);
    cc_jt_destroy(&T);
    printf("test_jobtable: all passed (%d waiters, %d publishers, %d readers)\n", JOBS, PUBLISHERS, READERS);
    return 0;
}
