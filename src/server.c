/* ccserver entry point: master TCP thread, client waiter threads, and start-up of both pools. */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "http.h"
#include "server.h"

#define WHO          "master"
#define MAX_BODY     (2u << 20)
#define WAITER_STACK (256u << 10)

static cc_server_t S;
static char       *index_html;
static size_t      index_len;
static long        max_waiters;

typedef struct {
    int       fd;
    cc_job_t *job;
    long      timeout_ms;
} waiter_arg_t;

/* Client waiter: holds the open socket and sleeps on the job's condition variable until the
 * verdict publisher broadcasts, then writes the verdict and closes the connection. */
static void *client_waiter(void *arg) {
    waiter_arg_t *w = arg;
    char *result = NULL;
    if (cc_jt_wait(w->job, w->timeout_ms, &result)) {
        cc_http_json(w->fd, 200, result ? result : "{}");
    } else {
        char body[256];
        snprintf(body, sizeof body,
                 "{\"ticket\":\"%s\",\"status\":\"WAIT_TIMEOUT\",\"message\":\"Still running. GET /api/tickets/%s?wait=1 to keep waiting.\"}",
                 w->job->ticket, w->job->ticket);
        cc_http_json(w->fd, 504, body);
    }
    free(result);
    close(w->fd);
    cc_jt_release(w->job);
    atomic_fetch_sub(&S.waiters, 1);
    free(w);
    return NULL;
}

/* On success the waiter owns fd and the job reference. */
static int start_waiter(int fd, cc_job_t *job, long timeout_ms) {
    if (atomic_fetch_add(&S.waiters, 1) >= max_waiters) {
        atomic_fetch_sub(&S.waiters, 1);
        return -1;
    }
    waiter_arg_t *w = malloc(sizeof *w);
    if (!w) {
        atomic_fetch_sub(&S.waiters, 1);
        return -1;
    }
    *w = (waiter_arg_t){.fd = fd, .job = job, .timeout_ms = timeout_ms};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, WAITER_STACK);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int rc = pthread_create(&th, &attr, client_waiter, w);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(w);
        atomic_fetch_sub(&S.waiters, 1);
        return -1;
    }
    return 0;
}

static void reply_error(int fd, int status, const char *ticket, const char *msg) {
    cJSON *o = cJSON_CreateObject();
    if (ticket) cJSON_AddStringToObject(o, "ticket", ticket);
    cJSON_AddStringToObject(o, "error", msg);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    cc_http_json(fd, status, s);
    free(s);
}

static const char *json_str(cJSON *doc, const char *key, const char *alias) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(doc, key);
    if (!v && alias) v = cJSON_GetObjectItemCaseSensitive(doc, alias);
    return (cJSON_IsString(v) && v->valuestring[0]) ? v->valuestring : NULL;
}

/* Reads an optional number in [lo, hi]. Returns -1 if present but invalid. */
static int json_num(cJSON *doc, const char *key, double def, double lo, double hi, double *out) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(doc, key);
    if (!v) {
        *out = def;
        return 0;
    }
    if (!cJSON_IsNumber(v) || v->valuedouble < lo || v->valuedouble > hi) return -1;
    *out = v->valuedouble;
    return 0;
}

static int write_source(const char *ticket, const char *name, const char *code) {
    char path[PATH_MAX];
    return cc_ticket_path(path, sizeof path, ticket, name) == 0 ? cc_write_file(path, code, strlen(code)) : -1;
}

/* POST /api/submit. Sets *handed_off when a client waiter took over the socket. */
static void handle_submit(int fd, const cc_http_req_t *req, int *handed_off) {
    cJSON *doc = req->body ? cJSON_ParseWithLength(req->body, req->body_len) : NULL;
    if (!cJSON_IsObject(doc)) {
        reply_error(fd, 400, NULL, "Body must be a JSON object.");
        cJSON_Delete(doc);
        return;
    }
    const char *cand = json_str(doc, "candidate_code", "user_code");
    const char *problem = json_str(doc, "problem_statement", NULL);
    const char *oracle = json_str(doc, "oracle_code", "brute_code");
    const char *gen = json_str(doc, "generator_code", "gen_code");
    double tests, tl, ml, tol, wait_ms;
    const char *bad = NULL;
    if (!cand) bad = "candidate_code is required.";
    else if (!oracle != !gen) bad = "oracle_code and generator_code must be supplied together.";
    else if (!oracle && !problem) bad = "problem_statement is required when no oracle and generator are supplied.";
    else if (json_num(doc, "tests", 10000, 1, 100000, &tests)) bad = "tests must be between 1 and 100000.";
    else if (json_num(doc, "time_limit_ms", 1000, 50, 10000, &tl)) bad = "time_limit_ms must be between 50 and 10000.";
    else if (json_num(doc, "memory_limit_mb", 256, 16, 4096, &ml)) bad = "memory_limit_mb must be between 16 and 4096.";
    else if (json_num(doc, "float_tolerance", 0, 0, 1, &tol)) bad = "float_tolerance must be between 0 and 1.";
    else if (json_num(doc, "wait_timeout_ms", 600000, 1, 3600000, &wait_ms)) bad = "wait_timeout_ms must be between 1 and 3600000.";
    if (bad) {
        reply_error(fd, 400, NULL, bad);
        cJSON_Delete(doc);
        return;
    }

    cc_task_t task;
    memset(&task, 0, sizeof task);
    cc_uuid4(task.ticket);
    task.submitted_us = cc_now_us();
    task.tests = (uint32_t)tests;
    task.time_limit_ms = (uint32_t)tl;
    task.memory_limit_mb = (uint32_t)ml;
    task.float_tolerance = tol;
    cJSON *seed = cJSON_GetObjectItemCaseSensitive(doc, "seed");
    task.seed = cJSON_IsString(seed) ? strtoull(seed->valuestring, NULL, 10)
              : cJSON_IsNumber(seed) ? (uint64_t)seed->valuedouble
                                     : cc_random_u64();
    if (oracle) task.flags |= CC_TASK_HAS_REFERENCE;
    cJSON *wait = cJSON_GetObjectItemCaseSensitive(doc, "wait");
    int want_wait = !cJSON_IsBool(wait) || cJSON_IsTrue(wait);

    char dir[PATH_MAX];
    int io = cc_ticket_path(dir, sizeof dir, task.ticket, NULL) || cc_mkdir_p(dir) ||
             write_source(task.ticket, "candidate.cpp", cand) ||
             (problem && write_source(task.ticket, "problem.txt", problem)) ||
             (oracle && (write_source(task.ticket, "oracle.cpp", oracle) || write_source(task.ticket, "gen.cpp", gen)));
    cJSON_Delete(doc);
    if (io) {
        cc_discard_ticket_dir(task.ticket);
        reply_error(fd, 500, NULL, "Could not write the ticket directory.");
        return;
    }

    cc_job_t *job = cc_jt_create(&S.jobs, task.ticket, task.tests);
    if (!job) {
        reply_error(fd, 503, NULL, "Job table is full.");
        return;
    }
    /* AI generation queue if the LLM must write the oracle and generator, else straight to execution. */
    mqd_t q = (task.flags & CC_TASK_HAS_REFERENCE) ? S.q_exec : S.q_ai;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now); /* deadline already passed: never block the master thread */
    if (mq_timedsend(q, (const char *)&task, sizeof task, 0, &now) != 0) {
        const char *why = (errno == ETIMEDOUT || errno == EAGAIN) ? "Task queue is full, try again later." : strerror(errno);
        cc_jt_publish(job, ST_INTERNAL_ERROR, cc_simple_result(task.ticket, ST_INTERNAL_ERROR, why));
        cc_jt_release(job);
        cc_discard_ticket_dir(task.ticket);
        reply_error(fd, 503, task.ticket, why);
        return;
    }
    if (!want_wait) {
        char body[128];
        snprintf(body, sizeof body, "{\"ticket\":\"%s\",\"status\":\"QUEUED\"}", task.ticket);
        cc_http_json(fd, 202, body);
        cc_jt_release(job);
        return;
    }
    if (start_waiter(fd, job, (long)wait_ms) == 0) {
        *handed_off = 1;
    } else {
        reply_error(fd, 503, task.ticket, "Too many clients waiting; poll GET /api/tickets/<ticket> instead.");
        cc_jt_release(job);
    }
}

/* GET /api/tickets/<ticket>[?wait=1] */
static void handle_ticket(int fd, const char *rest, int *handed_off) {
    size_t id_len = strcspn(rest, "?");
    const char *query = rest + id_len; /* "" or "?..." */
    char ticket[CC_TICKET_LEN + 1] = "";
    if (id_len == CC_TICKET_LEN) memcpy(ticket, rest, CC_TICKET_LEN);
    if (!cc_valid_ticket(ticket)) {
        reply_error(fd, 400, NULL, "Malformed ticket id.");
        return;
    }
    cc_job_t *job = cc_jt_acquire(&S.jobs, ticket);
    if (!job) {
        reply_error(fd, 404, ticket, "Unknown ticket (never submitted, or evicted).");
        return;
    }
    if (query && strstr(query, "wait=1")) {
        if (start_waiter(fd, job, 600000) == 0) {
            *handed_off = 1;
            return;
        }
    }
    cc_job_view_t view;
    char *result = NULL;
    cc_jt_snapshot(job, &view, &result);
    if (result) {
        cc_http_json(fd, 200, result);
    } else {
        char body[256];
        snprintf(body, sizeof body, "{\"ticket\":\"%s\",\"status\":\"%s\",\"tests_done\":%u,\"tests_total\":%u}", ticket,
                 cc_state_name(view.state), view.tests_done, view.tests_total);
        cc_http_json(fd, 200, body);
    }
    free(result);
    cc_jt_release(job);
}

static void handle_health(int fd) {
    struct mq_attr a_ai = {0}, a_ex = {0};
    mq_getattr(S.q_ai, &a_ai);
    mq_getattr(S.q_exec, &a_ex);
    char body[512];
    snprintf(body, sizeof body,
             "{\"jobs\":%zu,\"waiters\":%d,\"ai_queue\":%ld,\"exec_queue\":%ld,\"queue_capacity\":%ld,"
             "\"ai_threads\":%d,\"exec_threads\":%d,\"tests_executed\":%lu}",
             cc_jt_count(&S.jobs), atomic_load(&S.waiters), a_ai.mq_curmsgs, a_ex.mq_curmsgs, S.q_depth,
             S.ai_threads, S.exec_threads, atomic_load(&S.tests_executed));
    cc_http_json(fd, 200, body);
}

static void *signal_thread(void *arg) {
    sigset_t *set = arg;
    int sig;
    sigwait(set, &sig);
    cc_log(WHO, "received signal %d, shutting down", sig);
    mq_unlink(CC_MQ_AI);
    mq_unlink(CC_MQ_EXEC);
    _exit(0); /* fork servers and their children die via PR_SET_PDEATHSIG */
}

static void start_pool(int n, void *(*fn)(void *), const char *name) {
    for (int i = 0; i < n; i++) {
        pthread_t th;
        if (pthread_create(&th, NULL, fn, &S) != 0) {
            cc_log(WHO, "could not start %s thread %d", name, i);
            exit(1);
        }
        pthread_detach(th);
    }
}

static void locate_fs_lib(void) {
    const char *env = getenv("CC_FS_LIB");
    char exe[PATH_MAX], guess[PATH_MAX + 32];
    if (env) {
        snprintf(guess, sizeof guess, "%s", env);
    } else {
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        exe[n > 0 ? n : 0] = '\0';
        snprintf(guess, sizeof guess, "%s/../lib/libccfs.so", dirname(exe));
    }
    if (!realpath(guess, S.fs_lib)) {
        cc_log(WHO, "fork-server library not found at %s (set CC_FS_LIB)", guess);
        exit(1);
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int port = (int)cc_env_long("CC_PORT", 8080);
    S.ai_threads = (int)cc_env_long("CC_AI_THREADS", 32);
    /* Each job runs oracle and candidate at the same time, so half the cores keeps timing honest. */
    S.exec_threads = (int)cc_env_long("CC_EXEC_THREADS", ncpu > 1 ? ncpu / 2 : 1);
    S.pipe_size = cc_env_long("CC_PIPE_SIZE", 1L << 20);
    S.output_limit_mb = cc_env_long("CC_OUTPUT_LIMIT_MB", 64);
    S.compile_timeout_ms = cc_env_long("CC_COMPILE_TIMEOUT_MS", 60000);
    max_waiters = cc_env_long("CC_MAX_WAITERS", 1024);
    uint64_t ttl_ms = (uint64_t)cc_env_long("CC_JOB_TTL_S", 3600) * 1000ULL;
    locate_fs_lib();

    char index_path[PATH_MAX];
    snprintf(index_path, sizeof index_path, "%s/index.html", cc_env_str("CC_PUBLIC_DIR", "public"));
    index_html = cc_read_file(index_path, &index_len, 1u << 20);
    if (cc_mkdir_p(cc_work_root()) != 0 || cc_jt_init(&S.jobs, 4096, (size_t)cc_env_long("CC_MAX_JOBS", 100000)) != 0) {
        cc_log(WHO, "initialisation failed: %s", strerror(errno));
        return 1;
    }

    mq_unlink(CC_MQ_AI); /* stale queues from a crashed run would replay old tickets */
    mq_unlink(CC_MQ_EXEC);
    long d1 = 0, d2 = 0;
    S.q_ai = cc_mq_open(CC_MQ_AI, &d1);
    S.q_exec = cc_mq_open(CC_MQ_EXEC, &d2);
    if (S.q_ai == (mqd_t)-1 || S.q_exec == (mqd_t)-1) {
        cc_log(WHO, "mq_open failed: %s", strerror(errno));
        return 1;
    }
    S.q_depth = d1 < d2 ? d1 : d2;
    curl_global_init(CURL_GLOBAL_DEFAULT);

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &set, NULL); /* inherited by every thread created below */
    pthread_t sig_th;
    pthread_create(&sig_th, NULL, signal_thread, &set);
    start_pool(S.ai_threads, cc_ai_worker, "AI");
    start_pool(S.exec_threads, cc_exec_worker, "execution");

    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(lfd, 512) != 0) {
        cc_log(WHO, "cannot listen on port %d: %s", port, strerror(errno));
        return 1;
    }
    cc_log(WHO, "listening on :%d | AI threads %d | execution threads %d (%ld CPUs) | queue depth %ld | pipe %ld B | fork server %s",
           port, S.ai_threads, S.exec_threads, ncpu, S.q_depth, S.pipe_size, S.fs_lib);

    uint64_t last_evict = cc_now_us();
    for (;;) {
        int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) continue;
        struct timeval rcv = {5, 0}, snd = {10, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv, sizeof rcv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd, sizeof snd);
        if (cc_now_us() - last_evict > 30000000ULL) {
            cc_jt_evict(&S.jobs, ttl_ms);
            last_evict = cc_now_us();
        }

        cc_http_req_t req;
        int handed_off = 0;
        int st = cc_http_read(fd, &req, MAX_BODY);
        if (st != 0) {
            reply_error(fd, st, NULL, "Malformed or incomplete HTTP request.");
        } else if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/submit") == 0) {
            handle_submit(fd, &req, &handed_off);
        } else if (strcmp(req.method, "GET") == 0 && strncmp(req.path, "/api/tickets/", 13) == 0) {
            handle_ticket(fd, req.path + 13, &handed_off);
        } else if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/healthz") == 0) {
            handle_health(fd);
        } else if (strcmp(req.method, "GET") == 0 && (strcmp(req.path, "/") == 0 || strcmp(req.path, "/index.html") == 0)) {
            if (index_html) cc_http_respond(fd, 200, "text/html; charset=utf-8", index_html, index_len);
            else reply_error(fd, 404, NULL, "public/index.html not found.");
        } else {
            reply_error(fd, 404, NULL, "No such route.");
        }
        cc_http_free(&req);
        if (!handed_off) close(fd);
    }
}
