/* Whitespace-agnostic token comparator. */
#ifndef CC_COMPARE_H
#define CC_COMPARE_H

#include <stddef.h>

typedef struct {
    int         equal;
    size_t      token_index;  /* 1-based index of the first differing token; 0 when equal */
    const char *expected;     /* the differing tokens (NULL when that side ran out of tokens) */
    size_t      expected_len;
    const char *got;
    size_t      got_len;
} cc_cmp_result_t;

/* Splits both outputs on any whitespace and compares token by token. Tokens that are equal byte
 * for byte match. When tolerance > 0, two tokens that both parse as real numbers (and are not both
 * integers) also match if |a - b| <= tolerance or |a - b| <= tolerance * |a|. Integers always
 * compare exactly, so 64-bit answers can't be rounded into a false match. Returns out->equal. */
int cc_compare_tokens(const char *expected, size_t expected_len, const char *got, size_t got_len,
                      double tolerance, cc_cmp_result_t *out);

#endif
