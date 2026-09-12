/* Protocol between an execution worker and one persistent fork-server process.
 *
 * The worker spawns each compiled binary (generator, oracle, candidate) once with
 * LD_PRELOAD=libccfs.so. The preloaded constructor turns the process into a fork server before
 * main() runs: for every test it forks a fresh child, which returns from the constructor and runs
 * the program's static initialisers and main() with that test's stdin and stdout.
 *
 * Two unidirectional pipes per fork server:
 *   request  (worker -> server, fd 3): uint32_t length in host byte order, then that many bytes of stdin
 *   response (server -> worker, fd 4): "---READY-<nonce>---\n" once at start-up, then for every test
 *       the child's stdout bytes followed by the trailer
 *       "---EOF-<nonce>--- <wait_status> <timed_out> <cpu_us> <wall_us> <maxrss_kb> <bad_alloc>\n"
 * The nonce is 16 random hex digits chosen per job, so a program can't forge the delimiter. */
#ifndef CC_FSPROTO_H
#define CC_FSPROTO_H

#include <stdint.h>

#define CC_FS_REQ_FD  3
#define CC_FS_RESP_FD 4

#define CC_FS_ENV_NONCE "CC_FS_NONCE"
#define CC_FS_ENV_TL_MS "CC_FS_TL_MS" /* per-test CPU time limit */
#define CC_FS_ENV_ML_MB "CC_FS_ML_MB" /* RLIMIT_AS */
#define CC_FS_ENV_OL_MB "CC_FS_OL_MB" /* RLIMIT_FSIZE on the stdout memfd */

#define CC_FS_NONCE_LEN 16
#define CC_FS_WALL_FACTOR 2     /* wall-clock backstop = factor * TL + slack, for sleeping programs */
#define CC_FS_WALL_SLACK_MS 200

typedef struct {
    int      wait_status; /* raw status from wait4(); -1 if fork failed */
    int      timed_out;   /* killed with SIGKILL by the wall-clock backstop */
    int      bad_alloc;   /* stderr mentioned std::bad_alloc */
    uint64_t cpu_us;      /* user + system CPU time of the child */
    uint64_t wall_us;
    uint64_t maxrss_kb;
} cc_run_result_t;

#endif
