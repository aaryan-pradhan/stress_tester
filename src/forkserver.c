/* libccfs.so: preloaded into generator/oracle/candidate binaries to make them persistent fork
 * servers. See include/fsproto.h for the protocol. Uses raw syscalls only (no stdio), so no
 * buffered state is duplicated into the children. */
#define _GNU_SOURCE
#include "fsproto.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static int read_full(int fd, void *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, (char *)buf + off, n - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, (const char *)buf + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

/* Copies exactly len bytes of the request into a fresh memfd, positioned at offset 0. */
static int load_input(int req, uint32_t len) {
    int fd = memfd_create("cc_stdin", MFD_CLOEXEC);
    if (fd < 0) return -1;
    char buf[1 << 16];
    uint32_t left = len;
    while (left > 0) {
        size_t chunk = left < sizeof buf ? left : sizeof buf;
        if (read_full(req, buf, chunk) != 0 || write_full(fd, buf, chunk) != 0) _exit(0);
        left -= (uint32_t)chunk;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

static void send_output(int resp, int out) {
    off_t size = lseek(out, 0, SEEK_END), off = 0;
    while (off < size) {
        ssize_t s = sendfile(resp, out, &off, (size_t)(size - off));
        if (s < 0 && errno == EINTR) continue;
        if (s <= 0) _exit(0); /* worker went away */
    }
}

static int stderr_mentions_bad_alloc(int err) {
    char buf[4096];
    ssize_t n = pread(err, buf, sizeof buf, 0);
    return n > 0 && memmem(buf, (size_t)n, "std::bad_alloc", 14) != NULL;
}

/* Waits for the child, killing it if it outlives the wall-clock backstop. */
static int wait_child(pid_t pid, long wall_ms, int *status, struct rusage *ru) {
    int timed_out = 0;
    int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pidfd >= 0) {
        struct pollfd p = {.fd = pidfd, .events = POLLIN};
        uint64_t deadline = now_us() + (uint64_t)wall_ms * 1000ULL;
        for (;;) {
            uint64_t now = now_us();
            int left = now >= deadline ? 0 : (int)((deadline - now) / 1000ULL);
            int r = poll(&p, 1, left);
            if (r < 0 && errno == EINTR) continue;
            if (r == 0) {
                kill(pid, SIGKILL);
                timed_out = 1;
            }
            break;
        }
        close(pidfd);
    } else {
        uint64_t deadline = now_us() + (uint64_t)wall_ms * 1000ULL;
        while (waitpid(pid, NULL, WNOHANG | WNOWAIT) == 0 && !timed_out) {
            if (now_us() >= deadline) {
                kill(pid, SIGKILL);
                timed_out = 1;
            }
            struct timespec ts = {0, 1000000L};
            nanosleep(&ts, NULL);
        }
    }
    while (wait4(pid, status, 0, ru) < 0 && errno == EINTR) {}
    return timed_out;
}

__attribute__((constructor)) static void cc_forkserver_init(void) {
    const char *env_nonce = getenv(CC_FS_ENV_NONCE);
    if (!env_nonce) return; /* not launched by an execution worker: behave like a normal program */

    char nonce[CC_FS_NONCE_LEN + 1];
    snprintf(nonce, sizeof nonce, "%s", env_nonce);
    long tl_ms = atol(getenv(CC_FS_ENV_TL_MS) ? getenv(CC_FS_ENV_TL_MS) : "1000");
    long ml_mb = atol(getenv(CC_FS_ENV_ML_MB) ? getenv(CC_FS_ENV_ML_MB) : "256");
    long ol_mb = atol(getenv(CC_FS_ENV_OL_MB) ? getenv(CC_FS_ENV_OL_MB) : "64");
    /* Keep the program's own children (if it spawns any) from becoming fork servers too. */
    unsetenv(CC_FS_ENV_NONCE);
    unsetenv(CC_FS_ENV_TL_MS);
    unsetenv(CC_FS_ENV_ML_MB);
    unsetenv(CC_FS_ENV_OL_MB);
    unsetenv("LD_PRELOAD");
    prctl(PR_SET_PDEATHSIG, SIGKILL);

    const int req = CC_FS_REQ_FD, resp = CC_FS_RESP_FD;
    char line[160];
    int n = snprintf(line, sizeof line, "---READY-%s---\n", nonce);
    if (write_full(resp, line, (size_t)n) != 0) _exit(0);

    for (;;) {
        uint32_t len;
        if (read_full(req, &len, sizeof len) != 0) _exit(0); /* worker closed the pipe: job done */
        int in = load_input(req, len);
        int out = memfd_create("cc_stdout", MFD_CLOEXEC);
        int err = memfd_create("cc_stderr", MFD_CLOEXEC);
        if (in < 0 || out < 0 || err < 0) _exit(1);

        uint64_t t0 = now_us();
        pid_t pid = fork();
        if (pid == 0) {
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            dup2(in, STDIN_FILENO);
            dup2(out, STDOUT_FILENO);
            dup2(err, STDERR_FILENO);
            close(in);
            close(out);
            close(err);
            close(req);
            close(resp);
            struct rlimit rl;
            rl.rlim_cur = rl.rlim_max = (rlim_t)ml_mb << 20;
            setrlimit(RLIMIT_AS, &rl);
            rl.rlim_cur = rl.rlim_max = (rlim_t)ol_mb << 20; /* larger writes raise SIGXFSZ */
            setrlimit(RLIMIT_FSIZE, &rl);
            rl.rlim_cur = (rlim_t)((tl_ms + 999) / 1000 + 1); /* coarse CPU backstop: SIGXCPU */
            rl.rlim_max = rl.rlim_cur + 1;
            setrlimit(RLIMIT_CPU, &rl);
            rl.rlim_cur = rl.rlim_max = 0;
            setrlimit(RLIMIT_CORE, &rl);
            /* Precise CPU limit: SIGPROF once user + system time passes TL + 50 ms. Set here in
             * the child, because fork does not inherit interval timers. */
            long prof_ms = tl_ms + 50;
            struct itimerval it = {.it_interval = {0, 0}, .it_value = {prof_ms / 1000, (prof_ms % 1000) * 1000}};
            setitimer(ITIMER_PROF, &it, NULL);
            return; /* continue into this test's static initialisers and main() */
        }

        int status = -1, timed_out = 0, bad_alloc = 0;
        struct rusage ru;
        memset(&ru, 0, sizeof ru);
        if (pid > 0) {
            timed_out = wait_child(pid, tl_ms * CC_FS_WALL_FACTOR + CC_FS_WALL_SLACK_MS, &status, &ru);
            bad_alloc = stderr_mentions_bad_alloc(err);
            send_output(resp, out);
        }
        uint64_t wall = now_us() - t0;
        uint64_t cpu = (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000ULL +
                       (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
        n = snprintf(line, sizeof line, "---EOF-%s--- %d %d %llu %llu %llu %d\n", nonce, status,
                     timed_out, (unsigned long long)cpu, (unsigned long long)wall,
                     (unsigned long long)ru.ru_maxrss, bad_alloc);
        if (write_full(resp, line, (size_t)n) != 0) _exit(0);
        close(in);
        close(out);
        close(err);
    }
}
