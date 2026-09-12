/* Minimal HTTP/1.1 for the master thread: one request per connection, then Connection: close. */
#ifndef CC_HTTP_H
#define CC_HTTP_H

#include <stddef.h>

typedef struct {
    char   method[8];
    char   path[512];
    char  *body; /* NUL-terminated, malloc'd; NULL when there is no body */
    size_t body_len;
} cc_http_req_t;

/* Reads one request from a blocking socket (SO_RCVTIMEO bounds each read).
 * Returns 0 on success, otherwise the HTTP status to reply with (400, 408, 413, 431). */
int  cc_http_read(int fd, cc_http_req_t *req, size_t max_body);
void cc_http_free(cc_http_req_t *req);
int  cc_http_respond(int fd, int status, const char *content_type, const char *body, size_t len);
int  cc_http_json(int fd, int status, const char *json);

#endif
