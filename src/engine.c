/* CPU-bound execution pool: one thread per job at a time. Each worker compiles the three programs,
 * starts them once as persistent fork servers, and streams every test through a single-threaded
 * epoll loop over six non-blocking pipes. */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common.h"
#include "fsproto.h"
#include "server.h"
#include "verdict.h"

extern char **environ;

#define WHO               "exec"
#define SNIPPET_MAX       2000
#define READY_TIMEOUT_MS  5000
#define WATCHDOG_EXTRA_MS 5000
#define PROGRESS_EVERY    500

typedef enum { ROLE_GEN, ROLE_ORACLE, ROLE_CAND, ROLE__COUNT } role_t;
static const char *ROLE_NAME[ROLE__COUNT] = {"generator", "oracle", "candidate"};
static const char *ROLE_SRC[ROLE__COUNT] = {"gen.cpp", "oracle.cpp", "candidate.cpp"};
static const char *ROLE_BIN[ROLE__COUNT] = {"gen.bin", "oracle.bin", "candidate.bin"};
static const char *ROLE_LOG[ROLE__COUNT] = {"gen.compile.log", "oracle.compile.log", "candidate.compile.log"};

typedef struct {
    char  *data;
    size_t len, cap;
} buf_t;

/* One persistent fork server and its two pipes. */
typedef struct {
    pid_t           pid;
    int             req_fd;  /* worker writes requests here */
    int             resp_fd; /* worker reads output + trailer here */
    buf_t           in;      /* dynamic stream buffer for the current response */
    size_t          scan;    /* where the next delimiter search starts */
    const char     *wbuf;    /* pending request bytes (not owned) */
    size_t          wlen, woff;
    int             want_out;
    int             done;    /* trailer received for the current request */
    size_t          out_len; /* program output bytes before the delimiter */
    cc_run_result_t res;
} fsrv_t;

static int buf_reserve(buf_t *b, size_t extra) {
    if (b->len + extra <= b->cap) return 0;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->len + extra) cap *= 2;
    char *nd = realloc(b->data, cap);
    if (!nd) return -1;
    b->data = nd;
    b->cap = cap;
    return 0;
}

static uint64_t fnv1a(const char *s, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

/* Open-addressing set of input hashes, to report how many generated tests were distinct. */
typedef struct {
    uint64_t *slot;
    size_t    mask, count;
} hset_t;

static void hset_add(hset_t *s, uint64_t h) {
    if (!s->slot) return;
    for (size_t i = h & s->mask;; i = (i + 1) & s->mask) {
        if (s->slot[i] == h) return;
        if (s->slot[i] == 0) {
            s->slot[i] = h;
            s->count++;
            return;
        }
    }
}

/* Printable copy for the result document: at most SNIPPET_MAX bytes, control bytes replaced. */
static char *snippet(const char *s, size_t len) {
    size_t keep = len > SNIPPET_MAX ? SNIPPET_MAX : len;
    char *out = malloc(keep + 64);
    if (!out) return NULL;
    for (size_t i = 0; i < keep; i++) {
        unsigned char c = (unsigned char)s[i];
        out[i] = (c == '\n' || c == '\t' || (c >= 0x20 && c < 0x7F)) ? (char)c : '?';
    }
    if (keep < len) snprintf(out + keep, 64, "\n...[%zu more bytes]", len - keep);
    else out[keep] = '\0';
    return out;
}

static void add_snippet(cJSON *root, const char *key, const char *s, size_t len) {
    char *sn = snippet(s ? s : "", s ? len : 0);
    if (sn) cJSON_AddStringToObject(root, key, sn);
    free(sn);
}

static int wait_pid_timeout(pid_t pid, long timeout_ms, int *status) {
    int timed_out = 0;
    int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pidfd >= 0) {
        struct pollfd p = {.fd = pidfd, .events = POLLIN};
        int r;
        do r = poll(&p, 1, (int)timeout_ms);
        while (r < 0 && errno == EINTR);
        if (r == 0) {
            kill(pid, SIGKILL);
            timed_out = 1;
        }
        close(pidfd);
    }
    while (waitpid(pid, status, 0) < 0 && errno == EINTR) {}
    return timed_out;
}

/* g++ for one role. Returns 0 ok, 1 compile error, 2 timeout, -1 spawn failure. */
static int compile_one(const char *dir, role_t r, long timeout_ms) {
    char src[PATH_MAX + 64], bin[PATH_MAX + 64], log[PATH_MAX + 64];
    snprintf(src, sizeof src, "%s/%s", dir, ROLE_SRC[r]);
    snprintf(bin, sizeof bin, "%s/%s", dir, ROLE_BIN[r]);
    snprintf(log, sizeof log, "%s/%s", dir, ROLE_LOG[r]);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, STDERR_FILENO, STDOUT_FILENO);
    char *argv[] = {"g++", "-O2", "-std=gnu++17", "-pipe", "-o", bin, src, NULL};
    pid_t pid;
    int rc = posix_spawnp(&pid, "g++", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return -1;
    int status = 0;
    if (wait_pid_timeout(pid, timeout_ms, &status)) return 2;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

/* Moves fd above the range dup2'd into the child, so adddup2 can't clobber it. */
static int lift_fd(int fd) {
    if (fd > CC_FS_RESP_FD) return fd;
    int hi = fcntl(fd, F_DUPFD_CLOEXEC, 10);
    close(fd);
    return hi;
}

static int spawn_fsrv(cc_server_t *s, const char *dir, role_t r, const char *nonce, const cc_task_t *t, fsrv_t *f) {
    int req[2], resp[2];
    if (pipe2(req, O_CLOEXEC) != 0) return -1;
    if (pipe2(resp, O_CLOEXEC) != 0) {
        close(req[0]);
        close(req[1]);
        return -1;
    }
    req[0] = lift_fd(req[0]);
    resp[1] = lift_fd(resp[1]);
    if (s->pipe_size > 0) { /* expanded kernel buffers: fewer wake-ups per large test */
        fcntl(req[1], F_SETPIPE_SZ, (int)s->pipe_size);
        fcntl(resp[0], F_SETPIPE_SZ, (int)s->pipe_size);
    }
    char bin[PATH_MAX + 64], e_pre[PATH_MAX + 16], e_nonce[64], e_tl[48], e_ml[48], e_ol[48];
    snprintf(bin, sizeof bin, "%s/%s", dir, ROLE_BIN[r]);
    snprintf(e_pre, sizeof e_pre, "LD_PRELOAD=%s", s->fs_lib);
    snprintf(e_nonce, sizeof e_nonce, "%s=%s", CC_FS_ENV_NONCE, nonce);
    snprintf(e_tl, sizeof e_tl, "%s=%u", CC_FS_ENV_TL_MS, t->time_limit_ms);
    snprintf(e_ml, sizeof e_ml, "%s=%u", CC_FS_ENV_ML_MB, t->memory_limit_mb);
    snprintf(e_ol, sizeof e_ol, "%s=%ld", CC_FS_ENV_OL_MB, s->output_limit_mb);
    char *envp[] = {e_pre, e_nonce, e_tl, e_ml, e_ol, "PATH=/usr/local/bin:/usr/bin:/bin", NULL};
    char *argv[] = {bin, NULL};

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, req[0], CC_FS_REQ_FD);
    posix_spawn_file_actions_adddup2(&fa, resp[1], CC_FS_RESP_FD);
    int rc = posix_spawn(&f->pid, bin, &fa, NULL, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    close(req[0]);
    close(resp[1]);
    if (rc != 0) {
        close(req[1]);
        close(resp[0]);
        f->pid = -1;
        return -1;
    }
    f->req_fd = req[1];
    f->resp_fd = resp[0];
    fcntl(f->req_fd, F_SETFL, fcntl(f->req_fd, F_GETFL) | O_NONBLOCK);
    fcntl(f->resp_fd, F_SETFL, fcntl(f->resp_fd, F_GETFL) | O_NONBLOCK);
    return 0;
}

/* Drains the response pipe. Returns 0 if still open, 1 on EOF (fork server gone), -1 on error. */
static int read_available(fsrv_t *f) {
    for (;;) {
        if (buf_reserve(&f->in, 1 << 16) != 0) return -1;
        ssize_t n = read(f->resp_fd, f->in.data + f->in.len, f->in.cap - f->in.len);
        if (n > 0) {
            f->in.len += (size_t)n;
            continue;
        }
        if (n == 0) return 1;
        if (errno == EINTR) continue;
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    }
}

/* Looks for "<marker> fields\n". Searches only new bytes, so large outputs stay linear. */
static int parse_trailer(fsrv_t *f, const char *marker, size_t mlen) {
    char *m = memmem(f->in.data + f->scan, f->in.len - f->scan, marker, mlen);
    if (!m) {
        f->scan = f->in.len >= mlen ? f->in.len - mlen + 1 : 0;
        return 0;
    }
    char *fields = m + mlen;
    char *nl = memchr(fields, '\n', (size_t)(f->in.data + f->in.len - fields));
    if (!nl) {
        f->scan = (size_t)(m - f->in.data);
        return 0;
    }
    char line[160];
    size_t fl = (size_t)(nl - fields);
    if (fl >= sizeof line) fl = sizeof line - 1;
    memcpy(line, fields, fl);
    line[fl] = '\0';
    unsigned long long cpu = 0, wall = 0, rss = 0;
    if (sscanf(line, " %d %d %llu %llu %llu %d", &f->res.wait_status, &f->res.timed_out, &cpu, &wall, &rss,
               &f->res.bad_alloc) != 6)
        return -1;
    f->res.cpu_us = cpu;
    f->res.wall_us = wall;
    f->res.maxrss_kb = rss;
    f->out_len = (size_t)(m - f->in.data);
    f->done = 1;
    return 1;
}

static int set_out_interest(int ep, fsrv_t *f, role_t r, int want) {
    if (f->want_out == want) return 0;
    struct epoll_event ev = {.events = want ? EPOLLOUT : 0, .data.u32 = (uint32_t)r * 2 + 1};
    f->want_out = want;
    return epoll_ctl(ep, EPOLL_CTL_MOD, f->req_fd, &ev);
}

static int flush_request(int ep, fsrv_t *f, role_t r) {
    while (f->woff < f->wlen) {
        ssize_t w = write(f->req_fd, f->wbuf + f->woff, f->wlen - f->woff);
        if (w > 0) {
            f->woff += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return set_out_interest(ep, f, r, 1);
        } else {
            return -1; /* EPIPE: the fork server exited */
        }
    }
    return set_out_interest(ep, f, r, 0);
}

static int send_request(int ep, fsrv_t *f, role_t r, const char *frame, size_t len) {
    f->wbuf = frame;
    f->wlen = len;
    f->woff = 0;
    f->done = 0;
    f->in.len = 0;
    f->scan = 0;
    f->out_len = 0;
    memset(&f->res, 0, sizeof f->res);
    return flush_request(ep, f, r);
}

/* Frame = uint32 length + payload, built in a reusable buffer. */
static int build_frame(buf_t *b, const char *payload, size_t len) {
    b->len = 0;
    if (len > UINT32_MAX || buf_reserve(b, len + sizeof(uint32_t)) != 0) return -1;
    uint32_t l = (uint32_t)len;
    memcpy(b->data, &l, sizeof l);
    memcpy(b->data + sizeof l, payload, len);
    b->len = len + sizeof l;
    return 0;
}

char *cc_simple_result(const char *ticket, job_state_t state, const char *message) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "ticket", ticket);
    cJSON_AddStringToObject(root, "status", cc_state_name(state));
    cJSON_AddStringToObject(root, "message", message);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

static void run_job(cc_server_t *s, const cc_task_t *t) {
    cc_job_t *job = cc_jt_acquire(&s->jobs, t->ticket);
    if (!job) return;
    char dir[PATH_MAX], seedtxt[32], nonce[CC_FS_NONCE_LEN + 1], message[600] = "";
    cc_ticket_path(dir, sizeof dir, t->ticket, NULL);
    snprintf(seedtxt, sizeof seedtxt, "%llu", (unsigned long long)t->seed);
    snprintf(nonce, sizeof nonce, "%016llx", (unsigned long long)cc_random_u64());

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "ticket", t->ticket);
    cJSON_AddStringToObject(root, "seed", seedtxt);
    cJSON_AddNumberToObject(root, "tests_total", t->tests);
    cJSON_AddNumberToObject(root, "time_limit_ms", t->time_limit_ms);
    cJSON_AddNumberToObject(root, "memory_limit_mb", t->memory_limit_mb);
    cJSON_AddNumberToObject(root, "float_tolerance", t->float_tolerance);
    cJSON *stats = cJSON_AddObjectToObject(root, "stats");
    /* Time from submission until this worker picked the job up: queue wait, plus LLM generation
     * when the LLM wrote the oracle and generator. */
    cJSON_AddNumberToObject(stats, "queued_ms", (double)((cc_now_us() - t->submitted_us) / 1000));

    job_state_t final = ST_INTERNAL_ERROR;
    uint32_t test = 0, tests_run = 0;
    fsrv_t fs[ROLE__COUNT];
    memset(fs, 0, sizeof fs);
    for (int r = 0; r < ROLE__COUNT; r++) fs[r].pid = fs[r].req_fd = fs[r].resp_fd = -1;
    buf_t gen_frame = {0}, in_frame = {0};
    hset_t seen = {0};
    int ep = -1;

    /* --- compile sequentially: candidate first, so a broken submission fails fast --- */
    cc_jt_set_state(job, ST_COMPILING);
    uint64_t t0 = cc_now_us();
    static const role_t order[] = {ROLE_CAND, ROLE_ORACLE, ROLE_GEN};
    for (size_t i = 0; i < 3; i++) {
        role_t r = order[i];
        int rc = compile_one(dir, r, s->compile_timeout_ms);
        if (rc == 0) continue;
        char logpath[PATH_MAX + 64];
        snprintf(logpath, sizeof logpath, "%s/%s", dir, ROLE_LOG[r]);
        size_t ll = 0;
        char *log = cc_read_file(logpath, &ll, 16000);
        if (log) add_snippet(root, "compile_log", log, ll);
        free(log);
        final = (r == ROLE_CAND) ? ST_COMPILE_ERROR : ST_REFERENCE_ERROR;
        snprintf(message, sizeof message, "The %s %s.", ROLE_NAME[r],
                 rc == 2 ? "took too long to compile" : rc < 0 ? "could not be compiled (g++ missing)" : "failed to compile");
        goto done;
    }
    cJSON_AddNumberToObject(stats, "compile_ms", (double)((cc_now_us() - t0) / 1000));

    /* --- start the three persistent fork servers --- */
    cc_jt_set_state(job, ST_RUNNING);
    ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) goto internal;
    for (int r = 0; r < ROLE__COUNT; r++) {
        if (spawn_fsrv(s, dir, (role_t)r, nonce, t, &fs[r]) != 0) {
            snprintf(message, sizeof message, "Could not start the %s process.", ROLE_NAME[r]);
            goto done;
        }
        struct epoll_event in_ev = {.events = EPOLLIN, .data.u32 = (uint32_t)r * 2};
        struct epoll_event out_ev = {.events = 0, .data.u32 = (uint32_t)r * 2 + 1};
        if (epoll_ctl(ep, EPOLL_CTL_ADD, fs[r].resp_fd, &in_ev) != 0 ||
            epoll_ctl(ep, EPOLL_CTL_ADD, fs[r].req_fd, &out_ev) != 0)
            goto internal;
    }
    char ready[64];
    int ready_len = snprintf(ready, sizeof ready, "---READY-%s---\n", nonce), nready = 0;
    int is_ready[ROLE__COUNT] = {0};
    uint64_t ready_deadline = cc_now_us() + READY_TIMEOUT_MS * 1000ULL;
    while (nready < ROLE__COUNT) {
        uint64_t now = cc_now_us();
        struct epoll_event evs[8];
        int n = now >= ready_deadline ? 0 : epoll_wait(ep, evs, 8, (int)((ready_deadline - now) / 1000) + 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            snprintf(message, sizeof message, "Programs did not start as fork servers within %d ms.", READY_TIMEOUT_MS);
            goto done;
        }
        for (int k = 0; k < n; k++) {
            role_t r = (role_t)(evs[k].data.u32 / 2);
            if (evs[k].data.u32 % 2 || is_ready[r]) continue;
            int eof = read_available(&fs[r]);
            if (memmem(fs[r].in.data, fs[r].in.len, ready, (size_t)ready_len)) {
                is_ready[r] = 1;
                nready++;
                fs[r].in.len = 0;
            } else if (eof != 0) {
                snprintf(message, sizeof message, "The %s exited before becoming a fork server.", ROLE_NAME[r]);
                goto done;
            }
        }
    }

    /* --- stream the tests --- */
    char marker[64];
    size_t mlen = (size_t)snprintf(marker, sizeof marker, "---EOF-%s---", nonce);
    size_t slots = 1;
    while (slots < (size_t)t->tests * 2) slots <<= 1;
    seen.slot = calloc(slots, sizeof *seen.slot);
    seen.mask = slots - 1;
    long watchdog_ms = (long)t->time_limit_ms * CC_FS_WALL_FACTOR + CC_FS_WALL_SLACK_MS + WATCHDOG_EXTRA_MS;
    uint64_t exec_start = cc_now_us(), max_cand_cpu = 0, max_oracle_cpu = 0, sum_cand_cpu = 0;
    cc_verdict_t v;
    int phase = 0; /* 0: waiting for the generator, 1: waiting for oracle and candidate */
    char seedline[32];

    test = 1;
    uint64_t test_seed = cc_mix64(t->seed + test);
    int sl = snprintf(seedline, sizeof seedline, "%llu\n", (unsigned long long)test_seed);
    if (build_frame(&gen_frame, seedline, (size_t)sl) || send_request(ep, &fs[ROLE_GEN], ROLE_GEN, gen_frame.data, gen_frame.len))
        goto dead;

    for (;;) {
        struct epoll_event evs[8];
        int n = epoll_wait(ep, evs, 8, (int)watchdog_ms);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) goto internal;
        if (n == 0) {
            snprintf(message, sizeof message, "A fork server stopped responding on test %u.", test);
            goto done;
        }
        for (int k = 0; k < n; k++) {
            role_t r = (role_t)(evs[k].data.u32 / 2);
            fsrv_t *f = &fs[r];
            if (evs[k].data.u32 % 2) { /* request pipe writable (or its reader vanished) */
                if ((evs[k].events & (EPOLLERR | EPOLLHUP)) || flush_request(ep, f, r) != 0) goto dead;
                continue;
            }
            int eof = read_available(f);
            if (eof < 0) goto dead;
            if (!f->done && f->wlen && parse_trailer(f, marker, mlen) < 0) goto dead;
            if (eof == 1 && !f->done) goto dead;
        }

        if (phase == 0 && fs[ROLE_GEN].done) {
            fsrv_t *g = &fs[ROLE_GEN];
            if (cc_judge_generator(&g->res, test, t->time_limit_ms, &v)) {
                final = v.state;
                snprintf(message, sizeof message, "%s", v.message);
                tests_run = test;
                goto failed;
            }
            hset_add(&seen, fnv1a(g->in.data, g->out_len));
            if (build_frame(&in_frame, g->in.data, g->out_len) ||
                send_request(ep, &fs[ROLE_ORACLE], ROLE_ORACLE, in_frame.data, in_frame.len) ||
                send_request(ep, &fs[ROLE_CAND], ROLE_CAND, in_frame.data, in_frame.len))
                goto dead;
            phase = 1;
        }
        if (phase == 1 && fs[ROLE_ORACLE].done && fs[ROLE_CAND].done) {
            fsrv_t *o = &fs[ROLE_ORACLE], *c = &fs[ROLE_CAND];
            if (c->res.cpu_us > max_cand_cpu) max_cand_cpu = c->res.cpu_us;
            if (o->res.cpu_us > max_oracle_cpu) max_oracle_cpu = o->res.cpu_us;
            sum_cand_cpu += c->res.cpu_us;
            tests_run = test;
            if (cc_judge_test(&o->res, &c->res, o->in.data, o->out_len, c->in.data, c->out_len, test,
                              t->time_limit_ms, t->float_tolerance, &v)) {
                final = v.state;
                snprintf(message, sizeof message, "%s", v.message);
                goto failed;
            }
            if (test % PROGRESS_EVERY == 0) cc_jt_set_progress(job, test);
            if (test == t->tests) {
                final = ST_ACCEPTED;
                snprintf(message, sizeof message, "Passed all %u tests.", t->tests);
                goto finished;
            }
            test++;
            test_seed = cc_mix64(t->seed + test);
            sl = snprintf(seedline, sizeof seedline, "%llu\n", (unsigned long long)test_seed);
            if (build_frame(&gen_frame, seedline, (size_t)sl) ||
                send_request(ep, &fs[ROLE_GEN], ROLE_GEN, gen_frame.data, gen_frame.len))
                goto dead;
            phase = 0;
        }
    }

failed: {
    char ts[32];
    snprintf(ts, sizeof ts, "%llu", (unsigned long long)test_seed);
    cJSON_AddNumberToObject(root, "failed_test", test);
    cJSON_AddStringToObject(root, "test_seed", ts);
    add_snippet(root, "input", fs[ROLE_GEN].in.data, fs[ROLE_GEN].out_len);
    if (phase == 1) {
        add_snippet(root, "expected", fs[ROLE_ORACLE].in.data, fs[ROLE_ORACLE].out_len);
        add_snippet(root, "output", fs[ROLE_CAND].in.data, fs[ROLE_CAND].out_len);
    }
}
finished: {
    uint64_t exec_us = cc_now_us() - exec_start;
    cJSON_AddNumberToObject(stats, "exec_ms", (double)(exec_us / 1000));
    cJSON_AddNumberToObject(stats, "distinct_inputs", (double)seen.count);
    cJSON_AddNumberToObject(stats, "max_candidate_cpu_ms", (double)max_cand_cpu / 1000.0);
    cJSON_AddNumberToObject(stats, "max_oracle_cpu_ms", (double)max_oracle_cpu / 1000.0);
    if (tests_run) {
        cJSON_AddNumberToObject(stats, "mean_test_wall_us", (double)exec_us / tests_run);
        cJSON_AddNumberToObject(stats, "mean_candidate_cpu_us", (double)sum_cand_cpu / tests_run);
        cJSON_AddNumberToObject(stats, "tests_per_sec", exec_us ? tests_run * 1e6 / (double)exec_us : 0);
    }
    goto done;
}
dead:
    snprintf(message, sizeof message, "A fork server exited unexpectedly on test %u.", test);
    goto done;
internal:
    snprintf(message, sizeof message, "Internal error: %s.", strerror(errno));
done:
    for (int r = 0; r < ROLE__COUNT; r++) {
        if (fs[r].req_fd >= 0) close(fs[r].req_fd); /* EOF tells the fork server to exit */
        if (fs[r].resp_fd >= 0) close(fs[r].resp_fd);
        if (fs[r].pid > 0) {
            kill(fs[r].pid, SIGKILL);
            while (waitpid(fs[r].pid, NULL, 0) < 0 && errno == EINTR) {}
        }
        free(fs[r].in.data);
    }
    if (ep >= 0) close(ep);
    cc_discard_ticket_dir(t->ticket); /* sources, binaries and logs: the verdict now lives in memory */
    free(gen_frame.data);
    free(in_frame.data);
    free(seen.slot);
    atomic_fetch_add(&s->tests_executed, tests_run);

    cJSON_AddNumberToObject(stats, "server_total_ms", (double)((cc_now_us() - t->submitted_us) / 1000));
    cJSON_AddStringToObject(root, "status", cc_state_name(final));
    cJSON_AddStringToObject(root, "message", message);
    cJSON_AddNumberToObject(root, "tests_run", tests_run);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    cc_log(WHO, "%s %s after %u/%u tests: %s", t->ticket, cc_state_name(final), tests_run, t->tests, message);
    cc_jt_set_progress(job, tests_run);
    cc_jt_publish(job, final, json);
    cc_jt_release(job);
}

void *cc_exec_worker(void *arg) {
    cc_server_t *s = arg;
    char msg[CC_MQ_MSGSIZE];
    for (;;) {
        ssize_t n = mq_receive(s->q_exec, msg, sizeof msg, NULL); /* blocks: no polling */
        if (n < 0) {
            if (errno != EINTR) {
                cc_log(WHO, "mq_receive failed: %s", strerror(errno));
                sleep(1);
            }
            continue;
        }
        if ((size_t)n != sizeof(cc_task_t)) continue;
        cc_task_t task;
        memcpy(&task, msg, sizeof task);
        task.ticket[CC_TICKET_LEN] = '\0';
        run_job(s, &task);
    }
    return NULL;
}
