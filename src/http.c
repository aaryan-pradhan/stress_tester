#define _GNU_SOURCE
#include "http.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define HEADER_MAX 16384

static const char *reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default:  return "Unknown";
    }
}

static int recv_some(int fd, char *buf, size_t n) {
    for (;;) {
        ssize_t r = recv(fd, buf, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return -2; /* SO_RCVTIMEO expired */
        return (int)r;
    }
}

int cc_http_read(int fd, cc_http_req_t *req, size_t max_body) {
    memset(req, 0, sizeof *req);
    char head[HEADER_MAX + 1];
    size_t len = 0;
    char *end = NULL;
    while (!end) {
        if (len == HEADER_MAX) return 431;
        int r = recv_some(fd, head + len, HEADER_MAX - len);
        if (r == -2) return 408;
        if (r <= 0) return 400;
        len += (size_t)r;
        head[len] = '\0';
        end = strstr(head, "\r\n\r\n");
    }
    size_t header_len = (size_t)(end - head) + 4;

    char version[16];
    if (sscanf(head, "%7s %511s %15s", req->method, req->path, version) != 3) return 400;

    size_t content_length = 0;
    for (char *line = strstr(head, "\r\n"); line && line < end; line = strstr(line + 2, "\r\n")) {
        if (strncasecmp(line + 2, "Content-Length:", 15) == 0) {
            char *num = line + 17, *stop;
            unsigned long long v = strtoull(num, &stop, 10);
            if (stop == num) return 400;
            content_length = (size_t)v;
        }
    }
    if (content_length > max_body) return 413;
    if (content_length == 0) return 0;

    req->body = malloc(content_length + 1);
    if (!req->body) return 413;
    size_t have = len - header_len;
    if (have > content_length) have = content_length;
    memcpy(req->body, head + header_len, have);
    while (have < content_length) {
        int r = recv_some(fd, req->body + have, content_length - have);
        if (r == -2) return 408;
        if (r <= 0) return 400;
        have += (size_t)r;
    }
    req->body[content_length] = '\0';
    req->body_len = content_length;
    return 0;
}

void cc_http_free(cc_http_req_t *req) {
    free(req->body);
    req->body = NULL;
}

static int send_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

int cc_http_respond(int fd, int status, const char *content_type, const char *body, size_t len) {
    char head[512];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                     status, reason(status), content_type, len);
    if (send_all(fd, head, (size_t)n) != 0) return -1;
    return len ? send_all(fd, body, len) : 0;
}

int cc_http_json(int fd, int status, const char *json) {
    return cc_http_respond(fd, status, "application/json", json, strlen(json));
}
