/*
 * ramstress - Aggressive userspace RAM stability tester for Linux
 *
 * Tests: Walking Bits, Random, Checkerboard, Address XOR, Inversion,
 *        Modulo-X, Row Hammer, Bit-Fade, Stride, RowCross, SeqStorm, TwoLane
 *
 * Build: gcc -O2 -march=native -o ramstress ramstress.c -lpthread -lm
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <math.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <immintrin.h>

/* -------------------------------------------------------------------------
 * Configuration / Defaults
 * ---------------------------------------------------------------------- */
#define DEFAULT_MEM_PERCENT     90
#define DEFAULT_THREADS         0
#define DEFAULT_PASSES          2
#define DEFAULT_TEST_SECS       300
#define MAX_ERRORS              1024
#define HAMMER_REPS             500000
#define MODULO_X                20
#define CACHE_LINE              64
#define DRAM_ROW                4096    /* assumed DRAM row size in bytes   */

/* -------------------------------------------------------------------------
 * ANSI colours
 * ---------------------------------------------------------------------- */
#define COL_RESET   "\033[0m"
#define COL_RED     "\033[1;31m"
#define COL_GREEN   "\033[1;32m"
#define COL_YELLOW  "\033[1;33m"
#define COL_CYAN    "\033[1;36m"
#define COL_BOLD    "\033[1m"

/* -------------------------------------------------------------------------
 * Data structures
 * ---------------------------------------------------------------------- */
typedef struct {
    uint64_t    address_offset;
    uint64_t    expected;
    uint64_t    actual;
    const char *test_name;
    int         thread_id;
} Error;

typedef struct {
    uint8_t  *buf;
    size_t    size;
    int       thread_id;
    int       cpu_id;
    uint64_t  errors;
    uint64_t  seed;
    struct timespec deadline;
    int       use_deadline;
} ThreadCtx;

/* Global state */
static volatile int    g_stop       = 0;
static uint64_t        g_errors     = 0;
static pthread_mutex_t g_mutex      = PTHREAD_MUTEX_INITIALIZER;
static Error           g_errlog[MAX_ERRORS];
static unsigned        g_errlog_idx = 0;
static int             g_passes     = DEFAULT_PASSES;
static int             g_test_secs  = DEFAULT_TEST_SECS;
static FILE           *g_logfile    = NULL;
static const char     *g_logpath    = "ramstress_errors.log";
static volatile uint64_t g_iter_done  = 0;
static volatile uint64_t g_iter_total = 0;

/* -------------------------------------------------------------------------
 * Time helpers
 * ---------------------------------------------------------------------- */
static double now_secs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int deadline_passed(const struct timespec *dl)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec > dl->tv_sec) ||
           (now.tv_sec == dl->tv_sec && now.tv_nsec >= dl->tv_nsec);
}

static void make_deadline(struct timespec *dl, int seconds)
{
    clock_gettime(CLOCK_MONOTONIC, dl);
    dl->tv_sec += seconds;
}

/* -------------------------------------------------------------------------
 * Helpers
 * ---------------------------------------------------------------------- */
static uint64_t xorshift64(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void log_error(int tid, const char *name, uint64_t off,
                      uint64_t exp, uint64_t got)
{
    pthread_mutex_lock(&g_mutex);
    g_errors++;

    if (g_errlog_idx < MAX_ERRORS) {
        g_errlog[g_errlog_idx].address_offset = off;
        g_errlog[g_errlog_idx].expected       = exp;
        g_errlog[g_errlog_idx].actual         = got;
        g_errlog[g_errlog_idx].test_name      = name;
        g_errlog[g_errlog_idx].thread_id      = tid;
        g_errlog_idx++;
    }

    if (g_logfile) {
        fprintf(g_logfile,
                "ERROR  T%-2d  %-12s  offset=0x%016" PRIx64
                "  exp=0x%016" PRIx64 "  got=0x%016" PRIx64 "\n",
                tid, name, off, exp, got);
        fflush(g_logfile);
    }

    if (!g_stop) {
        fprintf(stderr,
                "\n\033[1;31m"
                "[FAIL] First error detected! Stopping all threads.\n"
                "       Test   : %s\n"
                "       Thread : %d\n"
                "       Offset : 0x%016" PRIx64 "\n"
                "       Expect : 0x%016" PRIx64 "\n"
                "       Got    : 0x%016" PRIx64 "\n"
                "       Log    : %s\n"
                "\033[0m",
                name, tid, off, exp, got, g_logpath);
        g_stop = 1;
    }

    pthread_mutex_unlock(&g_mutex);
}

static void flush_buffer(const uint8_t *buf, size_t size)
{
    for (size_t i = 0; i < size; i += CACHE_LINE)
        _mm_clflush(buf + i);
    _mm_mfence();
}

/* -------------------------------------------------------------------------
 * Progress display
 * ---------------------------------------------------------------------- */
static void print_progress(int pass, int total_passes, const char *test,
                            double elapsed, double total_secs)
{
    int pct = (total_secs > 0) ? (int)(elapsed / total_secs * 100.0) : 0;
    if (pct > 100) pct = 100;
    int bar = pct / 5;
    int remaining = (int)(total_secs - elapsed);
    if (remaining < 0) remaining = 0;

    printf("\r  Pass %d/%d  [", pass, total_passes);
    for (int i = 0; i < 20; i++) putchar(i < bar ? '#' : '.');
    printf("] %3d%%  %-10s  %3ds left  Errors: %s%"PRIu64"%s   ",
           pct, test, remaining,
           g_errors ? COL_RED : COL_GREEN, g_errors, COL_RESET);
    fflush(stdout);
}

/* =========================================================================
 * TEST FUNCTIONS
 * ========================================================================= */

/* --- 0. Walking Bit ------------------------------------------------------- */
static uint64_t test_walking_bit(ThreadCtx *ctx)
{
    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    n = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    do {
        for (int invert = 0; invert < 2 && !g_stop; invert++) {
            for (int bit = 0; bit < 64 && !g_stop; bit++) {
                uint64_t pat = (uint64_t)1 << bit;
                if (invert) pat = ~pat;
                for (size_t i = 0; i < n; i++) p[i] = pat;
                flush_buffer(ctx->buf, ctx->size);
                for (size_t i = 0; i < n && !g_stop; i++) {
                    if (p[i] != pat) {
                        log_error(ctx->thread_id, "WalkBit",
                                  i*8, pat, p[i]);
                        err++;
                    }
                }
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 1. Random ------------------------------------------------------------ */
static uint64_t test_random(ThreadCtx *ctx)
{
    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    n = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x9E3779B97F4A7C15ULL)
                                  ^ ((uint64_t)ctx->thread_id << 48);
        uint64_t s = seed;
        for (size_t i = 0; i < n; i++) p[i] = xorshift64(&s);
        flush_buffer(ctx->buf, ctx->size);
        s = seed;
        for (size_t i = 0; i < n && !g_stop; i++) {
            uint64_t exp = xorshift64(&s);
            if (p[i] != exp) {
                log_error(ctx->thread_id, "Random", i*8, exp, p[i]);
                err++;
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 2. Checkerboard ------------------------------------------------------ */
static uint64_t test_checkerboard(ThreadCtx *ctx)
{
    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    n = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    do {
        int flip = (int)(iter & 1);
        uint64_t pats[2] = { 0xAAAAAAAAAAAAAAAAULL, 0x5555555555555555ULL };
        for (int ph = 0; ph < 2 && !g_stop; ph++) {
            uint64_t a = pats[(ph+flip)&1], b = pats[(ph+flip+1)&1];
            for (size_t i = 0; i < n; i++) p[i] = (i&1) ? b : a;
            flush_buffer(ctx->buf, ctx->size);
            for (size_t i = 0; i < n && !g_stop; i++) {
                uint64_t exp = (i&1) ? b : a;
                if (p[i] != exp) {
                    log_error(ctx->thread_id, "Checker", i*8, exp, p[i]);
                    err++;
                }
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 3. Address XOR ------------------------------------------------------- */
static uint64_t test_address_xor(ThreadCtx *ctx)
{
    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    n = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    do {
        uint64_t key = 0xDEADBEEFCAFEBABEULL
                       ^ (iter * 0x517CC1B727220A95ULL)
                       ^ ((uint64_t)ctx->thread_id * 0xBEEF000000000000ULL);
        for (size_t i = 0; i < n; i++) p[i] = (i*8) ^ key;
        flush_buffer(ctx->buf, ctx->size);
        for (size_t i = 0; i < n && !g_stop; i++) {
            uint64_t exp = (i*8) ^ key;
            if (p[i] != exp) {
                log_error(ctx->thread_id, "AddrXOR", i*8, exp, p[i]);
                err++;
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 4. Inversion --------------------------------------------------------- */
static uint64_t test_inversion(ThreadCtx *ctx)
{
    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    n = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xC0FFEE00DEADBEEFULL)
                                  ^ ((uint64_t)ctx->thread_id << 32);
        uint64_t s = seed;
        for (size_t i = 0; i < n; i++) p[i] = xorshift64(&s);
        flush_buffer(ctx->buf, ctx->size);
        for (size_t i = 0; i < n; i++) p[i] = ~p[i];
        flush_buffer(ctx->buf, ctx->size);
        s = seed;
        for (size_t i = 0; i < n && !g_stop; i++) {
            uint64_t exp = ~xorshift64(&s);
            if (p[i] != exp) {
                log_error(ctx->thread_id, "Invert", i*8, exp, p[i]);
                err++;
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 5. Modulo-X ---------------------------------------------------------- */
static uint64_t test_modulo(ThreadCtx *ctx)
{
    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    n = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    do {
        size_t   off = iter % MODULO_X;
        uint64_t A   = 0xFFFFFFFFFFFFFFFFULL;
        uint64_t B   = 0x0000000000000000ULL;
        for (size_t i = 0; i < n; i++)
            p[i] = ((i+off) % MODULO_X == 0) ? A : B;
        flush_buffer(ctx->buf, ctx->size);
        for (size_t i = 0; i < n && !g_stop; i++) {
            uint64_t exp = ((i+off) % MODULO_X == 0) ? A : B;
            if (p[i] != exp) {
                log_error(ctx->thread_id, "Modulo", i*8, exp, p[i]);
                err++;
            }
        }
        for (size_t i = 0; i < n; i++)
            p[i] = ((i+off) % MODULO_X == 0) ? B : A;
        flush_buffer(ctx->buf, ctx->size);
        for (size_t i = 0; i < n && !g_stop; i++) {
            uint64_t exp = ((i+off) % MODULO_X == 0) ? B : A;
            if (p[i] != exp) {
                log_error(ctx->thread_id, "ModuloInv", i*8, exp, p[i]);
                err++;
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 6. Row Hammer -------------------------------------------------------- */
static uint64_t test_rowhammer(ThreadCtx *ctx)
{
    size_t   rows = ctx->size / DRAM_ROW;
    uint64_t err  = 0, iter = 0;

    if (rows < 3) { ctx->errors += err; return err; }

    do {
        size_t start = (iter * 3) % (rows - 2);
        for (size_t r = start; r + 2 < rows && !g_stop; r++) {
            volatile uint64_t *agg1 = (uint64_t *)(ctx->buf + r       * DRAM_ROW);
            volatile uint64_t *vict = (uint64_t *)(ctx->buf + (r+1)   * DRAM_ROW);
            volatile uint64_t *agg2 = (uint64_t *)(ctx->buf + (r+2)   * DRAM_ROW);
            size_t words = DRAM_ROW / sizeof(uint64_t);

            for (size_t i = 0; i < words; i++) vict[i] = 0xFFFFFFFFFFFFFFFFULL;
            _mm_mfence();
            for (int h = 0; h < HAMMER_REPS; h++) {
                _mm_clflush((void*)agg1);
                _mm_clflush((void*)agg2);
                _mm_mfence();
                (void)*agg1; (void)*agg2;
                _mm_mfence();
            }
            for (size_t i = 0; i < words && !g_stop; i++) {
                if (vict[i] != 0xFFFFFFFFFFFFFFFFULL) {
                    log_error(ctx->thread_id, "Hammer",
                              (uint64_t)((uint8_t*)vict - ctx->buf) + i*8,
                              0xFFFFFFFFFFFFFFFFULL, vict[i]);
                    err++;
                }
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 7. Bit-Fade ---------------------------------------------------------- */
static uint64_t test_bitfade(ThreadCtx *ctx)
{
    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    n = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 200000000L };

    do {
        uint64_t fill = (iter & 1) ? 0ULL : 0xFFFFFFFFFFFFFFFFULL;
        memset(ctx->buf, (iter & 1) ? 0x00 : 0xFF, ctx->size);
        flush_buffer(ctx->buf, ctx->size);
        nanosleep(&ts, NULL);
        for (size_t i = 0; i < n && !g_stop; i++) {
            if (p[i] != fill) {
                log_error(ctx->thread_id, "BitFade", i*8, fill, p[i]);
                err++;
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 8. Stride Access -----------------------------------------------------
 * Stresst IMC-Prefetcher und Command-Scheduling unter nicht-linearem
 * Zugriffsmuster. Variiert Stride zwischen Iterationen (64/128/256/512B).
 * Deckt tRCD/tRP-Fehler auf die bei sequentiellem Zugriff verborgen bleiben.
 * ---------------------------------------------------------------------- */
static uint64_t test_stride(ThreadCtx *ctx)
{
    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    n = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* stride sizes in uint64_t words: 8B, 16B, 32B, 64B, 128B, 256B, 512B */
    static const size_t strides[] = { 1, 2, 4, 8, 16, 32, 64 };
    const int nstrides = (int)(sizeof(strides)/sizeof(strides[0]));

    do {
        size_t   stride = strides[iter % nstrides];
        uint64_t key    = ctx->seed ^ (iter * 0xABCDEF0123456789ULL);

        /* Write with stride */
        for (size_t i = 0; i < n; i += stride)
            p[i] = (uint64_t)i ^ key;
        flush_buffer(ctx->buf, ctx->size);

        /* Read back with same stride */
        for (size_t i = 0; i < n && !g_stop; i += stride) {
            uint64_t exp = (uint64_t)i ^ key;
            if (p[i] != exp) {
                log_error(ctx->thread_id, "Stride", i*8, exp, p[i]);
                err++;
            }
        }

        /* Reverse-stride read (forces different row activation order) */
        if (!g_stop) {
            size_t last = ((n-1) / stride) * stride;
            for (size_t i = last; i < n && !g_stop; i -= stride) {
                uint64_t exp = (uint64_t)i ^ key;
                if (p[i] != exp) {
                    log_error(ctx->thread_id, "StrideRev", i*8, exp, p[i]);
                    err++;
                }
                if (i < stride) break;
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 9. Row Cross ---------------------------------------------------------
 * Schreibt in Row A, liest sofort aus Row B — maximiert Row-Aktivierungen
 * (tRAS, tRC, tRRD). Wechselt Pattern und Abstände zwischen Iterationen.
 * Besonders effektiv bei engen tRRD_S/tRRD_L Timings.
 * ---------------------------------------------------------------------- */
static uint64_t test_rowcross(ThreadCtx *ctx)
{
    size_t    rows = ctx->size / DRAM_ROW;
    uint64_t  err  = 0, iter = 0;

    if (rows < 4) { ctx->errors += err; return err; }

    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    words_per_row = DRAM_ROW / sizeof(uint64_t);

    do {
        /* Wähle Abstände: 1, 2, 4 Rows zwischen Write- und Read-Row */
        size_t gap = (size_t[]){1, 2, 4, 8}[iter % 4];
        if (gap >= rows) gap = 1;

        uint64_t seed = ctx->seed ^ (iter * 0xFEDCBA9876543210ULL);

        /* Phase 1: Write even rows, immediately read odd rows
         * → zwingt den IMC zu häufigen Row-Precharge/Activate-Zyklen */
        for (size_t r = 0; r + gap < rows && !g_stop; r += 2) {
            uint64_t *wr = p + r       * words_per_row;
            uint64_t *rd = p + (r+gap) * words_per_row;
            uint64_t  pat = seed ^ ((uint64_t)r * 0x1234567890ABCDEFULL);

            /* Write row r */
            for (size_t i = 0; i < words_per_row; i++)
                wr[i] = pat ^ (uint64_t)i;
            _mm_mfence();

            /* Immediately activate different row (forces precharge of r) */
            _mm_clflush((void*)rd);
            _mm_mfence();
            (void)rd[0];
            _mm_mfence();
        }
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 2: Verify what was written */
        for (size_t r = 0; r + gap < rows && !g_stop; r += 2) {
            uint64_t *wr  = p + r * words_per_row;
            uint64_t  pat = seed ^ ((uint64_t)r * 0x1234567890ABCDEFULL);
            for (size_t i = 0; i < words_per_row && !g_stop; i++) {
                uint64_t exp = pat ^ (uint64_t)i;
                if (wr[i] != exp) {
                    log_error(ctx->thread_id, "RowCross",
                              (uint64_t)(r * words_per_row + i) * 8,
                              exp, wr[i]);
                    err++;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 10. Sequential Storm -------------------------------------------------
 * Non-temporal stores (bypass cache) gefolgt von normalen Reads.
 * Maximaler Durchsatzdruck auf den IMC — stresst tRFC, tREFI und den
 * Write-Buffer des IMC. NT-Stores zwingen alle Daten sofort ins DRAM.
 * ---------------------------------------------------------------------- */
static uint64_t test_seqstorm(ThreadCtx *ctx)
{
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t *p   = (uint64_t *)ctx->buf;
    uint64_t  err = 0, iter = 0;

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x0F1E2D3C4B5A6978ULL);
        uint64_t s    = seed;

        /* Non-temporal sequential write — bypasses cache entirely */
        for (size_t i = 0; i < n; i++) {
            uint64_t val = xorshift64(&s);
            _mm_stream_si64((long long*)(p + i), (long long)val);
        }
        _mm_sfence();

        /* Normal sequential read — IMC must drain write buffer first */
        for (size_t i = 0; i < n && !g_stop; i++) {
            /* Force actual DRAM read, not cache hit */
            _mm_clflush(p + i);
        }
        _mm_mfence();

        s = seed;
        for (size_t i = 0; i < n && !g_stop; i++) {
            uint64_t exp = xorshift64(&s);
            if (p[i] != exp) {
                log_error(ctx->thread_id, "SeqStorm", i*8, exp, p[i]);
                err++;
            }
        }

        /* Inverted NT pass */
        if (!g_stop) {
            s = seed;
            for (size_t i = 0; i < n; i++) {
                uint64_t val = ~xorshift64(&s);
                _mm_stream_si64((long long*)(p + i), (long long)val);
            }
            _mm_sfence();
            _mm_mfence();

            s = seed;
            for (size_t i = 0; i < n && !g_stop; i++) {
                uint64_t exp = ~xorshift64(&s);
                if (p[i] != exp) {
                    log_error(ctx->thread_id, "SeqStormInv", i*8, exp, p[i]);
                    err++;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 11. Two Lane ----------------------------------------------------------
 * Zwei Hälften des Buffers werden mit verschränkten Patterns beschrieben
 * und gleichzeitig verifiziert. Stresst Dual-Channel-Interleave und die
 * Sub-Channel-Logik des DDR5-IMC (jeder DDR5-DIMM hat 2×32-bit Sub-Channels).
 * Deckt Fehler auf die nur bei simultaner Last auf beiden Channels auftreten.
 * ---------------------------------------------------------------------- */
static uint64_t test_twolane(ThreadCtx *ctx)
{
    size_t    half = ctx->size / 2;
    uint64_t *lo   = (uint64_t *)ctx->buf;
    uint64_t *hi   = (uint64_t *)(ctx->buf + half);
    size_t    n    = half / sizeof(uint64_t);
    uint64_t  err  = 0, iter = 0;

    do {
        uint64_t seed_lo = ctx->seed ^ (iter * 0xAABBCCDD11223344ULL);
        uint64_t seed_hi = ~seed_lo ^ (iter * 0x5566778899AABBCCULL);

        /* Write both halves with complementary patterns */
        uint64_t sl = seed_lo, sh = seed_hi;
        for (size_t i = 0; i < n; i++) {
            lo[i] = xorshift64(&sl);
            hi[i] = xorshift64(&sh);
        }
        flush_buffer(ctx->buf, ctx->size);

        /* Verify both halves simultaneously (interleaved read) */
        sl = seed_lo; sh = seed_hi;
        for (size_t i = 0; i < n && !g_stop; i++) {
            uint64_t exp_lo = xorshift64(&sl);
            uint64_t exp_hi = xorshift64(&sh);
            if (lo[i] != exp_lo) {
                log_error(ctx->thread_id, "TwoLaneLo",
                          (uint64_t)i*8, exp_lo, lo[i]);
                err++;
            }
            if (hi[i] != exp_hi) {
                log_error(ctx->thread_id, "TwoLaneHi",
                          (uint64_t)(half + i*8), exp_hi, hi[i]);
                err++;
            }
        }

        /* Swap patterns: lo gets hi's pattern and vice versa */
        if (!g_stop) {
            sl = seed_hi; sh = seed_lo;
            for (size_t i = 0; i < n; i++) {
                lo[i] = xorshift64(&sl);
                hi[i] = xorshift64(&sh);
            }
            flush_buffer(ctx->buf, ctx->size);

            sl = seed_hi; sh = seed_lo;
            for (size_t i = 0; i < n && !g_stop; i++) {
                uint64_t exp_lo = xorshift64(&sl);
                uint64_t exp_hi = xorshift64(&sh);
                if (lo[i] != exp_lo) {
                    log_error(ctx->thread_id, "TwoLaneSwLo",
                              (uint64_t)i*8, exp_lo, lo[i]);
                    err++;
                }
                if (hi[i] != exp_hi) {
                    log_error(ctx->thread_id, "TwoLaneSwHi",
                              (uint64_t)(half + i*8), exp_hi, hi[i]);
                    err++;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}


/* --- 12. HammerStorm ------------------------------------------------------
 * Kombiniert Row-Hammer mit simultanen Random-Writes auf dem selben Buffer.
 * Ein Subthread hämmert Aggressor-Rows, der andere schreibt gleichzeitig
 * Random-Daten in den Rest des Buffers und verifiziert danach.
 * Der IMC muss Read-for-Ownership, Row-Aktivierungen und reguläre Writes
 * parallel schedulen — das ist der härteste IMC-Command-Queue-Stress.
 * ---------------------------------------------------------------------- */

typedef struct {
    uint8_t  *buf;
    size_t    size;
    int       stop;          /* local stop flag for subthread              */
} HammerSubCtx;

static void *hammerstorm_aggressor(void *arg)
{
    HammerSubCtx *h    = (HammerSubCtx *)arg;
    size_t        rows = h->size / DRAM_ROW;
    uint64_t      iter = 0;

    if (rows < 3) return NULL;

    while (!h->stop && !g_stop) {
        size_t r = (iter * 7) % (rows - 2);
        volatile uint64_t *agg1 = (uint64_t *)(h->buf + r       * DRAM_ROW);
        volatile uint64_t *agg2 = (uint64_t *)(h->buf + (r+2)   * DRAM_ROW);

        /* Hammer without caring about victim — pure bus stress */
        for (int rep = 0; rep < HAMMER_REPS / 10 && !h->stop && !g_stop; rep++) {
            _mm_clflush((void*)agg1);
            _mm_clflush((void*)agg2);
            _mm_mfence();
            (void)*agg1;
            (void)*agg2;
            _mm_mfence();
        }
        iter++;
    }
    return NULL;
}

static uint64_t test_hammerstorm(ThreadCtx *ctx)
{
    uint64_t *p    = (uint64_t *)ctx->buf;
    size_t    n    = ctx->size / sizeof(uint64_t);
    uint64_t  err  = 0, iter = 0;

    /* Aggressor subthread operates on the upper quarter of our buffer */
    size_t agg_offset = (ctx->size / 4) * 3;    /* top 25% = aggressor zone */
    HammerSubCtx hctx = {
        .buf  = ctx->buf + agg_offset,
        .size = ctx->size - agg_offset,
        .stop = 0,
    };
    pthread_t agg_tid;
    pthread_create(&agg_tid, NULL, hammerstorm_aggressor, &hctx);

    /* Main thread: write + verify the lower 75% while aggressor hammers */
    size_t n_victim = (ctx->size * 3 / 4) / sizeof(uint64_t);

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xFACEB00CDEADULL)
                                  ^ ((uint64_t)ctx->thread_id << 40);
        uint64_t s = seed;

        /* Write victim zone */
        for (size_t i = 0; i < n_victim; i++)
            p[i] = xorshift64(&s);
        _mm_mfence();
        flush_buffer(ctx->buf, n_victim * sizeof(uint64_t));

        /* Verify victim zone — aggressor is hammering concurrently */
        s = seed;
        for (size_t i = 0; i < n_victim && !g_stop; i++) {
            uint64_t exp = xorshift64(&s);
            if (p[i] != exp) {
                log_error(ctx->thread_id, "HammerStorm",
                          (uint64_t)i * 8, exp, p[i]);
                err++;
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    hctx.stop = 1;
    pthread_join(agg_tid, NULL);
    (void)n; /* suppress unused warning */

    ctx->errors += err;
    return err;
}

/* --- 13. CacheEvict --------------------------------------------------------
 * Schreibt mehr Daten als der LLC fassen kann ohne explizites clflush.
 * Der Cache verdrängt sich selbst durch Kapazitätsüberschreitung (eviction).
 * Der IMC bekommt dadurch organische, unvorhersehbare Write-Back-Bursts
 * zu undefinierten Zeitpunkten — genau das was beim normalen Gaming/Workload
 * passiert, aber mit kontrollierten Patterns zum Verifizieren.
 * Deckt Fehler auf die nur unter realistischer mixed-workload Last auftreten.
 * ---------------------------------------------------------------------- */
static uint64_t test_cacheevict(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* Split buffer into two windows, each > typical LLC (32–64 MiB).
     * Writing window A while window B is being read forces organic evictions. */
    size_t half = n / 2;
    uint64_t *winA = p;
    uint64_t *winB = p + half;

    do {
        uint64_t seed_a = ctx->seed ^ (iter * 0x123456789ABCULL);
        uint64_t seed_b = ~seed_a    ^ (iter * 0xFEDCBA987654ULL);

        /* Phase 1: Write A with known pattern (no flush — let cache fill) */
        uint64_t s = seed_a;
        for (size_t i = 0; i < half; i++)
            winA[i] = xorshift64(&s);

        /* Phase 2: Write B — this forces A's dirty lines to evict to DRAM */
        s = seed_b;
        for (size_t i = 0; i < half; i++)
            winB[i] = xorshift64(&s);

        /* Full memory barrier — all write-backs must complete */
        _mm_mfence();

        /* Phase 3: Re-read A — must come from DRAM since B evicted it.
         * Any bit-flip that occurred during write-back is detected here. */
        s = seed_a;
        for (size_t i = 0; i < half && !g_stop; i++) {
            uint64_t exp = xorshift64(&s);
            if (winA[i] != exp) {
                log_error(ctx->thread_id, "CacheEvict",
                          (uint64_t)i * 8, exp, winA[i]);
                err++;
            }
        }

        /* Phase 4: Re-read B while writing A again (cross-eviction) */
        if (!g_stop) {
            uint64_t sa2 = seed_a ^ 0xDEAD000000000000ULL;
            s = sa2;
            for (size_t i = 0; i < half; i++)
                winA[i] = xorshift64(&s);   /* evicts B back to DRAM */

            _mm_mfence();

            s = seed_b;
            for (size_t i = 0; i < half && !g_stop; i++) {
                uint64_t exp = xorshift64(&s);
                if (winB[i] != exp) {
                    log_error(ctx->thread_id, "CacheEvict",
                              (uint64_t)(half + i) * 8, exp, winB[i]);
                    err++;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- 14. RefreshStress -----------------------------------------------------
 * Stresst den DRAM-Refresh-Mechanismus gezielt.
 * Strategie: Buffer vollschreiben, dann busy-wait in Vielfachen der
 * typischen tREFI-Periode (7.8 µs für DDR4/5 Standard, ~3.9 µs bei 2x).
 * Dann sofort lesen. Wenn tREFI zu aggressiv eingestellt ist oder der
 * IMC Refresh-Zyklen unter Last überspringt, korrumpieren Zellen die
 * nahe an ihrer Retentionsgrenze sind.
 * Zusätzlich: mehrfach invertieren zwischen Refresh-Fenstern — maximiert
 * die Wahrscheinlichkeit dass eine schwache Zelle beim falschen Zustand
 * erwischt wird wenn der Refresh ausbleibt.
 * ---------------------------------------------------------------------- */
static uint64_t test_refreshstress(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* tREFI intervals to probe: standard (7800ns), 2x (3900ns), 4x (1950ns)
     * We sleep for multiples of these to probe the edge of refresh windows */
    static const long refresh_ns[] = {
        7800,       /* 1× tREFI — standard DDR4/5                         */
        15600,      /* 2× tREFI — one missed refresh                      */
        31200,      /* 4× tREFI — aggressive tREFI2x OC setting stress    */
        62400,      /* 8× tREFI — very aggressive, catches weak cells fast */
    };
    const int n_intervals = 4;

    do {
        long wait_ns = refresh_ns[iter % n_intervals];
        struct timespec ts = {
            .tv_sec  = 0,
            .tv_nsec = wait_ns,
        };

        uint64_t seed = ctx->seed ^ (iter * 0xC0DE0000CAFE0000ULL);
        uint64_t s;

        /* Write all-ones */
        memset(ctx->buf, 0xFF, ctx->size);
        flush_buffer(ctx->buf, ctx->size);

        /* Wait exactly at a refresh boundary */
        nanosleep(&ts, NULL);

        /* Invert in-place (forces charge pump activity during refresh window) */
        for (size_t i = 0; i < n; i++) p[i] = ~p[i];
        _mm_mfence();

        /* Wait again at boundary */
        nanosleep(&ts, NULL);

        /* Verify: should be all-zeros after double inversion... wait, we
         * inverted once so it should be all-zeros now. Verify. */
        for (size_t i = 0; i < n && !g_stop; i++) {
            if (p[i] != 0x0000000000000000ULL) {
                log_error(ctx->thread_id, "RefreshStr",
                          (uint64_t)i * 8, 0ULL, p[i]);
                err++;
            }
        }

        /* Second phase: random pattern with tREFI-aligned verify */
        if (!g_stop) {
            s = seed;
            for (size_t i = 0; i < n; i++) p[i] = xorshift64(&s);
            flush_buffer(ctx->buf, ctx->size);

            /* Wait across a refresh boundary */
            nanosleep(&ts, NULL);
            nanosleep(&ts, NULL);

            s = seed;
            for (size_t i = 0; i < n && !g_stop; i++) {
                uint64_t exp = xorshift64(&s);
                if (p[i] != exp) {
                    log_error(ctx->thread_id, "RefreshStr",
                              (uint64_t)i * 8, exp, p[i]);
                    err++;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}


/* --- DepChain --------------------------------------------------------------
 * Abhängige Lesekette: jede gelesene Adresse bestimmt die nächste.
 * Ein einzelner Bitfehler an Position N führt zu einem komplett falschen
 * Zugriffsmuster ab N+1 — Fehler propagieren und werden sicher detektiert.
 * Stresst IMC-Latenz (nicht Durchsatz), deckt tCL/tRCD-Marginals auf.
 * ---------------------------------------------------------------------- */
static uint64_t test_depchain(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    if (n < 2) { ctx->errors += err; return err; }

    /* Cap window to 32M entries (256 MiB per thread) so perm array stays
     * bounded. Window slides each iteration to cover full buffer over time. */
    static const size_t MAX_WINDOW = 32UL * 1024 * 1024;
    size_t wn = (n < MAX_WINDOW) ? n : MAX_WINDOW;

    size_t *perm = malloc(wn * sizeof(size_t));
    if (!perm) { ctx->errors += err; return err; }

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xABCD1234EF005678ULL)
                                  ^ ((uint64_t)ctx->thread_id << 32);
        uint64_t key  = seed ^ 0xFEEDBEEF00000000ULL;

        /* Slide window each iteration */
        size_t window_start = (n > wn) ? ((iter * (wn / 2)) % (n - wn)) : 0;
        uint64_t *wp = p + window_start;

        /* Build Fisher-Yates permutation in perm[] */
        uint64_t rng = seed;
        for (size_t i = 0; i < wn; i++) perm[i] = i;
        for (size_t i = wn - 1; i > 0; i--) {
            size_t j = (size_t)(xorshift64(&rng) % (i + 1));
            size_t tmp = perm[i]; perm[i] = perm[j]; perm[j] = tmp;
        }

        /* Write linked list: wp[perm[k]] = perm[(k+1)%wn] ^ key */
        for (size_t k = 0; k < wn; k++)
            wp[perm[k]] = (uint64_t)perm[(k + 1) % wn] ^ key;
        flush_buffer((uint8_t *)wp, wn * sizeof(uint64_t));

        /* Walk the chain: start at perm[0], each read gives next index */
        size_t pos = perm[0];
        for (size_t step = 0; step < wn && !g_stop; step++) {
            size_t   expected = perm[(step + 1) % wn];
            uint64_t raw      = *(volatile uint64_t *)(wp + pos);
            size_t   actual   = (size_t)(raw ^ key);

            if (actual != expected) {
                log_error(ctx->thread_id, "DepChain",
                          (uint64_t)(window_start + pos) * 8,
                          (uint64_t)expected ^ key, raw);
                err++;
                break;
            }
            pos = actual;
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    free(perm);
    ctx->errors += err;
    return err;
}

static uint64_t test_ptrchase(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    if (n < 2) { ctx->errors += err; return err; }

    /* Cap window to 32M entries = 256 MiB per thread.
     * This bounds the perm array to 256 MB regardless of buffer size,
     * while still covering a large enough region to stress the IMC.
     * Each iteration slides the window to cover different buffer regions. */
    static const size_t MAX_WINDOW = 32UL * 1024 * 1024; /* 32M uint64 = 256 MiB */
    size_t wn = (n < MAX_WINDOW) ? n : MAX_WINDOW;

    size_t *perm = malloc(wn * sizeof(size_t));
    if (!perm) { ctx->errors += err; return err; }

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x9E3779B97F4A7C15ULL)
                                  ^ ((uint64_t)ctx->thread_id << 40);
        uint64_t key  = seed ^ 0xC0FFEE0000000000ULL;

        /* Slide window each iteration so full buffer is covered over time */
        size_t window_start = (iter * (wn / 2)) % (n - wn + 1);
        uint64_t *wp = p + window_start;

        /* Fisher-Yates shuffle into perm[] */
        uint64_t rng = seed;
        for (size_t i = 0; i < wn; i++) perm[i] = i;
        for (size_t i = wn - 1; i > 0; i--) {
            size_t j = (size_t)(xorshift64(&rng) % (i + 1));
            size_t tmp = perm[i]; perm[i] = perm[j]; perm[j] = tmp;
        }

        /* Write: wp[perm[i]] = perm[i] ^ key */
        for (size_t i = 0; i < wn; i++)
            wp[perm[i]] = (uint64_t)perm[i] ^ key;
        flush_buffer((uint8_t *)wp, wn * sizeof(uint64_t));

        /* Read back in permuted order — random jumps through the window */
        for (size_t i = 0; i < wn && !g_stop; i++) {
            size_t   idx = perm[i];
            uint64_t exp = (uint64_t)idx ^ key;
            uint64_t got = *(volatile uint64_t *)(wp + idx);
            if (got != exp) {
                log_error(ctx->thread_id, "PtrChase",
                          (uint64_t)(window_start + idx) * 8, exp, got);
                err++;
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    free(perm);
    ctx->errors += err;
    return err;
}

/* --- BitReversal -----------------------------------------------------------
 * FFT-Bit-Reversal-Zugriffsmuster: Adresse wird bitweise gespiegelt.
 * Stresst genau die Adressbits die beim Dual-Channel-Interleave und
 * Bank-Mapping entscheidend sind. y-cruncher nutzt dieses Muster intern.
 * Deckt Fehler auf die nur bei bestimmten Adressbit-Kombinationen auftreten.
 * ---------------------------------------------------------------------- */
static inline size_t bit_reverse(size_t val, int bits)
{
    size_t result = 0;
    for (int i = 0; i < bits; i++) {
        result = (result << 1) | (val & 1);
        val >>= 1;
    }
    return result;
}

static uint64_t test_bitreversal(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* Find highest power of 2 <= n for clean bit-reversal */
    int bits = 0;
    size_t n_pow2 = 1;
    while (n_pow2 * 2 <= n) { n_pow2 *= 2; bits++; }

    if (bits < 2) { ctx->errors += err; return err; }

    do {
        uint64_t key = ctx->seed ^ (iter * 0x55AA55AA55AA55AAULL)
                                 ^ ((uint64_t)ctx->thread_id << 32);

        /* Phase 1: write sequentially */
        for (size_t i = 0; i < n_pow2; i++)
            p[i] = (uint64_t)i ^ key;
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 2: read in bit-reversed order */
        for (size_t i = 0; i < n_pow2 && !g_stop; i++) {
            size_t rev  = bit_reverse(i, bits);
            uint64_t exp = (uint64_t)rev ^ key;
            uint64_t got = *(volatile uint64_t *)(p + rev);
            if (got != exp) {
                log_error(ctx->thread_id, "BitReversal",
                          (uint64_t)rev * 8, exp, got);
                err++;
            }
        }

        /* Phase 3: write in bit-reversed order, read sequentially */
        if (!g_stop) {
            uint64_t key2 = ~key ^ (iter * 0xAA55AA55AA55AA55ULL);
            for (size_t i = 0; i < n_pow2; i++) {
                size_t rev = bit_reverse(i, bits);
                p[rev] = (uint64_t)i ^ key2;
            }
            flush_buffer(ctx->buf, n_pow2 * sizeof(uint64_t));

            for (size_t i = 0; i < n_pow2 && !g_stop; i++) {
                size_t rev  = bit_reverse(i, bits);
                uint64_t exp = (uint64_t)i ^ key2;
                uint64_t got = *(volatile uint64_t *)(p + rev);
                if (got != exp) {
                    log_error(ctx->thread_id, "BitReversal",
                              (uint64_t)rev * 8, exp, got);
                    err++;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- RMWStorm --------------------------------------------------------------
 * Read-Modify-Write Sturm: atomare 64-bit Operationen unter Volllast.
 * Mehrere Threads modifizieren überlappende Speicherbereiche mit
 * wechselnden Operationen (XOR, ADD, AND, OR).
 * Stresst Cache-Coherency-Protokoll und Write-Combining-Buffer des IMC.
 * Deckt Fehler auf die nur bei gleichzeitigen RMW-Zugriffen entstehen.
 * ---------------------------------------------------------------------- */
static uint64_t test_rmwstorm(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    do {
        uint64_t seed  = ctx->seed ^ (iter * 0xDECAFBAD12345678ULL);
        uint64_t key   = seed ^ ((uint64_t)ctx->thread_id * 0x1111111111111111ULL);
        int      phase = (int)(iter % 4);

        /* Phase 1: initialise with known values */
        uint64_t s = seed;
        for (size_t i = 0; i < n; i++) p[i] = xorshift64(&s);
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 2: apply RMW operation — vary by iteration */
        switch (phase) {
        case 0: /* XOR storm */
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
            break;
        case 1: /* ADD storm */
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_add(p + i, key, __ATOMIC_RELAXED);
            break;
        case 2: /* AND storm (clears bits) then OR (restores) */
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_and(p + i, ~key, __ATOMIC_RELAXED);
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_or(p + i, key, __ATOMIC_RELAXED);
            break;
        case 3: /* XOR twice = identity, verifiable */
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
            break;
        }
        _mm_mfence();
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 3: verify — only case 0 and 3 are directly verifiable */
        s = seed;
        for (size_t i = 0; i < n && !g_stop; i++) {
            uint64_t init = xorshift64(&s);
            uint64_t exp;
            switch (phase) {
            case 0: exp = init ^ key;                    break;
            case 1: exp = init + key;                    break;
            case 2: exp = (init & ~key) | key;           break;
            case 3: exp = init; /* double XOR = original */ break;
            default: exp = init; break;
            }
            if (p[i] != exp) {
                log_error(ctx->thread_id, "RMWStorm",
                          (uint64_t)i * 8, exp, p[i]);
                err++;
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* =========================================================================
 * Test table
 * ========================================================================= */
typedef uint64_t (*TestFn)(ThreadCtx *);

static const struct {
    const char *name;
    const char *desc;
    TestFn      fn;
} TESTS[] = {
    /* --- Hardest: full-path stress, dependent access, y-cruncher class --- */
    { "DepChain",   "Dependent read chain (error propagation, latency stress)",   test_depchain     },
    { "PtrChase",   "Random pointer-chase (max IMC latency, no prefetch)",        test_ptrchase     },
    { "BitReversal","FFT bit-reversal pattern (addr-bit / interleave stress)",     test_bitreversal  },
    { "RMWStorm",   "Read-modify-write storm (cache coherency / write-combine)",  test_rmwstorm     },
    { "HammerStorm","Hammer + simultaneous random write (IMC cmd queue stress)",  test_hammerstorm  },
    { "CacheEvict", "Organic LLC eviction (no clflush, write-back bursts)",       test_cacheevict   },
    /* --- Mid: temperature-sensitive, refresh margin --- */
    { "RefreshStr", "tREFI boundary stress (refresh window timing)",              test_refreshstress},
    /* --- Classic pattern tests --- */
    { "SeqStorm",   "NT-store burst + flush (IMC write buffer / tRFC)",           test_seqstorm     },
    { "RowCross",   "Cross-row activate stress (tRAS / tRC / tRRD)",              test_rowcross     },
    { "TwoLane",    "Dual-buffer interleave (DDR5 sub-channel IMC)",              test_twolane      },
    { "Stride",     "Variable stride R/W (IMC prefetcher, tRCD/tRP)",             test_stride       },
    { "Invert",     "Write → invert in-place → verify",                           test_inversion    },
    { "Modulo",     "Modulo-20 stride (rotating offset, column coupling)",        test_modulo       },
    { "Hammer",     "Row-Hammer aggressor stress",                                test_rowhammer    },
    { "AddrXOR",    "Address-XOR keyed pattern",                                  test_address_xor  },
    { "Checker",    "Checkerboard 0xAA/0x55 (alternating)",                      test_checkerboard },
    { "Random",     "Pseudo-random data (new seed each iter)",                    test_random       },
    /* --- Lightest --- */
    { "WalkBit",    "Walking 0/1 through all bits",                               test_walking_bit  },
    { "BitFade",    "Retention/bit-fade (write, pause, verify)",                  test_bitfade      },
};
#define NUM_TESTS ((int)(sizeof(TESTS)/sizeof(TESTS[0])))

/* =========================================================================
 * Thread worker
 * ========================================================================= */
typedef struct { ThreadCtx *ctx; int test_idx; } WorkItem;

static void *thread_worker(void *arg)
{
    WorkItem  *w   = (WorkItem *)arg;
    ThreadCtx *ctx = w->ctx;

    if (ctx->cpu_id >= 0) {
        cpu_set_t cs;
        CPU_ZERO(&cs);
        CPU_SET(ctx->cpu_id, &cs);
        pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cs);
    }

    TESTS[w->test_idx].fn(ctx);
    return NULL;
}

/* =========================================================================
 * Signal handler
 * ========================================================================= */
static void sig_handler(int sig)
{
    (void)sig;
    g_stop = 1;
    printf("\n" COL_YELLOW "[!] Interrupted – finalising…" COL_RESET "\n");
}

/* =========================================================================
 * Usage / main
 * ========================================================================= */
static void usage(const char *prog)
{
    printf(
        COL_BOLD "Usage:" COL_RESET "  %s [options]\n\n"
        "Options:\n"
        "  -m <%%>    %% of available RAM to use (default %d)\n"
        "  -t <n>    threads (default: logical CPU count)\n"
        "  -p <n>    passes – full sweeps through all tests (default: %d)\n"
        "  -d <sec>  seconds per test per pass (default: %d = %d min)\n"
        "  -T <list> comma-separated test indices (0-%d), default: all\n"
        "  -l        list tests and exit\n"
        "  -h        this help\n\n"
        "Examples:\n"
        "  %s -m 90 -p 2 -d 600   # 2 passes, 10 min/test (~240 min total)\n"
        "  %s -m 90 -p 1 -d 120   # quick validation run (~24 min)\n"
        "  %s -m 90 -p 1 -d 60    # smoke test (~12 min)\n\n"
        COL_YELLOW
        "Warning: allocates most of your RAM. Close other apps first.\n"
        COL_RESET,
        prog, DEFAULT_MEM_PERCENT, DEFAULT_PASSES,
        DEFAULT_TEST_SECS, DEFAULT_TEST_SECS/60,
        NUM_TESTS-1, prog, prog, prog);
}

int main(int argc, char **argv)
{
    int mem_pct   = DEFAULT_MEM_PERCENT;
    int nthreads  = DEFAULT_THREADS;
    int passes    = DEFAULT_PASSES;
    int test_secs = DEFAULT_TEST_SECS;
    int test_mask[NUM_TESTS];

    for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = 1;

    int opt;
    while ((opt = getopt(argc, argv, "m:t:p:d:T:lh")) != -1) {
        switch (opt) {
        case 'm': mem_pct   = atoi(optarg); break;
        case 't': nthreads  = atoi(optarg); break;
        case 'p': passes    = atoi(optarg); break;
        case 'd': test_secs = atoi(optarg); break;
        case 'l':
            printf(COL_BOLD "Available tests:\n" COL_RESET);
            for (int i = 0; i < NUM_TESTS; i++)
                printf("  %2d  %-12s  %s\n", i, TESTS[i].name, TESTS[i].desc);
            return 0;
        case 'T': {
            for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = 0;
            char *tok = strtok(optarg, ",");
            while (tok) {
                int idx = atoi(tok);
                if (idx >= 0 && idx < NUM_TESTS) test_mask[idx] = 1;
                tok = strtok(NULL, ",");
            }
            break;
        }
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 1;
        }
    }

    g_passes    = passes;
    g_test_secs = test_secs;

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);

    g_logfile = fopen(g_logpath, "w");
    if (!g_logfile) {
        fprintf(stderr, COL_YELLOW "[!] Cannot open %s: %s\n" COL_RESET,
                g_logpath, strerror(errno));
    } else {
        time_t now = time(NULL);
        fprintf(g_logfile, "ramstress started: %s", ctime(&now));
        fprintf(g_logfile, "%-6s  %-4s  %-12s  %-18s  %-18s  %-18s\n",
                "STATUS", "T#", "Test", "Offset", "Expected", "Got");
        fflush(g_logfile);
    }

    if (nthreads <= 0) {
        nthreads = get_nprocs();
        if (nthreads <= 0) nthreads = 1;
    }

    struct sysinfo si;
    sysinfo(&si);
    size_t avail   = si.freeram * si.mem_unit;
    size_t bufsize = (size_t)((double)avail * mem_pct / 100.0);
    bufsize &= ~((size_t)(2 * 1024 * 1024 - 1));
    if (bufsize < 64 * 1024 * 1024) {
        fprintf(stderr, COL_RED "Error: not enough free RAM.\n" COL_RESET);
        return 1;
    }

    int ntests = 0;
    for (int i = 0; i < NUM_TESTS; i++) ntests += test_mask[i];
    int total_mins = (test_secs * ntests * passes) / 60;

    printf(COL_BOLD COL_CYAN
           "╔══════════════════════════════════════════════════╗\n"
           "║          ramstress – RAM Stability Tester        ║\n"
           "╚══════════════════════════════════════════════════╝\n"
           COL_RESET);
    printf("  Threads    : %d\n", nthreads);
    printf("  Buffer     : %.1f GiB  (%d%% of free RAM)\n",
           (double)bufsize / (1024.0*1024*1024), mem_pct);
    printf("  Passes     : %d\n", passes);
    printf("  Time/test  : %d min  (%d s)\n", test_secs/60, test_secs);
    printf("  Est. total : ~%d min\n", total_mins);
    printf("  Tests      : ");
    for (int i = 0; i < NUM_TESTS; i++)
        if (test_mask[i]) printf("%s ", TESTS[i].name);
    printf("\n\n");

    uint8_t *buf = mmap(NULL, bufsize,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE,
                        -1, 0);
    if (buf == MAP_FAILED) { perror("mmap"); return 1; }
    madvise(buf, bufsize, MADV_HUGEPAGE);

    size_t    chunk  = bufsize / nthreads;
    ThreadCtx *ctxs  = calloc(nthreads, sizeof(ThreadCtx));
    pthread_t *tids  = calloc(nthreads, sizeof(pthread_t));
    WorkItem  *works = calloc(nthreads, sizeof(WorkItem));

    double ts_start = now_secs();

    for (int pass = 1; pass <= passes && !g_stop; pass++) {
        printf(COL_BOLD "  Pass %d / %d\n" COL_RESET, pass, passes);

        for (int ti = 0; ti < NUM_TESTS && !g_stop; ti++) {
            if (!test_mask[ti]) continue;

            struct timespec deadline;
            make_deadline(&deadline, test_secs);

            for (int t = 0; t < nthreads; t++) {
                ctxs[t].buf          = buf + t * chunk;
                ctxs[t].size         = (t == nthreads-1)
                                       ? (bufsize - t * chunk) : chunk;
                ctxs[t].thread_id    = t;
                ctxs[t].cpu_id       = t % get_nprocs();
                ctxs[t].seed         = 0x123456789ABCDEFULL
                                       ^ ((uint64_t)t  << 32)
                                       ^ ((uint64_t)pass << 16)
                                       ^ (uint64_t)ti;
                ctxs[t].deadline     = deadline;
                ctxs[t].use_deadline = 1;
                ctxs[t].errors       = 0;
                works[t].ctx         = &ctxs[t];
                works[t].test_idx    = ti;
            }

            __atomic_store_n(&g_iter_done, 0, __ATOMIC_RELAXED);

            double t0 = now_secs();
            print_progress(pass, passes, TESTS[ti].name, 0, test_secs);

            for (int t = 0; t < nthreads; t++)
                pthread_create(&tids[t], NULL, thread_worker, &works[t]);

            while (!g_stop) {
                usleep(500000);
                double elapsed = now_secs() - t0;
                if (elapsed >= test_secs) break;
                print_progress(pass, passes, TESTS[ti].name,
                               elapsed, (double)test_secs);
            }

            for (int t = 0; t < nthreads; t++)
                pthread_join(tids[t], NULL);

            print_progress(pass, passes, TESTS[ti].name,
                           now_secs() - t0, (double)test_secs);
            printf("\n");
        }
    }

    double total_elapsed = now_secs() - ts_start;

    printf("\n");
    printf(COL_BOLD "══════════════════════ RESULTS ════════════════════════\n"
           COL_RESET);
    printf("  Duration    : %.1f min  (%.0f s)\n",
           total_elapsed/60.0, total_elapsed);
    printf("  Total errors: ");
    if (g_errors == 0) {
        printf(COL_GREEN "0  – PASS\n" COL_RESET);
    } else {
        printf(COL_RED "%" PRIu64 "  – FAIL\n" COL_RESET, g_errors);
        printf("\n  Error log (first %u):\n", g_errlog_idx);
        printf("  %-4s  %-12s  %-18s  %-18s  %-18s\n",
               "T#", "Test", "Offset", "Expected", "Got");
        for (unsigned i = 0; i < g_errlog_idx; i++) {
            printf("  %-4d  %-12s  0x%016" PRIx64 "  0x%016" PRIx64
                   "  0x%016" PRIx64 "\n",
                   g_errlog[i].thread_id, g_errlog[i].test_name,
                   g_errlog[i].address_offset,
                   g_errlog[i].expected, g_errlog[i].actual);
        }
    }
    printf(COL_BOLD "═══════════════════════════════════════════════════════\n"
           COL_RESET);

    if (g_logfile) {
        if (g_errors == 0)
            fprintf(g_logfile, "\nRESULT: PASS  (0 errors, %.0f s)\n",
                    total_elapsed);
        else
            fprintf(g_logfile, "\nRESULT: FAIL  (%" PRIu64 " error(s), %.0f s)\n",
                    g_errors, total_elapsed);
        fclose(g_logfile);
        if (g_errors > 0)
            printf("  Log file    : %s\n", g_logpath);
    }

    munmap(buf, bufsize);
    free(ctxs); free(tids); free(works);
    return (g_errors > 0) ? 2 : 0;
}
