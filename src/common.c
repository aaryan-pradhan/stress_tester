#define _GNU_SOURCE
#include "common.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *STATE_NAMES[ST__COUNT] = {
    "QUEUED", "GENERATING", "COMPILING", "RUNNING", "ACCEPTED", "WRONG_ANSWER",
    "RUNTIME_ERROR", "TIME_LIMIT", "MEMORY_LIMIT", "OUTPUT_LIMIT", "COMPILE_ERROR",
    "REFERENCE_ERROR", "LLM_ERROR", "INTERNAL_ERROR",
};

const char *cc_state_name(job_state_t s) {
    return (s >= 0 && s < ST__COUNT) ? STATE_NAMES[s] : "UNKNOWN";
}

uint64_t cc_random_u64(void) {
    uint64_t v = 0;
    if (getrandom(&v, sizeof v, 0) != (ssize_t)sizeof v) v = cc_now_us() ^ ((uint64_t)getpid() << 32);
    return v;
}

uint64_t cc_mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

void cc_uuid4(char out[CC_TICKET_LEN + 1]) {
    unsigned char b[16];
    if (getrandom(b, sizeof b, 0) != (ssize_t)sizeof b) {
        for (int i = 0; i < 16; i += 8) {
            uint64_t r = cc_mix64(cc_now_us() + (uint64_t)i);
            memcpy(b + i, &r, 8);
        }
    }
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40); /* version 4 */
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80); /* RFC 4122 variant */
    snprintf(out, CC_TICKET_LEN + 1,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13],
             b[14], b[15]);
}

int cc_valid_ticket(const char *s) {
    if (!s || strlen(s) != CC_TICKET_LEN) return 0;
    for (int i = 0; i < CC_TICKET_LEN; i++) {
        int dash = (i == 8 || i == 13 || i == 18 || i == 23);
        if (dash ? s[i] != '-' : !isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

const char *cc_work_root(void) { return cc_env_str("CC_WORK_ROOT", CC_DEFAULT_WORK_ROOT); }

int cc_ticket_path(char *buf, size_t n, const char *ticket, const char *file) {
    int w = file ? snprintf(buf, n, "%s/%s/%s", cc_work_root(), ticket, file)
                 : snprintf(buf, n, "%s/%s", cc_work_root(), ticket);
    return (w < 0 || (size_t)w >= n) ? -1 : 0;
}

int cc_mkdir_p(const char *path) {
    char tmp[4096];
    size_t len = strlen(path);
    if (len >= sizeof tmp) return -1;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    return (mkdir(tmp, 0755) != 0 && errno != EEXIST) ? -1 : 0;
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb;
    (void)flag;
    (void)ftw;
    return remove(path);
}

int cc_rm_rf(const char *path) { return nftw(path, rm_entry, 16, FTW_DEPTH | FTW_PHYS); }

void cc_discard_ticket_dir(const char *ticket) {
    char dir[4096];
    if (cc_env_long("CC_KEEP_TICKETS", 0) || cc_ticket_path(dir, sizeof dir, ticket, NULL) != 0) return;
    cc_rm_rf(dir);
}

mqd_t cc_mq_open(const char *name, long *maxmsg_out) {
    struct mq_attr attr = {.mq_maxmsg = CC_MQ_MAXMSG, .mq_msgsize = CC_MQ_MSGSIZE};
    mqd_t q = mq_open(name, O_RDWR | O_CREAT, 0600, &attr);
    if (q == (mqd_t)-1 && errno == EINVAL) {
        /* Unprivileged processes can't exceed fs.mqueue.msg_max (default 10). */
        attr.mq_maxmsg = 10;
        q = mq_open(name, O_RDWR | O_CREAT, 0600, &attr);
    }
    if (q != (mqd_t)-1 && maxmsg_out) {
        struct mq_attr got;
        *maxmsg_out = (mq_getattr(q, &got) == 0) ? got.mq_maxmsg : attr.mq_maxmsg;
    }
    return q;
}

int cc_write_file(const char *path, const char *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { close(fd); return -1; }
        off += (size_t)w;
    }
    return close(fd);
}

char *cc_read_file(const char *path, size_t *len_out, size_t max) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap + 1);
    while (buf && len < max) {
        if (len == cap) {
            cap *= 2;
            char *nb = realloc(buf, cap + 1);
            if (!nb) { free(buf); buf = NULL; break; }
            buf = nb;
        }
        size_t want = cap - len;
        if (want > max - len) want = max - len;
        ssize_t r = read(fd, buf + len, want);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        len += (size_t)r;
    }
    close(fd);
    if (!buf) return NULL;
    buf[len] = '\0';
    if (len_out) *len_out = len;
    return buf;
}

int cc_file_exists(const char *path) { return access(path, F_OK) == 0; }

uint64_t cc_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

long cc_env_long(const char *name, long def) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    char *end;
    long x = strtol(v, &end, 10);
    return *end ? def : x;
}

const char *cc_env_str(const char *name, const char *def) {
    const char *v = getenv(name);
    return (v && *v) ? v : def;
}

void cc_log(const char *who, const char *fmt, ...) {
    char msg[1024];
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    int n = snprintf(msg, sizeof msg, "%02d:%02d:%02d.%03ld [%s] ", tm.tm_hour, tm.tm_min, tm.tm_sec,
                     ts.tv_nsec / 1000000L, who);
    va_list ap;
    va_start(ap, fmt);
    if (n > 0 && (size_t)n < sizeof msg) n += vsnprintf(msg + n, sizeof msg - (size_t)n, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof msg - 1) n = (int)sizeof msg - 2;
    msg[n++] = '\n';
    ssize_t ignored = write(STDERR_FILENO, msg, (size_t)n); /* one write() keeps lines whole across threads */
    (void)ignored;
}
