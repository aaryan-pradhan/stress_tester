#include "compare.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int next_token(const char *s, size_t n, size_t *pos, const char **tok, size_t *len) {
    size_t i = *pos;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i >= n) {
        *pos = i;
        return 0;
    }
    size_t start = i;
    while (i < n && !isspace((unsigned char)s[i])) i++;
    *tok = s + start;
    *len = i - start;
    *pos = i;
    return 1;
}

/* Accepts decimal and scientific notation only (no "nan", "inf" or hex). */
static int parse_real(const char *t, size_t len, double *value, int *is_integer) {
    char buf[128];
    if (len == 0 || len >= sizeof buf) return 0;
    int has_digit = 0, looks_real = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)t[i];
        if (isdigit(c)) has_digit = 1;
        else if (c == '.' || c == 'e' || c == 'E') looks_real = 1;
        else if (c != '-' && c != '+') return 0;
    }
    if (!has_digit) return 0;
    memcpy(buf, t, len);
    buf[len] = '\0';
    char *end;
    double d = strtod(buf, &end);
    if (*end != '\0' || !isfinite(d)) return 0;
    *value = d;
    *is_integer = !looks_real;
    return 1;
}

static int tokens_match(const char *a, size_t alen, const char *b, size_t blen, double tolerance) {
    if (alen == blen && memcmp(a, b, alen) == 0) return 1;
    if (tolerance <= 0) return 0;
    double x, y;
    int xi, yi;
    if (!parse_real(a, alen, &x, &xi) || !parse_real(b, blen, &y, &yi)) return 0;
    if (xi && yi) return 0;
    double diff = fabs(x - y);
    return diff <= tolerance || diff <= tolerance * fabs(x);
}

int cc_compare_tokens(const char *expected, size_t expected_len, const char *got, size_t got_len,
                      double tolerance, cc_cmp_result_t *out) {
    size_t pe = 0, pg = 0, index = 0;
    memset(out, 0, sizeof *out);
    for (;;) {
        const char *te = NULL, *tg = NULL;
        size_t le = 0, lg = 0;
        int he = next_token(expected, expected_len, &pe, &te, &le);
        int hg = next_token(got, got_len, &pg, &tg, &lg);
        index++;
        if (!he && !hg) {
            out->equal = 1;
            return 1;
        }
        if (!he || !hg || !tokens_match(te, le, tg, lg, tolerance)) {
            out->equal = 0;
            out->token_index = index;
            out->expected = he ? te : NULL;
            out->expected_len = le;
            out->got = hg ? tg : NULL;
            out->got_len = lg;
            return 0;
        }
    }
}
