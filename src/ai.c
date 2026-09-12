/* Network-bound AI thread pool: asks the LLM for an oracle (brute force) and a seeded generator,
 * then forwards the job to the execution queue. Slow HTTPS calls happen only in these threads,
 * so they never hold up the CPU-bound execution pool. */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "server.h"

#define WHO           "ai"
#define MAX_RESPONSE  (4u << 20)
#define MAX_ATTEMPTS  3

static const char *PROMPT_FMT =
    "You are building a stress-testing harness for a competitive programming problem.\n\n"
    "PROBLEM STATEMENT:\n%s\n\n"
    "Write two complete C++17 programs.\n"
    "1. ORACLE: a simple, obviously correct brute-force solution. Prefer clarity over speed; it only "
    "has to be fast on the small inputs the generator produces.\n"
    "2. GENERATOR: reads one unsigned 64-bit integer seed from standard input, seeds std::mt19937_64 "
    "with it, and prints exactly one valid test case in the problem's input format. Never use time(), "
    "std::random_device or any other randomness source, so each seed always produces the same test.\n"
    "   - On most seeds keep sizes small (for example n <= 10) so the brute force finishes quickly.\n"
    "   - On some seeds use the extreme values the constraints allow (minimum, maximum, zero, "
    "negative limits), all-equal values, and sorted or reverse-sorted data, to expose overflow and "
    "edge-case bugs.\n"
    "   - If the statement gives no constraints, assume typical competitive programming limits but "
    "keep sizes small.\n"
    "Both programs: standard headers only, no #define macros, no explanations.\n\n"
    "Reply with exactly this layout and nothing else:\n"
    "[[ORACLE]]\n<oracle code>\n[[GENERATOR]]\n<generator code>\n";

typedef struct {
    char  *data;
    size_t len;
} mem_t;

static size_t on_body(char *ptr, size_t size, size_t nmemb, void *ud) {
    mem_t *m = ud;
    size_t n = size * nmemb;
    if (m->len + n > MAX_RESPONSE) return 0; /* aborts the transfer */
    char *nd = realloc(m->data, m->len + n + 1);
    if (!nd) return 0;
    memcpy(nd + m->len, ptr, n);
    m->data = nd;
    m->len += n;
    m->data[m->len] = '\0';
    return n;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

/* One generateContent call. Returns 0 with *text_out set, 1 for a retryable failure, -1 otherwise. */
static int gemini_once(const char *key, const char *model, const char *prompt, char **text_out, char *err, size_t errn) {
    cJSON *req = cJSON_CreateObject();
    cJSON *part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "text", prompt);
    cJSON *parts = cJSON_CreateArray();
    cJSON_AddItemToArray(parts, part);
    cJSON *content = cJSON_CreateObject();
    cJSON_AddItemToObject(content, "parts", parts);
    cJSON *contents = cJSON_AddArrayToObject(req, "contents");
    cJSON_AddItemToArray(contents, content);
    cJSON_AddNumberToObject(cJSON_AddObjectToObject(req, "generationConfig"), "temperature", 0.2);
    char *payload = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);

    char url[512], auth[512];
    snprintf(url, sizeof url, "https://generativelanguage.googleapis.com/v1beta/models/%s:generateContent", model);
    snprintf(auth, sizeof auth, "x-goog-api-key: %s", key);
    struct curl_slist *hdrs = curl_slist_append(NULL, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, auth);
    mem_t body = {0};
    CURL *c = curl_easy_init();
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, payload);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, cc_env_long("CC_LLM_TIMEOUT_S", 120));
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L); /* required for libcurl in multi-threaded programs */
    CURLcode cr = curl_easy_perform(c);
    long http = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    curl_easy_cleanup(c);
    curl_slist_free_all(hdrs);
    free(payload);

    int rc = -1;
    if (cr != CURLE_OK) {
        snprintf(err, errn, "network error: %s", curl_easy_strerror(cr));
        rc = 1;
        goto out;
    }
    cJSON *doc = cJSON_Parse(body.data ? body.data : "");
    if (http != 200) {
        cJSON *msg = cJSON_GetObjectItem(cJSON_GetObjectItem(doc, "error"), "message");
        snprintf(err, errn, "LLM API returned HTTP %ld: %s", http, cJSON_IsString(msg) ? msg->valuestring : "no message");
        rc = (http == 429 || http >= 500) ? 1 : -1;
        cJSON_Delete(doc);
        goto out;
    }
    cJSON *cand = cJSON_GetArrayItem(cJSON_GetObjectItem(doc, "candidates"), 0);
    cJSON *ps = cJSON_GetObjectItem(cJSON_GetObjectItem(cand, "content"), "parts");
    size_t total = 0;
    cJSON *p;
    cJSON_ArrayForEach(p, ps) {
        cJSON *tx = cJSON_GetObjectItem(p, "text");
        if (cJSON_IsString(tx)) total += strlen(tx->valuestring);
    }
    if (total == 0) {
        snprintf(err, errn, "LLM response contained no text");
        cJSON_Delete(doc);
        goto out;
    }
    char *text = malloc(total + 1);
    text[0] = '\0';
    cJSON_ArrayForEach(p, ps) {
        cJSON *tx = cJSON_GetObjectItem(p, "text");
        if (cJSON_IsString(tx)) strcat(text, tx->valuestring);
    }
    cJSON_Delete(doc);
    *text_out = text;
    rc = 0;
out:
    free(body.data);
    return rc;
}

/* Copies the section after `tag` up to `next_tag` (or the end), dropping ``` fence lines. */
static char *extract_section(const char *text, const char *tag, const char *next_tag) {
    const char *start = strstr(text, tag);
    if (!start) return NULL;
    start += strlen(tag);
    const char *end = next_tag ? strstr(start, next_tag) : NULL;
    if (!end) end = start + strlen(start);
    char *out = malloc((size_t)(end - start) + 2);
    size_t o = 0;
    for (const char *line = start; line < end;) {
        const char *nl = memchr(line, '\n', (size_t)(end - line));
        const char *stop = nl ? nl : end;
        const char *q = line;
        while (q < stop && (*q == ' ' || *q == '\t')) q++;
        if (!(stop - q >= 3 && strncmp(q, "```", 3) == 0)) {
            memcpy(out + o, line, (size_t)(stop - line));
            o += (size_t)(stop - line);
            out[o++] = '\n';
        }
        line = nl ? nl + 1 : end;
    }
    out[o] = '\0';
    return out;
}

static int copy_stub(const char *stub_dir, const char *dir, const char *name) {
    char src[PATH_MAX], dst[PATH_MAX];
    snprintf(src, sizeof src, "%s/%s", stub_dir, name);
    snprintf(dst, sizeof dst, "%s/%s", dir, name);
    size_t len;
    char *code = cc_read_file(src, &len, 1u << 20);
    if (!code) return -1;
    int rc = cc_write_file(dst, code, len);
    free(code);
    return rc;
}

/* Produces oracle.cpp and gen.cpp in the ticket directory. 0 on success, else err is filled. */
static int generate_reference(const char *dir, char *err, size_t errn) {
    const char *stub = getenv("CC_LLM_STUB_DIR");
    if (stub) { /* offline mode for tests and benchmarks: simulated latency, fixed programs */
        sleep_ms(cc_env_long("CC_LLM_STUB_DELAY_MS", 0));
        if (copy_stub(stub, dir, "oracle.cpp") || copy_stub(stub, dir, "gen.cpp")) {
            snprintf(err, errn, "stub files missing in %s", stub);
            return -1;
        }
        return 0;
    }
    const char *key = getenv("GEMINI_API_KEY");
    if (!key || !*key) {
        snprintf(err, errn, "GEMINI_API_KEY is not set; supply oracle_code and generator_code instead");
        return -1;
    }
    char path[PATH_MAX + 64];
    snprintf(path, sizeof path, "%s/problem.txt", dir);
    char *problem = cc_read_file(path, NULL, 1u << 20);
    if (!problem) {
        snprintf(err, errn, "problem statement missing");
        return -1;
    }
    char *prompt = NULL;
    if (asprintf(&prompt, PROMPT_FMT, problem) < 0) prompt = NULL;
    free(problem);
    if (!prompt) return -1;

    const char *model = cc_env_str("CC_GEMINI_MODEL", "gemini-2.5-flash");
    char *text = NULL;
    int rc = 1;
    for (int attempt = 1; attempt <= MAX_ATTEMPTS && rc == 1; attempt++) {
        rc = gemini_once(key, model, prompt, &text, err, errn);
        if (rc == 1 && attempt < MAX_ATTEMPTS) sleep_ms(1000L << (attempt - 1)); /* 1 s, 2 s backoff */
    }
    free(prompt);
    if (rc != 0) return -1;

    char *oracle = extract_section(text, "[[ORACLE]]", "[[GENERATOR]]");
    char *gen = extract_section(text, "[[GENERATOR]]", NULL);
    free(text);
    int ok = oracle && gen && strstr(oracle, "main") && strstr(gen, "main");
    if (ok) {
        char op[PATH_MAX + 64], gp[PATH_MAX + 64];
        snprintf(op, sizeof op, "%s/oracle.cpp", dir);
        snprintf(gp, sizeof gp, "%s/gen.cpp", dir);
        ok = cc_write_file(op, oracle, strlen(oracle)) == 0 && cc_write_file(gp, gen, strlen(gen)) == 0;
    } else {
        snprintf(err, errn, "LLM reply did not contain [[ORACLE]] and [[GENERATOR]] programs");
    }
    free(oracle);
    free(gen);
    return ok ? 0 : -1;
}

void *cc_ai_worker(void *arg) {
    cc_server_t *s = arg;
    char msg[CC_MQ_MSGSIZE];
    for (;;) {
        ssize_t n = mq_receive(s->q_ai, msg, sizeof msg, NULL); /* blocks until a task arrives */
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
        cc_job_t *job = cc_jt_acquire(&s->jobs, task.ticket);
        if (!job) continue;

        cc_jt_set_state(job, ST_GENERATING);
        char dir[PATH_MAX], err[512] = "";
        cc_ticket_path(dir, sizeof dir, task.ticket, NULL);
        uint64_t t0 = cc_now_us();
        if (generate_reference(dir, err, sizeof err) != 0) {
            cc_log(WHO, "%s LLM_ERROR: %s", task.ticket, err);
            cc_jt_publish(job, ST_LLM_ERROR, cc_simple_result(task.ticket, ST_LLM_ERROR, err));
            cc_discard_ticket_dir(task.ticket);
        } else {
            cc_log(WHO, "%s reference generated in %llu ms", task.ticket, (unsigned long long)((cc_now_us() - t0) / 1000));
            cc_jt_set_state(job, ST_QUEUED);
            task.flags |= CC_TASK_HAS_REFERENCE;
            /* Blocking send: if the execution queue is full, this AI thread waits (backpressure). */
            while (mq_send(s->q_exec, (const char *)&task, sizeof task, 0) != 0 && errno == EINTR) {}
        }
        cc_jt_release(job);
    }
    return NULL;
}
