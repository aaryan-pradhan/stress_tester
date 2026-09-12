#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "compare.h"

static int eq(const char *expected, const char *got, double tol) {
    cc_cmp_result_t r;
    return cc_compare_tokens(expected, strlen(expected), got, strlen(got), tol, &r);
}

int main(void) {
    /* whitespace never decides a verdict */
    assert(eq("3\n", "3", 0));
    assert(eq("3", "3 \n", 0));
    assert(eq("1 2 3\n", "1\n2\n3   \n\n", 0));
    assert(eq("", "  \n\t", 0));
    assert(eq("a\r\nb\r\n", "a b", 0));

    /* content always does */
    assert(!eq("3", "4", 0));
    assert(!eq("1 2", "1 2 3", 0));
    assert(!eq("1 2 3", "1 2", 0));
    assert(!eq("yes", "YES", 0));
    assert(!eq("12", "1 2", 0));

    /* reals: exact unless a tolerance is requested */
    assert(!eq("0.3333333", "0.3333334", 0));
    assert(eq("0.333333333", "0.3333333", 1e-6));
    assert(!eq("0.33", "0.34", 1e-6));
    assert(eq("1e9", "1000000000.0000001", 1e-6));
    assert(eq("2000000000.5", "2000000001.0", 1e-6)); /* relative error 2.5e-10 */

    /* integers never get rounded into a match, even with a tolerance */
    assert(!eq("1000000000000000001", "1000000000000000000", 1e-6));
    assert(!eq("7", "8", 0.5));
    assert(eq("nan", "nan", 1e-6)); /* identical bytes still match */
    assert(!eq("inf", "1e308", 1e-6));

    cc_cmp_result_t r;
    cc_compare_tokens("a b c", 5, "a x c", 5, 0, &r);
    assert(!r.equal && r.token_index == 2 && r.got_len == 1 && r.got[0] == 'x' && r.expected[0] == 'b');
    cc_compare_tokens("a b", 3, "a", 1, 0, &r);
    assert(!r.equal && r.token_index == 2 && r.got == NULL && r.expected[0] == 'b');

    puts("test_compare: all passed");
    return 0;
}
