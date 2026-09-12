"""Regression cases: each is a (candidate, oracle, generator) triple with the verdict a correct
judge must return. Generators read a seed from stdin and fall back to std::random_device when
stdin is empty, so the same sources also run on the old fork+exec engine for comparison."""

GEN_AB = r'''#include <iostream>
#include <random>
int main() {
    unsigned long long s;
    if (!(std::cin >> s)) s = std::random_device{}();
    std::mt19937_64 g(s);
    std::uniform_int_distribution<long long> d(1, 1000000);
    long long a = d(g), b = d(g);
    std::cout << a << " " << b << "\n";
}
'''

ORACLE_AB = r'''#include <iostream>
int main() { long long a, b; std::cin >> a >> b; std::cout << a + b << "\n"; }
'''


def cand_ab(body, headers=""):
    return ("#include <iostream>\n#include <vector>\n#include <stdexcept>\n#include <thread>\n#include <chrono>\n"
            + headers + "int main() { long long a, b; std::cin >> a >> b; " + body + " }\n")


GEN_CONST = r'''#include <iostream>
int main() { std::cout << %d << "\n"; }
'''

PRINT_1_TO_N = r'''#include <cstdio>
int main() { int n; if (scanf("%d", &n) != 1) return 0; for (int i = 1; i <= n; i++) printf("%d\n", i); }
'''

GEN_BIG_INPUT = r'''#include <cstdio>
#include <iostream>
#include <random>
int main() {
    unsigned long long s;
    if (!(std::cin >> s)) s = std::random_device{}();
    std::mt19937_64 g(s);
    std::uniform_int_distribution<long long> d(-1000000000LL, 1000000000LL);
    int n = 100000;
    printf("%d\n", n);
    for (int i = 0; i < n; i++) printf("%lld ", d(g));
    printf("\n");
}
'''

SUM_N = r'''#include <iostream>
int main() { int n; std::cin >> n; long long s = 0, x; for (int i = 0; i < n && (std::cin >> x); i++) s += x; std::cout << s << "\n"; }
'''

GEN_DIV = r'''#include <iostream>
#include <random>
int main() {
    unsigned long long s;
    if (!(std::cin >> s)) s = std::random_device{}();
    std::mt19937_64 g(s);
    std::uniform_int_distribution<int> d(1, 1000);
    std::cout << d(g) << " " << d(g) << "\n";
}
'''


def div_program(precision):
    return ("#include <iostream>\n#include <iomanip>\nint main() { double a, b; std::cin >> a >> b; "
            "std::cout << std::fixed << std::setprecision(%d) << a / b << \"\\n\"; }\n" % precision)


CASES = [
    # --- plain verdicts ---
    dict(name="accepted", expect="ACCEPTED", tests=10000,
         candidate=ORACLE_AB, oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="wrong-answer-every-7th", expect="WRONG_ANSWER", tests=10000,
         candidate=cand_ab('std::cout << (a % 7 == 0 ? a + b + 1 : a + b) << "\\n";'), oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="bug-1-in-1000-inputs", expect="WRONG_ANSWER", tests=10000,
         note="P(detect) = 1-(0.999)^n: 9.5% with 100 tests, 99.995% with 10,000",
         candidate=cand_ab('std::cout << (a % 1000 == 0 ? a + b + 1 : a + b) << "\\n";'), oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="compile-error", expect="COMPILE_ERROR", tests=10,
         candidate="int main( {", oracle=ORACLE_AB, generator=GEN_AB),

    # --- token comparator ---
    dict(name="trailing-space", expect="ACCEPTED", tests=1000,
         candidate=cand_ab('std::cout << a + b << " \\n";'), oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="no-trailing-newline", expect="ACCEPTED", tests=1000,
         candidate=cand_ab('std::cout << a + b;'), oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="float-within-tolerance", expect="ACCEPTED", tests=1000, float_tolerance=1e-6,
         candidate=div_program(7), oracle=div_program(9), generator=GEN_DIV),
    dict(name="float-exact-mode", expect="WRONG_ANSWER", tests=1000, float_tolerance=0,
         candidate=div_program(7), oracle=div_program(9), generator=GEN_DIV),

    # --- signal monitor ---
    dict(name="infinite-loop", expect="TIME_LIMIT", tests=10,
         candidate=cand_ab('volatile unsigned long x = 0; while (true) x++;'), oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="sleeps-forever", expect="TIME_LIMIT", tests=10,
         candidate=cand_ab('std::this_thread::sleep_for(std::chrono::hours(1));'), oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="out-of-bounds-read", expect="RUNTIME_ERROR", tests=10,
         note="a null-pointer write was tried first: g++ -O2 deleted it as undefined behaviour, so the program exited 0",
         candidate=cand_ab('std::vector<int> v(10); std::cout << v[a * 100000000LL] + b << "\\n";'),
         oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="uncaught-exception", expect="RUNTIME_ERROR", tests=10,
         candidate=cand_ab('throw std::runtime_error("boom");'), oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="correct-output-exit-code-1", expect="RUNTIME_ERROR", tests=100,
         candidate=cand_ab('std::cout << a + b << "\\n"; return 1;'), oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="memory-bomb", expect="MEMORY_LIMIT", tests=10,
         candidate=cand_ab('std::vector<long long> v(1000000000LL, 1); std::cout << a + b + v[0] - 1 << "\\n";'),
         oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="output-flood", expect="OUTPUT_LIMIT", tests=10,
         candidate=cand_ab('for (;;) std::cout << "1111111111111111111111111111111\\n";'), oracle=ORACLE_AB, generator=GEN_AB),

    # --- reference failures are not blamed on the candidate ---
    dict(name="oracle-too-slow", expect="REFERENCE_ERROR", tests=10,
         candidate=ORACLE_AB, oracle=cand_ab('std::this_thread::sleep_for(std::chrono::seconds(3)); std::cout << a + b << "\\n";'),
         generator=GEN_AB),
    dict(name="generator-crash", expect="REFERENCE_ERROR", tests=10,
         candidate=ORACLE_AB, oracle=ORACLE_AB, generator="#include <cstdlib>\nint main() { std::abort(); }\n"),
    dict(name="oracle-compile-error", expect="REFERENCE_ERROR", tests=10,
         candidate=ORACLE_AB, oracle="int main() { return }", generator=GEN_AB),

    # --- IPC and buffering ---
    dict(name="input-100000-values", expect="ACCEPTED", tests=50,
         candidate=SUM_N, oracle=SUM_N, generator=GEN_BIG_INPUT),
    dict(name="output-200000-lines", expect="ACCEPTED", tests=50,
         candidate=PRINT_1_TO_N, oracle=PRINT_1_TO_N, generator=GEN_CONST % 200000),
    dict(name="70kb-output-wrong-last-line", expect="WRONG_ANSWER", tests=5,
         candidate=PRINT_1_TO_N.replace('for (int i = 1; i <= n; i++) printf("%d\\n", i);',
                                        'for (int i = 1; i < n; i++) printf("%d\\n", i); printf("99999\\n");'),
         oracle=PRINT_1_TO_N, generator=GEN_CONST % 13500),
    dict(name="stderr-debug-noise", expect="ACCEPTED", tests=1000,
         candidate=cand_ab('for (int i = 0; i < 2000; i++) std::cerr << "debug " << i << "\\n"; std::cout << a + b << "\\n";'),
         oracle=ORACLE_AB, generator=GEN_AB),

    # --- fork-server semantics ---
    dict(name="reads-until-eof", expect="ACCEPTED", tests=2000,
         candidate="#include <iostream>\nint main() { long long x, s = 0; while (std::cin >> x) s += x; std::cout << s << \"\\n\"; }\n",
         oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="global-state-fresh-per-test", expect="ACCEPTED", tests=2000,
         note="fails under a loop-in-one-process design: the counter would leak between tests",
         candidate="#include <iostream>\nint runs = 0;\nint main() { ++runs; long long a, b; std::cin >> a >> b; std::cout << a + b + (runs - 1) << \"\\n\"; }\n",
         oracle=ORACLE_AB, generator=GEN_AB),
    dict(name="time-seeded-generator", expect="ACCEPTED", tests=2000, max_distinct_inputs=50,
         note="ignores the seed; the result must expose how few distinct inputs were tested",
         candidate=ORACLE_AB, oracle=ORACLE_AB,
         generator="#include <cstdio>\n#include <cstdlib>\n#include <ctime>\nint main() { srand(time(0)); printf(\"%d %d\\n\", rand() % 1000000 + 1, rand() % 1000000 + 1); }\n"),
]
