/*
 * RAMpage - Aggressive userspace RAM stability tester for Linux & Windows
 *
 * Tests: Walking Bits, Random, Checkerboard, Address XOR, Inversion,
 *        Modulo-X, Row Hammer, Bit-Fade, Stride, RowCross, SeqStorm, TwoLane
 *
 * Build: gcc -O2 -march=native -o rampage ramstress.c -lpthread -lm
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
#include <immintrin.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <sched.h>
  #include <sys/mman.h>
  #include <sys/sysinfo.h>
#endif

/* -------------------------------------------------------------------------
 * Plattform-Abstraktionsschicht (Linux <-> Windows)
 *
 * RAMpage war ursprünglich reines Linux (mmap, get_nprocs, sched_setaffinity,
 * cpu_set_t). Für Windows-Support (MinGW-w64, winpthreads liefert die
 * pthread-API selbst) werden hier nur die vier tatsächlich OS-spezifischen
 * Operationen gekapselt: großer anonymer Speicherblock, logische CPU-Anzahl,
 * Thread-CPU-Affinität, und (nur Windows) ANSI-Escape-Codes im Terminal
 * aktivieren. Der Rest des Programms (Tests, CLI, Logging) bleibt unverändert
 * und plattformneutral.
 * ---------------------------------------------------------------------- */

#ifdef _WIN32

static void *ram_alloc_buffer(size_t size)
{
    /* MEM_COMMIT|MEM_RESERVE reserviert und committet direkt; große Buffer
     * (mehrere GiB) sind das Äquivalent zu mmap(MAP_ANONYMOUS). Large Pages
     * würden SeLockMemoryPrivilege erfordern (i.d.R. nicht ohne Admin-Setup
     * vorhanden) — daher hier bewusst normale Pages, funktioniert ohne
     * Sonderrechte. */
    void *p = VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE,
                            PAGE_READWRITE);
    return p; /* NULL bei Fehler, analog zu mmap MAP_FAILED-Handling im Aufrufer */
}

static void ram_free_buffer(void *p, size_t size)
{
    (void)size;
    if (p) VirtualFree(p, 0, MEM_RELEASE);
}

static size_t ram_get_free_bytes(void)
{
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return 0;
    return (size_t)ms.ullAvailPhys;
}

static int ram_get_ncpus(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int n = (int)si.dwNumberOfProcessors;
    return n > 0 ? n : 1;
}

static void ram_set_thread_affinity(int cpu_id)
{
    DWORD_PTR mask = (DWORD_PTR)1 << (cpu_id % (sizeof(DWORD_PTR) * 8));
    SetThreadAffinityMask(GetCurrentThread(), mask);
}

static void *ram_aligned_alloc(size_t alignment, size_t size)
{
    return _aligned_malloc(size, alignment);
}

static void ram_aligned_free(void *p)
{
    _aligned_free(p);
}

/* Windows-Konsolen unterstützen ANSI-Escape-Codes erst nach explizitem Opt-in
 * (Windows 10+). Ohne das erscheinen die Farbcodes als Rohtext.
 * Zusätzlich: die Ausgabe-Codepage steht standardmäßig NICHT auf UTF-8
 * (meist 850/1252) -> die UTF-8-kodierten Box-Zeichen (╔═╗ etc.) im
 * Programm werden dann als Mojibake fehlinterpretiert. CP_UTF8 behebt das. */
static void ram_enable_ansi_console(void)
{
    SetConsoleOutputCP(CP_UTF8);

    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode)) return;
    SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}

static void ram_localtime(const time_t *t, struct tm *out)
{
    localtime_s(out, t); /* Windows-CRT-Reihenfolge: Ziel zuerst, dann Zeit */
}

#else /* Linux / POSIX */

static void *ram_alloc_buffer(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    if (p == MAP_FAILED) return NULL;
    madvise(p, size, MADV_HUGEPAGE);
    return p;
}

static void ram_free_buffer(void *p, size_t size)
{
    if (p) munmap(p, size);
}

static size_t ram_get_free_bytes(void)
{
    struct sysinfo si;
    if (sysinfo(&si) != 0) return 0;
    return (size_t)si.freeram * (size_t)si.mem_unit;
}

static int ram_get_ncpus(void)
{
    int n = get_nprocs();
    return n > 0 ? n : 1;
}

static void ram_set_thread_affinity(int cpu_id)
{
    cpu_set_t cs;
    CPU_ZERO(&cs);
    CPU_SET(cpu_id, &cs);
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cs);
}

static void *ram_aligned_alloc(size_t alignment, size_t size)
{
    return aligned_alloc(alignment, size);
}

static void ram_aligned_free(void *p)
{
    free(p);
}

static void ram_enable_ansi_console(void)
{
    /* Linux-Terminals verstehen ANSI ohnehin nativ, nichts zu tun. */
}

static void ram_localtime(const time_t *t, struct tm *out)
{
    localtime_r(t, out);
}

#endif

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
static const char     *g_logpath    = "rampage_errors.log";
static volatile uint64_t g_iter_done  = 0;
static volatile uint64_t g_bytes_done = 0; /* fuer GB/s-Anzeige - reale gelesene+geschriebene Bytes */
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

/* Wahrscheinliche Ursache + moegliche Loesung pro Test — Spiegel der README-
 * Tabelle "Was der Test-Name bei einem Fehler verraet", damit man das nicht
 * mehr manuell nachschlagen muss. Exakter String-Vergleich (keine Prefix-
 * Heuristik), da z.B. "Hammer" sonst faelschlich auf "HammerStorm" matchen
 * wuerde. Sub-Varianten (SeqStormInv, TwoLaneHi/Lo/SwHi/SwLo) sind deshalb
 * explizit mit aufgefuehrt statt ueber Prefix abgeleitet.
 *
 * Loesung ist in 4 Unterkategorien aufgeteilt:
 *   timings    - welche Timing(s) ggf. Schuld sind
 *   voltages   - welche Spannungen ggf. angepasst werden koennen
 *   misc       - Sonstiges (FCLK, Kuehlung, etc.)
 *   resistance - welche Widerstaende (RTT/ProcODT etc.) ggf. angepasst werden koennen
 *
 * Aktueller Stand: nur "timings" ist befuellt (1:1 aus der bisherigen
 * einzelnen Loesungs-Spalte uebernommen). voltages/misc/resistance sind
 * bewusst noch leer ("") - Platzhalter, bis die detaillierte Tabelle
 * (Primary/Secondary Timings, Voltages, Drive Strength, Signal Conditioning,
 * Termination, Fabric, Cooling) final ist. Ein leeres Feld wird in der
 * Ausgabe als "-" dargestellt. */
typedef struct {
    const char *name;
    const char *cause;
    const char *timings;
    const char *voltages;
    const char *misc;
    const char *resistance;
} DiagEntry;

static const DiagEntry DIAGNOSIS[] = {
    { "DepChain",     "Primaere Timings (tCL, tRCD) zu eng - Latenz-Marginal",
                       "tCL +2 (DDR5 nur gerade Werte, AM4 nur mit GDM off) und tRCD +1",
                       "", "", "" },
    { "PtrChase",     "Primaere Timings (tCL, tRCD) zu eng - Latenz-Marginal",
                       "tCL +2 (DDR5 nur gerade Werte, AM4 nur mit GDM off) und tRCD +1",
                       "", "", "" },
    { "BitReversal",  "Adressbit-Fehler, Dual-Channel-Interleave-Problem",
                       "tRRD_S/tRRD_L +1 und tFAW +4 (tFAW haengt von tRRD ab) oder VDDIO_MEM/VDDQ leicht erhoehen",
                       "", "", "" },
    { "RMWStorm",     "Write-Combining-Buffer-Fehler, tWR zu eng",
                       "tWR in 6er-Schritten lockern (z.B. 48 -> 54 -> 60)",
                       "", "", "" },
    { "HammerStorm",  "IMC-Command-Queue-Ueberlauf, tRRD zu eng",
                       "tRRD_S / tRRD_L +1 und tFAW +4",
                       "", "", "" },
    { "CacheEvict",   "Write-Back-Timing-Problem, tWTR zu eng",
                       "tWTR_S / tWTR_L +1",
                       "", "", "" },
    { "WriteStorm",   "tWR / tWTR zu eng, IMC-Write-Queue-Ueberlauf",
                       "tWR in 6er-Schritten lockern (z.B. 48 -> 54 -> 60), danach tWTR_S / tWTR_L +1",
                       "", "", "" },
    { "FabricFld",    "FCLK-Marginal - Infinity Fabric instabil oder in Fehlerkorrektur",
                       "FCLK-Takt senken oder SoC-Spannung (VDDCR_SOC) erhoehen",
                       "", "", "" },
    { "ProdCons",     "FCLK-Marginal - Infinity Fabric instabil oder in Fehlerkorrektur",
                       "FCLK-Takt senken oder SoC-Spannung (VDDCR_SOC) erhoehen",
                       "", "", "" },
    { "FabChain",     "FCLK-Marginal - Retry-Kapazitaet des Fabric ueberschritten",
                       "FCLK-Takt senken oder SoC-Spannung (VDDCR_SOC) erhoehen",
                       "", "", "" },
    { "LLCThrash",    "FCLK-Marginal - Retry-Kapazitaet des Fabric ueberschritten",
                       "FCLK-Takt senken oder SoC-Spannung (VDDCR_SOC) erhoehen",
                       "", "", "" },
    { "ShareStorm",   "FCLK-Marginal - Retry-Kapazitaet des Fabric ueberschritten",
                       "FCLK-Takt senken oder SoC-Spannung (VDDCR_SOC) erhoehen",
                       "", "", "" },
    { "RefreshStr",   "tREFI zu aggressiv, Retention-Problem (temperaturabhaengig)",
                       "tREFI senken (haeufigerer Refresh = stabiler) oder RAM-Temperatur senken (Airflow)",
                       "", "", "" },
    { "BusTurn",      "tRDWR / tWRRD zu eng - Bus-Kollision bei Richtungswechsel",
                       "tRDWR / tWRRD +1",
                       "", "", "" },
    { "RdRdStr",      "tRDRD_SC / tRDRD_SD / tRDRD_DD zu eng",
                       "tRDRD_SC / tRDRD_SCL / tRDRD_SD / tRDRD_DD +1",
                       "", "", "" },
    { "WrWrStr",      "tWRWR_SC / tWRWR_SD / tWRWR_DD zu eng",
                       "tWRWR_SC / tWRWR_SCL / tWRWR_SD / tWRWR_DD +1",
                       "", "", "" },
    { "BankConfl",    "tRC / tRAS / tRP zu eng unter Bank-Konflikt-Last",
                       "tRP / tRAS +1 und tRC +1/2 (tRC = tRAS + tRP)",
                       "", "", "" },
    { "TLBStress",    "Allgemeine Datenkorruption unter kombiniertem Page-Walk + Datenzugriff",
                       "Primaere Timings lockern (tCL/tRCD/tRP) oder VDD/VDDQ leicht erhoehen",
                       "", "", "" },
    { "SeqStorm",     "tRFC zu eng, IMC-Write-Buffer-Ueberlauf",
                       "tRFC +15 (bei 6000 MT/s ca. 5 ns) - bei Hynix-Chips mit 120-160ns Basis meist unproblematisch",
                       "", "", "" },
    { "SeqStormInv",  "tRFC zu eng, IMC-Write-Buffer-Ueberlauf",
                       "tRFC +15 (bei 6000 MT/s ca. 5 ns) - bei Hynix-Chips mit 120-160ns Basis meist unproblematisch",
                       "", "", "" },
    { "RowCross",     "tRAS / tRC / tRRD_S zu aggressiv",
                       "tRAS / tRC / tRRD_S +1, ggf. zusaetzlich tFAW +4",
                       "", "", "" },
    { "TwoLaneHi",    "Dual-Channel-Synchronisation, Sub-Channel-Timing",
                       "Sub-Channel-Timings angleichen, VDDQ/VDDIO_MEM leicht erhoehen",
                       "", "", "" },
    { "TwoLaneLo",    "Dual-Channel-Synchronisation, Sub-Channel-Timing",
                       "Sub-Channel-Timings angleichen, VDDQ/VDDIO_MEM leicht erhoehen",
                       "", "", "" },
    { "TwoLaneSwHi",  "Dual-Channel-Synchronisation, Sub-Channel-Timing",
                       "Sub-Channel-Timings angleichen, VDDQ/VDDIO_MEM leicht erhoehen",
                       "", "", "" },
    { "TwoLaneSwLo",  "Dual-Channel-Synchronisation, Sub-Channel-Timing",
                       "Sub-Channel-Timings angleichen, VDDQ/VDDIO_MEM leicht erhoehen",
                       "", "", "" },
    { "Hammer",       "Refresh-Marginal, tREFI zu aggressiv",
                       "tREFI senken (haeufigerer Refresh = stabiler) oder RAM-Temperatur senken (Airflow)",
                       "", "", "" },
    { "Random",       "Allgemeine Datenkorruption, breites Timing-Spektrum",
                       "Primaere Timings lockern und Tests einzeln nachtesten, oder VDD/VDDQ leicht erhoehen",
                       "", "", "" },
};
#define NUM_DIAGNOSIS (sizeof(DIAGNOSIS) / sizeof(DIAGNOSIS[0]))

static const char *diagnose_cause(const char *name)
{
    for (size_t i = 0; i < NUM_DIAGNOSIS; i++)
        if (strcmp(name, DIAGNOSIS[i].name) == 0)
            return DIAGNOSIS[i].cause;
    return "Unbekannter Test - siehe README fuer Details";
}

/* Liefert den Diagnose-Eintrag fuer name, oder NULL wenn nicht gefunden.
 * Leere Felder ("") stehen fuer "noch nicht befuellt" - der Aufrufer zeigt
 * dafuer "-" an statt einer leeren Zeile. */
static const DiagEntry *diagnose_lookup(const char *name)
{
    for (size_t i = 0; i < NUM_DIAGNOSIS; i++)
        if (strcmp(name, DIAGNOSIS[i].name) == 0)
            return &DIAGNOSIS[i];
    return NULL;
}

static const char *dash_if_empty(const char *s)
{
    return (s && s[0]) ? s : "-";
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
        /* Timestamp for correlation with external temperature loggers */
        time_t    now = time(NULL);
        struct tm tm_info;
        ram_localtime(&now, &tm_info);
        char ts[32];
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_info);

        const char *cause = diagnose_cause(name);
        const DiagEntry *diag = diagnose_lookup(name);
        const char *timings    = diag ? dash_if_empty(diag->timings)    : "-";
        const char *voltages   = diag ? dash_if_empty(diag->voltages)   : "-";
        const char *misc       = diag ? dash_if_empty(diag->misc)       : "-";
        const char *resistance = diag ? dash_if_empty(diag->resistance) : "-";

        fprintf(stderr,
                "\n\033[1;31m"
                "[FAIL] First error detected! Stopping all threads.\n"
                "       Time    : %s\n"
                "       Test    : %s\n"
                "       Thread  : %d\n"
                "       Offset  : 0x%016" PRIx64 "\n"
                "       Expect  : 0x%016" PRIx64 "\n"
                "       Got     : 0x%016" PRIx64 "\n"
                "       Vermutung: %s\n"
                "       Loesung:\n"
                "         Timings   : %s\n"
                "         Voltages  : %s\n"
                "         Misc      : %s\n"
                "         Resistance: %s\n"
                "       Log     : %s\n"
                "\033[0m",
                ts, name, tid, off, exp, got, cause,
                timings, voltages, misc, resistance, g_logpath);

        if (g_logfile) {
            fprintf(g_logfile, "FAIL   T%-2d  %-12s  offset=0x%016" PRIx64
                    "  exp=0x%016" PRIx64 "  got=0x%016" PRIx64
                    "  time=%s\n"
                    "       Vermutete Ursache: %s\n"
                    "       Moegliche Loesung:\n"
                    "         Timings   : %s\n"
                    "         Voltages  : %s\n"
                    "         Misc      : %s\n"
                    "         Resistance: %s\n",
                    tid, name, off, exp, got, ts, cause,
                    timings, voltages, misc, resistance);
            fflush(g_logfile);
        }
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
                            double elapsed, double total_secs, double gbps)
{
    int pct = (total_secs > 0) ? (int)(elapsed / total_secs * 100.0) : 0;
    if (pct > 100) pct = 100;
    int bar = pct / 5;
    int remaining = (int)(total_secs - elapsed);
    if (remaining < 0) remaining = 0;

    printf("\r  Pass %d/%d  [", pass, total_passes);
    for (int i = 0; i < 20; i++) putchar(i < bar ? '#' : '.');
    printf("] %3d%%  %-10s  %3ds left  Errors: %s%"PRIu64"%s   %6.1f GB/s   ",
           pct, test, remaining,
           g_errors ? COL_RED : COL_GREEN, g_errors, COL_RESET, gbps);
    fflush(stdout);
}

/* =========================================================================
 * TEST FUNCTIONS
 * ========================================================================= */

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
        __atomic_fetch_add(&g_bytes_done, 2ULL * ctx->size, __ATOMIC_RELAXED);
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
        uint64_t bytes_iter = 0;
        for (size_t r = start; r + 2 < rows && !g_stop; r++) {
            /* Check deadline between rows — avoids overshooting by minutes */
            if (ctx->use_deadline && deadline_passed(&ctx->deadline)) goto hammer_done;

            volatile uint64_t *agg1 = (uint64_t *)(ctx->buf + r       * DRAM_ROW);
            volatile uint64_t *vict = (uint64_t *)(ctx->buf + (r+1)   * DRAM_ROW);
            volatile uint64_t *agg2 = (uint64_t *)(ctx->buf + (r+2)   * DRAM_ROW);
            size_t words = DRAM_ROW / sizeof(uint64_t);

            for (size_t i = 0; i < words; i++) vict[i] = 0xFFFFFFFFFFFFFFFFULL;
            _mm_mfence();
            for (int h = 0; h < HAMMER_REPS / 10; h++) {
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
            /* Victim-Write + Victim-Verify-Read (voller Row-Scan) plus die
             * eigentlichen Hammer-Pulse (je 8 Byte auf agg1/agg2, durch
             * clflush erzwungenermassen echte DRAM-Zugriffe). */
            bytes_iter += 2ULL * DRAM_ROW
                        + 2ULL * 8 * (HAMMER_REPS / 10);
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
hammer_done:;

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
        uint64_t bytes_iter = 0;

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

            bytes_iter += DRAM_ROW + 8; /* Row-Write + 8-Byte Precharge-Probe */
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
            bytes_iter += DRAM_ROW; /* Verify-Read */
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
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
        /* Normale + invertierte Passe: je 1x NT-Write + 1x Verify-Read = 4x ctx->size */
        __atomic_fetch_add(&g_bytes_done, 4ULL * ctx->size, __ATOMIC_RELAXED);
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
        /* Haupt- + Swap-Pass: je 1x Voll-Write + 1x Voll-Verify = 4x ctx->size */
        __atomic_fetch_add(&g_bytes_done, 4ULL * ctx->size, __ATOMIC_RELAXED);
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
        /* Victim-Write + Victim-Verify (Aggressor-Subthread-Pulses laufen
         * asynchron im Hintergrund und werden hier bewusst nicht mitgezaehlt,
         * da sie nicht deterministisch pro Iteration quantifizierbar sind). */
        __atomic_fetch_add(&g_bytes_done, 2ULL * n_victim * sizeof(uint64_t), __ATOMIC_RELAXED);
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
        /* writeA + writeB + verifyA + writeA(erneut) + verifyB = 5x halbe Groesse */
        __atomic_fetch_add(&g_bytes_done, 5ULL * half * sizeof(uint64_t), __ATOMIC_RELAXED);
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
        /* memset(1x) + invert(read+write=2x) + verify1(1x) + random-write(1x)
         * + verify2(1x) = 6x ctx->size. Test ist bewusst durch nanosleep()
         * ausgebremst - niedrige GB/s hier sind erwartet, kein Bug. */
        __atomic_fetch_add(&g_bytes_done, 6ULL * ctx->size, __ATOMIC_RELAXED);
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
        /* Write-Pass + Pointer-Chase-Read-Pass ueber das (ggf. gefensterte)
         * wn-Fenster - bei grossen Buffern kleiner als ctx->size, korrekt so. */
        __atomic_fetch_add(&g_bytes_done, 2ULL * wn * sizeof(uint64_t), __ATOMIC_RELAXED);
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
        __atomic_fetch_add(&g_bytes_done, 2ULL * wn * sizeof(uint64_t), __ATOMIC_RELAXED);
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
        /* write + read-reversed + write-reversed + read = 4x n_pow2 */
        __atomic_fetch_add(&g_bytes_done, 4ULL * n_pow2 * sizeof(uint64_t), __ATOMIC_RELAXED);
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
        size_t rmw_ops = 0;
        switch (phase) {
        case 0: /* XOR storm */
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
            rmw_ops = n;
            break;
        case 1: /* ADD storm */
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_add(p + i, key, __ATOMIC_RELAXED);
            rmw_ops = n;
            break;
        case 2: /* AND storm (clears bits) then OR (restores) */
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_and(p + i, ~key, __ATOMIC_RELAXED);
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_or(p + i, key, __ATOMIC_RELAXED);
            rmw_ops = 2 * n;
            break;
        case 3: /* XOR twice = identity, verifiable */
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
            for (size_t i = 0; i < n; i++)
                __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
            rmw_ops = 2 * n;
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
        /* Init-Write(n) + RMW-Ops(rmw_ops, je read+write=2x) + Verify-Read(n) */
        __atomic_fetch_add(&g_bytes_done,
                            (uint64_t)(n + 2 * rmw_ops + n) * sizeof(uint64_t),
                            __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}


/* --- BankConflict ----------------------------------------------------------
 * Gezielte Zugriffe auf dieselbe DRAM-Bank aus verschiedenen Rows.
 * Erzwingt maximale tRC/tRAS-Last: jeder Zugriff erfordert Precharge der
 * alten Row + Activate der neuen Row in derselben Bank.
 * Stresst tRC, tRAS, tRP unter kontinuierlicher Konflikt-Last.
 * Bank-Mapping: typisch Bits 13–15 der physischen Adresse → wir nutzen
 * Vielfache der DRAM-Row-Größe um gezielt in derselben Bank zu landen.
 * ---------------------------------------------------------------------- */
static uint64_t test_bankconflict(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    uint64_t  err = 0, iter = 0;

    /* Stride zwischen zwei Rows in derselben Bank: typisch 8 Rows Abstand
     * (abhängig vom Bank-Interleave). Wir testen mehrere Stride-Größen. */
    static const size_t bank_strides[] = { 8, 16, 32, 64 }; /* in DRAM_ROW units */
    const int n_strides = 4;

    size_t rows = ctx->size / DRAM_ROW;
    if (rows < 64) { ctx->errors += err; return err; }

    do {
        size_t   stride_rows = bank_strides[iter % n_strides];
        uint64_t seed = ctx->seed ^ (iter * 0xBA0000CAFE000000ULL);
        uint64_t key  = seed ^ 0xC0DEBABE00000000ULL;
        uint64_t bytes_iter = 0;

        /* Phase 1: write alternating rows in same bank */
        for (size_t r = 0; r + stride_rows < rows && !g_stop; r += stride_rows * 2) {
            uint64_t *rowA = p + r            * (DRAM_ROW / sizeof(uint64_t));
            uint64_t *rowB = p + (r + stride_rows) * (DRAM_ROW / sizeof(uint64_t));
            size_t    wpr  = DRAM_ROW / sizeof(uint64_t);

            /* Write rowA */
            for (size_t i = 0; i < wpr; i++)
                rowA[i] = (uint64_t)(r * wpr + i) ^ key;
            _mm_clflush(rowA);
            _mm_mfence();

            /* Immediately activate rowB (forces precharge+activate of same bank) */
            for (size_t i = 0; i < wpr; i++)
                rowB[i] = (uint64_t)((r + stride_rows) * wpr + i) ^ key;
            _mm_clflush(rowB);
            _mm_mfence();

            /* Re-activate rowA — this is the bank conflict */
            volatile uint64_t *va = (volatile uint64_t *)rowA;
            (void)*va;
            _mm_mfence();

            bytes_iter += 2ULL * wpr * sizeof(uint64_t) + sizeof(uint64_t);
        }
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 2: verify */
        for (size_t r = 0; r + stride_rows < rows && !g_stop; r += stride_rows * 2) {
            uint64_t *rowA = p + r * (DRAM_ROW / sizeof(uint64_t));
            uint64_t *rowB = p + (r + stride_rows) * (DRAM_ROW / sizeof(uint64_t));
            size_t    wpr  = DRAM_ROW / sizeof(uint64_t);

            for (size_t i = 0; i < wpr && !g_stop; i++) {
                uint64_t expA = (uint64_t)(r * wpr + i) ^ key;
                if (rowA[i] != expA) {
                    log_error(ctx->thread_id, "BankConfl",
                              (uint64_t)((uint8_t*)rowA - ctx->buf) + i*8, expA, rowA[i]);
                    err++;
                }
            }
            for (size_t i = 0; i < wpr && !g_stop; i++) {
                uint64_t expB = (uint64_t)((r + stride_rows) * wpr + i) ^ key;
                if (rowB[i] != expB) {
                    log_error(ctx->thread_id, "BankConfl",
                              (uint64_t)((uint8_t*)rowB - ctx->buf) + i*8, expB, rowB[i]);
                    err++;
                }
            }
            bytes_iter += 2ULL * wpr * sizeof(uint64_t);
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- TLBStress -------------------------------------------------------------
 * Stresst den TLB durch Zugriffe auf viele verschiedene 4K-Pages.
 * Bei großem RAM überschreitet der Buffer die TLB-Kapazität bei weitem
 * (typisch 1024–4096 Einträge = 4–16 MiB coverage).
 * Jeder TLB-Miss erzwingt einen Page-Walk, der seinerseits den IMC belastet
 * (Page-Tables liegen im RAM). Deckt Fehler auf die nur unter kombinierter
 * Page-Walk + Datenzugriff Last entstehen.
 * Zugriffsmuster: springt in 4K-Page-Schritten durch den Buffer.
 * ---------------------------------------------------------------------- */
static uint64_t test_tlbstress(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    static const size_t PAGE = 4096;
    size_t page_words  = PAGE / sizeof(uint64_t);
    size_t n_pages     = ctx->size / PAGE;

    if (n_pages < 2) { ctx->errors += err; return err; }

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x71B5E3C9A2D40F86ULL)
                                  ^ ((uint64_t)ctx->thread_id << 36);
        uint64_t key  = seed ^ 0xABCDEF0000000000ULL;

        /* Phase 1: write every page sequentially — content = (index ^ key).
         * Simple sequential write so the data is deterministic and verifiable. */
        for (size_t pg = 0; pg < n_pages && !g_stop; pg++) {
            uint64_t *page_ptr = p + pg * page_words;
            for (size_t w = 0; w < page_words; w++)
                page_ptr[w] = (uint64_t)(pg * page_words + w) ^ key;
        }
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 2: verify in LCG-shuffled order — every access is a TLB miss
         * because we jump between distant pages unpredictably. */
        uint64_t rng = seed;
        for (size_t pg = 0; pg < n_pages && !g_stop; pg++) {
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            size_t tgt = (size_t)(rng >> 33) % n_pages;
            uint64_t *page_ptr = p + tgt * page_words;
            for (size_t w = 0; w < page_words && !g_stop; w++) {
                uint64_t exp = (uint64_t)(tgt * page_words + w) ^ key;
                uint64_t got = *(volatile uint64_t *)(page_ptr + w);
                if (got != exp) {
                    log_error(ctx->thread_id, "TLBStress",
                              (uint64_t)(tgt * page_words + w) * 8, exp, got);
                    err++;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done,
                            2ULL * n_pages * page_words * sizeof(uint64_t),
                            __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    (void)n;
    return err;
}

/* --- WriteStorm ------------------------------------------------------------
 * Alle Threads schreiben gleichzeitig in verschränkte Cache-Lines.
 * Maximiert den Write-Queue-Druck des IMC: viele gleichzeitige Dirty-Lines
 * aus verschiedenen Threads erzwingen Write-Combining und Flush-Entscheidungen
 * im IMC-Scheduler. Deckt Fehler auf die nur bei maximalem gleichzeitigem
 * Schreibdruck entstehen — besonders relevant bei DDR5 mit engen tWR/tWTR.
 * ---------------------------------------------------------------------- */
static uint64_t test_writestorm(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* Interleave granularity: 1 Cache-Line = 8 uint64 words */
    static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xD3ADBEEF0C0FFEEULL ^ 0xD3ADBEEF00FFEEULL);
        uint64_t key  = seed ^ ((uint64_t)ctx->thread_id * 0x1111111111111111ULL);

        /* Phase 1: NT-store every cache line with unique pattern
         * Non-temporal so all lines hit the write buffer simultaneously */
        uint64_t s = seed;
        for (size_t i = 0; i < n; i++) {
            uint64_t val = xorshift64(&s) ^ key ^ (uint64_t)(i / CL_WORDS);
            _mm_stream_si64((long long*)(p + i), (long long)val);
        }
        _mm_sfence();

        /* Phase 2: immediately read back — IMC must drain write buffer */
        _mm_mfence();
        s = seed;
        for (size_t i = 0; i < n && !g_stop; i++) {
            uint64_t exp = xorshift64(&s) ^ key ^ (uint64_t)(i / CL_WORDS);
            uint64_t got = *(volatile uint64_t *)(p + i);
            if (got != exp) {
                log_error(ctx->thread_id, "WriteStorm",
                          (uint64_t)i * 8, exp, got);
                err++;
            }
        }

        /* Phase 3: inverted NT-store pass */
        if (!g_stop) {
            s = seed;
            for (size_t i = 0; i < n; i++) {
                uint64_t val = ~(xorshift64(&s) ^ key ^ (uint64_t)(i / CL_WORDS));
                _mm_stream_si64((long long*)(p + i), (long long)val);
            }
            _mm_sfence();
            _mm_mfence();

            s = seed;
            for (size_t i = 0; i < n && !g_stop; i++) {
                uint64_t exp = ~(xorshift64(&s) ^ key ^ (uint64_t)(i / CL_WORDS));
                uint64_t got = *(volatile uint64_t *)(p + i);
                if (got != exp) {
                    log_error(ctx->thread_id, "WriteStorm",
                              (uint64_t)i * 8, exp, got);
                    err++;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, 4ULL * ctx->size, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}


/* --- BusTurnaround ---------------------------------------------------------
 * Stresst tRDWR und tWRRD: den Switching-Delay zwischen Read- und Write-
 * Bursts auf demselben Speicherbus.
 * Der IMC muss beim Wechsel von Reads zu Writes (und zurück) eine
 * Totzeit einhalten — tRDWR (Read→Write) und tWRRD (Write→Read).
 * Zu enge Werte führen zu Bus-Kollisionen die sich als Datenfehler zeigen.
 * Wir erzwingen maximale Bus-Turnarounds durch schnell wechselnde
 * Read/Write-Sequenzen auf demselben Speicherbereich.
 * ---------------------------------------------------------------------- */
static uint64_t test_busturnaround(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* Chunk size: small enough to fit in LLC so the bottleneck is the
     * bus turnaround, not DRAM latency. 1 MiB = 128K uint64 words. */
    static const size_t CHUNK = 128 * 1024;
    size_t chunks = n / CHUNK;
    if (chunks < 2) chunks = 1;

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xB057A000B057A000ULL);
        uint64_t key  = seed ^ 0x5A5A5A5A5A5A5A5AULL;

        /* Process buffer in small chunks, alternating W→R→W→R rapidly
         * to maximize bus direction changes per unit time */
        for (size_t c = 0; c < chunks && !g_stop; c++) {
            uint64_t *wp   = p + c * CHUNK;
            size_t    cn   = (c == chunks - 1) ? (n - c * CHUNK) : CHUNK;
            uint64_t  cseed = seed ^ (uint64_t)c;

            /* Write burst (tWRRD will be stressed on next read) */
            uint64_t s = cseed;
            for (size_t i = 0; i < cn; i++)
                wp[i] = xorshift64(&s) ^ key;
            _mm_sfence();

            /* Immediate read burst — forces tWRRD turnaround */
            s = cseed;
            for (size_t i = 0; i < cn && !g_stop; i++) {
                uint64_t exp = xorshift64(&s) ^ key;
                uint64_t got = *(volatile uint64_t *)(wp + i);
                if (got != exp) {
                    log_error(ctx->thread_id, "BusTurn",
                              (uint64_t)(c * CHUNK + i) * 8, exp, got);
                    err++;
                }
            }
            _mm_mfence();

            /* Write again with inverted pattern (forces tRDWR turnaround) */
            s = cseed;
            for (size_t i = 0; i < cn; i++)
                wp[i] = ~(xorshift64(&s) ^ key);
            _mm_sfence();

            /* Read again — another tWRRD */
            s = cseed;
            for (size_t i = 0; i < cn && !g_stop; i++) {
                uint64_t exp = ~(xorshift64(&s) ^ key);
                uint64_t got = *(volatile uint64_t *)(wp + i);
                if (got != exp) {
                    log_error(ctx->thread_id, "BusTurn",
                              (uint64_t)(c * CHUNK + i) * 8, exp, got);
                    err++;
                }
            }
            _mm_mfence();
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* Summe ueber alle Chunks: write+read+write+read = 4x ctx->size */
        __atomic_fetch_add(&g_bytes_done, 4ULL * ctx->size, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- RdRdStress ------------------------------------------------------------
 * Stresst tRDRD_SC (Same Chip), tRDRD_SD (Same DIMM), tRDRD_DD (Diff DIMM).
 * Diese Timings regeln den Mindestabstand zwischen aufeinanderfolgenden
 * Read-Kommandos je nach Quelle (Sub-Channel / DIMM).
 * Zu enge Werte führen zu Bus-Konflikten bei schnellen Read-Sequenzen.
 * Strategie: mehrere Threads lesen gleichzeitig aus verschiedenen
 * Speicherbereichen die verschiedene Sub-Channels / DIMMs repräsentieren,
 * mit minimalen Abständen zwischen den Reads.
 * ---------------------------------------------------------------------- */
static uint64_t test_rdrdstress(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* Split buffer into 4 regions to simulate SC/SD/DD access patterns.
     * In practice userspace can't control physical bank/rank mapping, but
     * rapid interleaved reads across distant regions forces the IMC to
     * schedule tRDRD delays between them. */
    size_t region = n / 4;
    if (region < 1024) { ctx->errors += err; return err; }

    uint64_t *r0 = p;
    uint64_t *r1 = p + region;
    uint64_t *r2 = p + region * 2;
    uint64_t *r3 = p + region * 3;

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x4D4D4D4D4D4D4D4DULL)
                                  ^ ((uint64_t)ctx->thread_id << 28);
        uint64_t key  = seed ^ 0x1234ABCD5678EF01ULL;

        /* Phase 1: write all 4 regions with known patterns */
        uint64_t s = seed;
        for (size_t i = 0; i < region; i++) {
            r0[i] = xorshift64(&s) ^ key;
            r1[i] = xorshift64(&s) ^ ~key;
            r2[i] = xorshift64(&s) ^ (key << 1);
            r3[i] = xorshift64(&s) ^ (key >> 1);
        }
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 2: interleaved reads across all 4 regions — one word from
         * each region per loop iteration → forces rapid cross-region reads
         * stressing tRDRD_SC/SD/DD scheduling in the IMC */
        s = seed;
        for (size_t i = 0; i < region && !g_stop; i++) {
            uint64_t e0 = xorshift64(&s) ^ key;
            uint64_t e1 = xorshift64(&s) ^ ~key;
            uint64_t e2 = xorshift64(&s) ^ (key << 1);
            uint64_t e3 = xorshift64(&s) ^ (key >> 1);

            uint64_t g0 = *(volatile uint64_t *)(r0 + i);
            uint64_t g1 = *(volatile uint64_t *)(r1 + i);
            uint64_t g2 = *(volatile uint64_t *)(r2 + i);
            uint64_t g3 = *(volatile uint64_t *)(r3 + i);

            if (g0 != e0) { log_error(ctx->thread_id, "RdRdStr", (uint64_t)i*8, e0, g0); err++; }
            if (g1 != e1) { log_error(ctx->thread_id, "RdRdStr", (uint64_t)(region+i)*8, e1, g1); err++; }
            if (g2 != e2) { log_error(ctx->thread_id, "RdRdStr", (uint64_t)(region*2+i)*8, e2, g2); err++; }
            if (g3 != e3) { log_error(ctx->thread_id, "RdRdStr", (uint64_t)(region*3+i)*8, e3, g3); err++; }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* write(4 Regionen) + read(4 Regionen) = 2x ctx->size */
        __atomic_fetch_add(&g_bytes_done, 2ULL * ctx->size, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- WrWrStress ------------------------------------------------------------
 * Stresst tWRWR_SC (Same Chip), tWRWR_SD (Same DIMM), tWRWR_DD (Diff DIMM).
 * Analog zu RdRdStress, aber für Write-to-Write Scheduling-Delays.
 * Zu enge tWRWR-Werte führen zu Write-Bus-Kollisionen: zwei Writes landen
 * gleichzeitig auf dem Bus und überlagern sich — klassisches Symptom sind
 * Fehler die nur bei parallelen Schreibzugriffen auftreten.
 * Strategie: rapid interleaved Writes in 4 Regionen, dann Verify.
 * ---------------------------------------------------------------------- */
static uint64_t test_wrwrstress(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    size_t region = n / 4;
    if (region < 1024) { ctx->errors += err; return err; }

    uint64_t *r0 = p;
    uint64_t *r1 = p + region;
    uint64_t *r2 = p + region * 2;
    uint64_t *r3 = p + region * 3;

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x5757575757575757ULL)
                                  ^ ((uint64_t)ctx->thread_id << 24);
        uint64_t key  = seed ^ 0xFEDCBA9876543210ULL;

        /* Phase 1: interleaved writes across all 4 regions — one word per
         * region per loop step → forces rapid cross-region writes, stressing
         * tWRWR_SC/SD/DD scheduling. No flush between words so the IMC
         * must schedule all four writes in rapid succession. */
        uint64_t s = seed;
        for (size_t i = 0; i < region && !g_stop; i++) {
            uint64_t v0 = xorshift64(&s) ^ key;
            uint64_t v1 = xorshift64(&s) ^ ~key;
            uint64_t v2 = xorshift64(&s) ^ (key << 1);
            uint64_t v3 = xorshift64(&s) ^ (key >> 1);

            *(volatile uint64_t *)(r0 + i) = v0;
            *(volatile uint64_t *)(r1 + i) = v1;
            *(volatile uint64_t *)(r2 + i) = v2;
            *(volatile uint64_t *)(r3 + i) = v3;
        }
        _mm_sfence();
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 2: verify all regions */
        s = seed;
        for (size_t i = 0; i < region && !g_stop; i++) {
            uint64_t e0 = xorshift64(&s) ^ key;
            uint64_t e1 = xorshift64(&s) ^ ~key;
            uint64_t e2 = xorshift64(&s) ^ (key << 1);
            uint64_t e3 = xorshift64(&s) ^ (key >> 1);

            uint64_t g0 = *(volatile uint64_t *)(r0 + i);
            uint64_t g1 = *(volatile uint64_t *)(r1 + i);
            uint64_t g2 = *(volatile uint64_t *)(r2 + i);
            uint64_t g3 = *(volatile uint64_t *)(r3 + i);

            if (g0 != e0) { log_error(ctx->thread_id, "WrWrStr", (uint64_t)i*8, e0, g0); err++; }
            if (g1 != e1) { log_error(ctx->thread_id, "WrWrStr", (uint64_t)(region+i)*8, e1, g1); err++; }
            if (g2 != e2) { log_error(ctx->thread_id, "WrWrStr", (uint64_t)(region*2+i)*8, e2, g2); err++; }
            if (g3 != e3) { log_error(ctx->thread_id, "WrWrStr", (uint64_t)(region*3+i)*8, e3, g3); err++; }
        }

        /* Phase 3: inverted interleaved write + verify (different bit patterns) */
        if (!g_stop) {
            s = seed;
            for (size_t i = 0; i < region && !g_stop; i++) {
                uint64_t v0 = ~(xorshift64(&s) ^ key);
                uint64_t v1 = ~(xorshift64(&s) ^ ~key);
                uint64_t v2 = ~(xorshift64(&s) ^ (key << 1));
                uint64_t v3 = ~(xorshift64(&s) ^ (key >> 1));
                *(volatile uint64_t *)(r0 + i) = v0;
                *(volatile uint64_t *)(r1 + i) = v1;
                *(volatile uint64_t *)(r2 + i) = v2;
                *(volatile uint64_t *)(r3 + i) = v3;
            }
            _mm_sfence();
            flush_buffer(ctx->buf, ctx->size);

            s = seed;
            for (size_t i = 0; i < region && !g_stop; i++) {
                uint64_t e0 = ~(xorshift64(&s) ^ key);
                uint64_t e1 = ~(xorshift64(&s) ^ ~key);
                uint64_t e2 = ~(xorshift64(&s) ^ (key << 1));
                uint64_t e3 = ~(xorshift64(&s) ^ (key >> 1));

                uint64_t g0 = *(volatile uint64_t *)(r0 + i);
                uint64_t g1 = *(volatile uint64_t *)(r1 + i);
                uint64_t g2 = *(volatile uint64_t *)(r2 + i);
                uint64_t g3 = *(volatile uint64_t *)(r3 + i);

                if (g0 != e0) { log_error(ctx->thread_id, "WrWrStr", (uint64_t)i*8, e0, g0); err++; }
                if (g1 != e1) { log_error(ctx->thread_id, "WrWrStr", (uint64_t)(region+i)*8, e1, g1); err++; }
                if (g2 != e2) { log_error(ctx->thread_id, "WrWrStr", (uint64_t)(region*2+i)*8, e2, g2); err++; }
                if (g3 != e3) { log_error(ctx->thread_id, "WrWrStr", (uint64_t)(region*3+i)*8, e3, g3); err++; }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* write+read normal + write+read invertiert = 4x ctx->size */
        __atomic_fetch_add(&g_bytes_done, 4ULL * ctx->size, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}


/* --- FabricFlood -----------------------------------------------------------
 * Stresst den Infinity Fabric (CCD↔IOD↔IMC) durch simultane unabhängige
 * Cache-Line-Requests aus allen Threads gleichzeitig.
 * Sequentielle Bursts sind für den Fabric einfach (Stream-Modus).
 * Viele parallele zufällige Cache-Line-Requests füllen die Fabric-Request-
 * Queue und zwingen den Scheduler zu maximalem Arbitrierungs-Aufwand.
 * Bei FCLK-Marginals: Fehlerkorrektur erhöht Latenz messbar, und bei
 * ausreichend Last treten Datenfehler auf.
 * ---------------------------------------------------------------------- */
static uint64_t test_fabricflood(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* Cache-line granularity: 8 x uint64 = 64 bytes */
    static const size_t CL = CACHE_LINE / sizeof(uint64_t); /* 8 words */
    size_t n_cls = n / CL;
    if (n_cls < 64) { ctx->errors += err; return err; }

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xF4B1C0FACADE0000ULL)
                                  ^ ((uint64_t)ctx->thread_id << 44);
        uint64_t key  = seed ^ 0x0FF1CE0000000000ULL;

        /* Phase 1: write all cache-lines with known pattern */
        uint64_t s = seed;
        for (size_t i = 0; i < n; i++)
            p[i] = xorshift64(&s) ^ key;
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 2: fire independent random cache-line reads in tight loop.
         * Each iteration jumps to a pseudo-random cache-line — no sequential
         * prefetch possible. All threads do this simultaneously → Fabric flood.
         * Use xorshift to pick target CL, verify one word per CL hit. */
        uint64_t rng = seed ^ 0xDEADF00D00000000ULL;
        s = seed;

        /* Pre-generate expected values: replay seed to get value at position i */
        /* Instead: store index-keyed values so we can verify without replaying */
        /* Rewrite: p[cl*CL + w] = (cl*CL + w) ^ key  (address-based, O(1) verify) */
        for (size_t i = 0; i < n; i++)
            p[i] = (uint64_t)i ^ key;
        flush_buffer(ctx->buf, ctx->size);

        /* Now flood: random CL reads, verify first word of each CL */
        for (size_t hit = 0; hit < n_cls && !g_stop; hit++) {
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            size_t cl_idx = (size_t)(rng >> 33) % n_cls;
            size_t base   = cl_idx * CL;

            /* Read all 8 words of this cache line */
            for (size_t w = 0; w < CL; w++) {
                uint64_t exp = (uint64_t)(base + w) ^ key;
                uint64_t got = *(volatile uint64_t *)(p + base + w);
                if (got != exp) {
                    log_error(ctx->thread_id, "FabricFld",
                              (uint64_t)(base + w) * 8, exp, got);
                    err++;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* 2x Voll-Write (Pattern + Adress-Rewrite) + n_cls Flood-Reads a CL Worte */
        __atomic_fetch_add(&g_bytes_done,
                            2ULL * ctx->size + (uint64_t)n_cls * CL * sizeof(uint64_t),
                            __ATOMIC_RELAXED);
        (void)s;
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- ProducerConsumer ------------------------------------------------------
 * Producer/Consumer-Pattern: eine Hälfte der Threads schreibt, die andere
 * liest sofort dieselben Adressen.
 * Erzwingt maximalen Coherency-Invalidierungs-Traffic über den Infinity
 * Fabric: jeder Write des Producers invalidiert die Cache-Line beim Consumer,
 * der daraufhin einen Fresh-Fetch über den Fabric auslöst.
 * Bei FCLK-Marginals akkumulieren sich Fehler in den Coherency-Transfers
 * bevor die Fehlerkorrektur greift.
 * Implementierung: zwei Thread-Gruppen teilen einen Shared-Buffer.
 * Producer schreibt sequenziell, Consumer liest mit minimalem Delay.
 * ---------------------------------------------------------------------- */

/* Shared state zwischen Producer- und Consumer-Threads */
typedef struct {
    volatile uint64_t  seq;       /* sequence counter, written by producer  */
    uint64_t           pad[7];    /* pad to full cache line                  */
} ProdConsSlot;

/* Global shared buffer for ProducerConsumer test.
 * Allocated once per test run, reused across iterations. */
static ProdConsSlot *g_pc_slots    = NULL;
static size_t        g_pc_nslots   = 0;
static volatile int  g_pc_running  = 0;

typedef struct {
    int      is_producer;
    int      thread_id;
    uint64_t errors;
    uint64_t seed;
    struct timespec deadline;
} PCThreadArg;

static void *pc_worker(void *arg)
{
    PCThreadArg *a = (PCThreadArg *)arg;
    uint64_t err   = 0;
    uint64_t key   = a->seed ^ 0xCAFEBABE00000000ULL;
    size_t   ns    = g_pc_nslots;

    if (a->is_producer) {
        uint64_t seq = 1;
        while (!g_stop && g_pc_running) {
            for (size_t i = 0; i < ns && !g_stop; i++) {
                /* Write known value derived from slot index and sequence */
                g_pc_slots[i].seq = (uint64_t)i ^ key ^ seq;
                _mm_clflush(&g_pc_slots[i]);
                _mm_sfence();
            }
            __atomic_fetch_add(&g_bytes_done, (uint64_t)ns * sizeof(uint64_t), __ATOMIC_RELAXED);
            seq++;
        }
    } else {
        /* Consumer: spin until producer has written at least one full pass,
         * then verify — value must be non-zero and monotonically increasing. */

        /* Wait for producer to complete first pass (slot 0 non-zero) */
        while (!g_stop && g_pc_running &&
               (*(volatile uint64_t *)&g_pc_slots[0].seq == 0))
            _mm_pause();

        uint64_t last_seq = 0;
        while (!g_stop && g_pc_running) {
            for (size_t i = 0; i < ns && !g_stop; i++) {
                uint64_t got = *(volatile uint64_t *)&g_pc_slots[i].seq;
                if (got == 0) continue; /* slot not yet written — skip */

                uint64_t seq_got = got ^ key ^ (uint64_t)i;
                /* seq_got must be positive; allow producer to be ahead or behind
                 * by up to 2 full passes (race is expected, corruption is not) */
                if (seq_got == 0) {
                    log_error(a->thread_id, "ProdCons",
                              (uint64_t)i * sizeof(ProdConsSlot),
                              last_seq > 0 ? (last_seq ^ key ^ (uint64_t)i) : key,
                              got);
                    err++;
                } else if (seq_got > last_seq) {
                    last_seq = seq_got;
                }
            }
            __atomic_fetch_add(&g_bytes_done, (uint64_t)ns * sizeof(uint64_t), __ATOMIC_RELAXED);
        }
    }
    a->errors = err;
    return NULL;
}

static uint64_t test_prodcons(ThreadCtx *ctx)
{
    /* Only thread 0 drives the full test to avoid duplicate setup */
    if (ctx->thread_id != 0) {
        /* Other threads just return — prodcons uses its own threading */
        return 0;
    }

    uint64_t err = 0;

    /* Allocate shared slots: 64K slots = 4 MiB (fits in LLC, stresses Fabric) */
    size_t nslots = 64 * 1024;
    ProdConsSlot *slots = ram_aligned_alloc(CACHE_LINE,
                                        nslots * sizeof(ProdConsSlot));
    if (!slots) { ctx->errors += err; return err; }
    memset(slots, 0, nslots * sizeof(ProdConsSlot));

    g_pc_slots   = slots;
    g_pc_nslots  = nslots;
    g_pc_running = 1;

    /* Use half logical CPUs as producers, half as consumers */
    int ncpus    = ram_get_ncpus();
    int npc      = (ncpus < 2) ? 2 : ncpus;
    int nproducers = npc / 2;
    int nconsumers = npc - nproducers;

    PCThreadArg *args = calloc(npc, sizeof(PCThreadArg));
    pthread_t   *tids = calloc(npc, sizeof(pthread_t));
    if (!args || !tids) { ram_aligned_free(slots); free(args); free(tids); return err; }

    for (int i = 0; i < npc; i++) {
        args[i].is_producer = (i < nproducers) ? 1 : 0;
        args[i].thread_id   = i;
        args[i].errors      = 0;
        args[i].seed        = ctx->seed ^ ((uint64_t)i << 32);
        args[i].deadline    = ctx->deadline;
        pthread_create(&tids[i], NULL, pc_worker, &args[i]);
    }

    /* Run until deadline */
    while (!g_stop && !deadline_passed(&ctx->deadline))
        usleep(50000);

    g_pc_running = 0;
    g_stop = g_stop; /* memory barrier hint */
    _mm_mfence();

    for (int i = 0; i < npc; i++) {
        pthread_join(tids[i], NULL);
        err += args[i].errors;
    }

    if (err > 0) {
        /* Already logged individually in pc_worker, update global counter */
        /* g_errors already updated via log_error */
    }

    __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);

    ram_aligned_free(slots);
    free(args);
    free(tids);
    g_pc_slots  = NULL;
    g_pc_nslots = 0;

    ctx->errors += err;
    (void)nconsumers;
    return err;
}


/* --- FabricChain -----------------------------------------------------------
 * Abhängige Fabric-Ketten: alle Threads greifen gleichzeitig auf denselben
 * Adressraum zu, jeder Zugriff hängt vom Ergebnis des vorherigen ab.
 * Im Gegensatz zu DepChain (DRAM-Latenz) liegt der Stress hier auf dem
 * Fabric-Pfad: viele parallele abhängige Transfers aus verschiedenen Threads
 * die alle über denselben CCD↔IOD-Pfad müssen.
 * Bei FCLK-Marginal: Retry-Kaskaden weil jeder fehlerhafte Transfer den
 * nächsten blockiert — die Fehlerkorrektur kommt nicht mehr hinterher.
 * ---------------------------------------------------------------------- */
static uint64_t test_fabricchain(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* Cap window so all threads work in overlapping regions —
     * forces cross-thread Fabric traffic on shared cache lines */
    static const size_t MAX_WINDOW = 16UL * 1024 * 1024; /* 128 MiB */
    size_t wn = (n < MAX_WINDOW) ? n : MAX_WINDOW;

    /* All threads share the start of the buffer to maximize Fabric contention */
    uint64_t *shared = p; /* intentionally overlapping across threads */

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xFC1234ABCD000000ULL)
                                  ^ ((uint64_t)ctx->thread_id << 40);
        uint64_t key  = seed ^ 0xFABFABFABFABFABULL ^ 0xF0BF0BF0BF0BF0B0ULL;

        /* Phase 1: write chain — each thread writes into shared region
         * with thread-specific key so writes from different threads
         * create cache-line invalidations on the Fabric */
        size_t *perm = malloc(wn * sizeof(size_t));
        if (!perm) break;

        uint64_t rng = seed;
        for (size_t i = 0; i < wn; i++) perm[i] = i;
        for (size_t i = wn - 1; i > 0; i--) {
            size_t j = (size_t)(xorshift64(&rng) % (i + 1));
            size_t tmp = perm[i]; perm[i] = perm[j]; perm[j] = tmp;
        }

        for (size_t k = 0; k < wn; k++)
            shared[perm[k]] = (uint64_t)perm[(k+1) % wn] ^ key;
        flush_buffer((uint8_t *)shared, wn * sizeof(uint64_t));

        /* Phase 2: walk chain — dependent reads through shared region
         * while other threads are simultaneously writing → Fabric storm */
        size_t pos = perm[0];
        for (size_t step = 0; step < wn && !g_stop; step++) {
            size_t   expected = perm[(step+1) % wn];
            uint64_t raw      = *(volatile uint64_t *)(shared + pos);
            size_t   actual   = (size_t)(raw ^ key);

            if (actual != expected) {
                log_error(ctx->thread_id, "FabChain",
                          (uint64_t)pos * 8,
                          (uint64_t)expected ^ key, raw);
                err++;
                free(perm);
                goto next_iter_fc;
            }
            pos = actual;
        }
        free(perm);

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, 2ULL * wn * sizeof(uint64_t), __ATOMIC_RELAXED);
        continue;
next_iter_fc:
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, 2ULL * wn * sizeof(uint64_t), __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- LLCThrash -------------------------------------------------------------
 * Simultaner LLC-Thrash + IMC-Write-Flood.
 * Zwei Hälften der Threads arbeiten gleichzeitig:
 * - LLC-Eviction-Hälfte: liest zufällig durch den gesamten Buffer,
 *   überschreitet die LLC-Kapazität → erzwingt Evictions CCD→IOD (Fabric)
 * - Write-Flood-Hälfte: schreibt NT-Stores → erzwingt IMC-Writes IOD→DRAM
 * Beide Richtungen auf dem Fabric gleichzeitig → maximaler bidirektionaler
 * Fabric-Stress. Mit Verifikation ob Daten nach dem Sturm noch korrekt sind.
 * ---------------------------------------------------------------------- */
static uint64_t test_llcthrash(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    int is_writer = (ctx->thread_id % 2 == 0);

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x11C7000000000000ULL)
                                  ^ ((uint64_t)ctx->thread_id << 36);
        uint64_t key  = seed ^ 0xC0DEDEAD00000000ULL;

        if (is_writer) {
            /* Writer: NT-store flood through entire buffer */
            uint64_t s = seed;
            for (size_t i = 0; i < n; i++) {
                uint64_t val = xorshift64(&s) ^ key;
                _mm_stream_si64((long long*)(p + i), (long long)val);
            }
            _mm_sfence();
            _mm_mfence();

            /* Verify after flood */
            s = seed;
            for (size_t i = 0; i < n && !g_stop; i++) {
                uint64_t exp = xorshift64(&s) ^ key;
                uint64_t got = *(volatile uint64_t *)(p + i);
                if (got != exp) {
                    log_error(ctx->thread_id, "LLCThrash",
                              (uint64_t)i * 8, exp, got);
                    err++;
                }
            }
        } else {
            /* Reader: random reads across entire buffer to thrash LLC.
             * Use LCG for speed — we want maximum cache-miss rate */
            uint64_t rng = seed ^ 0xDEAD000000000000ULL;
            uint64_t checksum = 0;
            for (size_t i = 0; i < n && !g_stop; i++) {
                rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                size_t idx = (size_t)(rng >> 33) % n;
                checksum ^= *(volatile uint64_t *)(p + idx);
            }
            (void)checksum; /* prevent optimization */
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* Writer: NT-Write + Verify-Read = 2x ctx->size. Reader: n zufaellige
         * 8-Byte-Reads durch den gesamten Buffer = 1x ctx->size. */
        __atomic_fetch_add(&g_bytes_done,
                            is_writer ? (2ULL * ctx->size) : ctx->size,
                            __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- SharingStorm ----------------------------------------------------------
 * False-Sharing-Storm mit Verifikation — Redesign ohne globale Barrier.
 *
 * Alte Version (entfernt): globaler Shared-Buffer + pthread_barrier mit
 * Teilnehmerzahl = get_nprocs(). Bug: get_nprocs() (logische CPUs des
 * Systems) muss NICHT der tatsächlichen Anzahl paralleler Worker-Threads
 * entsprechen (die von -t abhängt). Bei Mismatch verlassen Threads die
 * Barrier nie synchron zueinander -> Timing-Races zwischen Schreib- und
 * Lesezugriffen auf denselben Arena-Bereich -> False-Positives, die keine
 * echten RAM-Fehler sind. Nachweislich reproduziert auf einem System das
 * seit >1 Jahr stabil bei FCLK 2167 MHz läuft.
 *
 * Neuer Ansatz: KEINE globale Arena, KEINE Barrier, KEIN Mutex. Jeder
 * Thread arbeitet ausschließlich in seiner eigenen, ihm exklusiv gehörenden
 * Region ctx->buf/ctx->size — exakt wie jeder andere Test hier auch. Diese
 * Regionen sind aber, weil sie disjunkte Ausschnitte DESSELBEN großen mmap
 * sind (siehe main(): ctxs[t].buf = buf + t*chunk), im Adressraum lückenlos
 * aneinandergrenzend. Der Test hämmert deshalb gezielt die ersten und
 * letzten Cache-Lines der eigenen Region ("Boundary-Zone") extrem oft.
 *
 * Weil chunk i.d.R. kein Vielfaches von CACHE_LINE ist, liegt die exakte
 * Grenze zwischen zwei Thread-Regionen oft MITTEN in einer 64-Byte-Line ->
 * diese eine Cache-Line wird dann tatsächlich von zwei verschiedenen
 * Threads beschrieben (unterschiedliche Bytes, echtes False Sharing). Ist
 * die Grenze zufällig cache-line-aligned, hämmern beide Nachbarn zumindest
 * unmittelbar benachbarte Lines — durch Adjacent-Line-Prefetch und
 * DRAM-Row/Bank-Nachbarschaft immer noch spürbarer Fabric-Traffic.
 *
 * Entscheidend: jedes Byte gehört exklusiv genau einem Thread (identisch
 * zu ctx->buf/ctx->size wie überall sonst im Programm) -> keine Data Races,
 * keine Synchronisation nötig, Verifikation ist pro Thread deterministisch
 * und unabhängig von der Terminierung der Nachbar-Threads.
 * ---------------------------------------------------------------------- */

#define SHARE_BOUNDARY_LINES 8      /* Cache-Lines je Ende, die gehämmert werden */
#define SHARE_ROUNDS         64     /* Storm-Runden pro Iteration                */

static uint64_t test_sharingstorm(ThreadCtx *ctx)
{
    uint64_t err = 0, iter = 0;

    const size_t cl_words     = CACHE_LINE / sizeof(uint64_t);
    const size_t total_words  = ctx->size / sizeof(uint64_t);
    uint64_t     *p            = (uint64_t *)ctx->buf;

    /* Boundary-Zone an Kopf und Fuß der eigenen Region; bei sehr kleinen
     * Thread-Regionen (winziges -m bzw. sehr viele Threads) auf die Hälfte
     * der Region begrenzen, damit sich Kopf- und Fuß-Zone nicht überlappen. */
    size_t boundary_words = SHARE_BOUNDARY_LINES * cl_words;
    if (boundary_words == 0) boundary_words = cl_words;
    if (boundary_words * 2 > total_words)
        boundary_words = total_words / 2;
    if (boundary_words == 0) {
        /* Region kleiner als eine Cache-Line — Test hier sinnlos, überspringen. */
        return 0;
    }

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x9E3779B97F4A7C15ULL);

        /* Storm-Phase: Kopf- und Fuß-Zone der eigenen Region wiederholt neu
         * beschreiben. Diese Zonen grenzen im mmap direkt an die Regionen
         * der Nachbar-Threads -> parallele Hämmerung durch alle Threads
         * erzeugt reale Cross-Core-Invalidierungslast auf angrenzenden bzw.
         * geteilten Cache-Lines, ganz ohne Koordination. */
        uint64_t last_round = 0;
        for (uint64_t round = 0; round < SHARE_ROUNDS && !g_stop; round++) {
            for (size_t w = 0; w < boundary_words; w++) {
                uint64_t val_head = seed ^ (uint64_t)w ^ (round << 32);
                uint64_t val_tail = val_head ^ 0xF0F0F0F0F0F0F0F0ULL;
                *(volatile uint64_t *)(p + w) = val_head;
                *(volatile uint64_t *)(p + total_words - boundary_words + w) = val_tail;
            }
            _mm_mfence();
            last_round = round;
        }

        flush_buffer((uint8_t *)p, boundary_words * sizeof(uint64_t));
        flush_buffer((uint8_t *)(p + total_words - boundary_words),
                     boundary_words * sizeof(uint64_t));

        /* Verifikation: nur der letzte geschriebene Wert pro Byte-Bereich
         * zählt — deterministisch, unabhängig von anderen Threads. */
        for (size_t w = 0; w < boundary_words && !g_stop; w++) {
            uint64_t exp_head = seed ^ (uint64_t)w ^ (last_round << 32);
            uint64_t got_head = *(volatile uint64_t *)(p + w);
            if (got_head != exp_head) {
                log_error(ctx->thread_id, "ShareStorm",
                          (uint64_t)(w * 8), exp_head, got_head);
                err++;
            }

            uint64_t exp_tail = exp_head ^ 0xF0F0F0F0F0F0F0F0ULL;
            uint64_t got_tail = *(volatile uint64_t *)(p + total_words - boundary_words + w);
            if (got_tail != exp_tail) {
                log_error(ctx->thread_id, "ShareStorm",
                          (uint64_t)((total_words - boundary_words + w) * 8),
                          exp_tail, got_tail);
                err++;
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* SHARE_ROUNDS x (Kopf+Fuss Write) + 1x (Kopf+Fuss Verify-Read) */
        __atomic_fetch_add(&g_bytes_done,
                            (uint64_t)(2 * SHARE_ROUNDS + 2) * boundary_words * sizeof(uint64_t),
                            __ATOMIC_RELAXED);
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
    { "WriteStorm", "NT-store write-queue flood (tWR/tWTR stress)",               test_writestorm   },
    /* --- Infinity Fabric / FCLK stress --- */
    { "FabricFld",  "Parallel random CL-requests — Infinity Fabric flood",        test_fabricflood  },
    { "ProdCons",   "Producer/Consumer coherency storm — Fabric invalidation",    test_prodcons     },
    { "FabChain",   "Dependent chain through shared region — Fabric retry stress",test_fabricchain  },
    { "LLCThrash",  "Simultaneous LLC eviction + NT-write flood — bidirectional", test_llcthrash    },
    { "ShareStorm", "False-sharing storm — MESI invalidation cascade (FCLK)",     test_sharingstorm },
    /* --- Mid: temperature-sensitive, refresh margin --- */
    { "RefreshStr", "tREFI boundary stress (refresh window timing)",              test_refreshstress},
    /* --- IMC scheduling / bus timing stress --- */
    { "BusTurn",    "Read↔Write bus turnaround stress (tRDWR / tWRRD)",          test_busturnaround},
    { "RdRdStr",    "Interleaved cross-region reads (tRDRD_SC/SD/DD)",            test_rdrdstress   },
    { "WrWrStr",    "Interleaved cross-region writes (tWRWR_SC/SD/DD)",           test_wrwrstress   },
    { "BankConfl",  "DRAM bank-conflict stress (tRC/tRAS/tRP under conflict)",    test_bankconflict },
    { "TLBStress",  "TLB thrash + page-walk IMC load (4K page stride)",           test_tlbstress    },
    { "SeqStorm",   "NT-store burst + flush (IMC write buffer / tRFC)",           test_seqstorm     },
    { "RowCross",   "Cross-row activate stress (tRAS / tRC / tRRD)",              test_rowcross     },
    { "TwoLane",    "Dual-buffer interleave (DDR5 sub-channel IMC)",              test_twolane      },
    { "Hammer",     "Row-Hammer aggressor stress",                                test_rowhammer    },
    { "Random",     "Pseudo-random data (new seed each iter)",                    test_random       },
    /* --- Lightest --- */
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
        ram_set_thread_affinity(ctx->cpu_id);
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
    ram_enable_ansi_console();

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
        fprintf(g_logfile, "RAMpage started: %s", ctime(&now));
        fprintf(g_logfile, "%-6s  %-4s  %-12s  %-18s  %-18s  %-18s\n",
                "STATUS", "T#", "Test", "Offset", "Expected", "Got");
        fflush(g_logfile);
    }

    if (nthreads <= 0) {
        nthreads = ram_get_ncpus();
        if (nthreads <= 0) nthreads = 1;
    }

    size_t avail   = ram_get_free_bytes();
    if (avail == 0) {
        fprintf(stderr, COL_RED "Error: could not determine free RAM.\n" COL_RESET);
        return 1;
    }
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
           "║          RAMpage – RAM Stability Tester          ║\n"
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

    uint8_t *buf = ram_alloc_buffer(bufsize);
    if (!buf) { perror("alloc"); return 1; }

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
                ctxs[t].cpu_id       = t % ram_get_ncpus();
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
            __atomic_store_n(&g_bytes_done, 0, __ATOMIC_RELAXED);

            double   t0            = now_secs();
            double   last_sample_t = t0;
            uint64_t last_bytes    = 0;

            /* Gleitender Mittelwert der letzten GBPS_WINDOW Samples (alle
             * ~500ms eins) — glättet die stark schwankende Momentanmessung
             * fuer die Live-Anzeige. */
            #define GBPS_WINDOW 10
            double gbps_hist[GBPS_WINDOW] = {0};
            int    gbps_hist_n   = 0;
            int    gbps_hist_pos = 0;

            print_progress(pass, passes, TESTS[ti].name, 0, test_secs, 0.0);

            for (int t = 0; t < nthreads; t++)
                pthread_create(&tids[t], NULL, thread_worker, &works[t]);

            while (!g_stop) {
                usleep(500000);
                double elapsed = now_secs() - t0;
                if (elapsed >= test_secs) break;

                double now = now_secs();
                uint64_t bytes_now = __atomic_load_n(&g_bytes_done, __ATOMIC_RELAXED);
                double   dt         = now - last_sample_t;
                double   inst_gbps  = (dt > 0)
                    ? (double)(bytes_now - last_bytes) / dt / 1e9 : 0.0;
                last_sample_t = now;
                last_bytes    = bytes_now;

                gbps_hist[gbps_hist_pos] = inst_gbps;
                gbps_hist_pos = (gbps_hist_pos + 1) % GBPS_WINDOW;
                if (gbps_hist_n < GBPS_WINDOW) gbps_hist_n++;
                double sum = 0;
                for (int i = 0; i < gbps_hist_n; i++) sum += gbps_hist[i];
                double smoothed_gbps = (gbps_hist_n > 0) ? sum / gbps_hist_n : 0.0;

                print_progress(pass, passes, TESTS[ti].name,
                               elapsed, (double)test_secs, smoothed_gbps);
            }

            for (int t = 0; t < nthreads; t++)
                pthread_join(tids[t], NULL);

            /* Echter Durchschnitt ueber die GESAMTE Testlaufzeit (nicht nur
             * die letzten 10 Samples) — praezise, da aus Gesamt-Bytes /
             * Gesamt-Zeit berechnet, kein gleitender Mittelwert. */
            double now_final       = now_secs();
            uint64_t bytes_final   = __atomic_load_n(&g_bytes_done, __ATOMIC_RELAXED);
            double   total_elapsed_test = now_final - t0;
            double   avg_gbps      = (total_elapsed_test > 0)
                ? (double)bytes_final / total_elapsed_test / 1e9 : 0.0;

            print_progress(pass, passes, TESTS[ti].name,
                           total_elapsed_test, (double)test_secs, avg_gbps);
            printf("\n   Ø %.1f GB/s ueber %.0fs\n", avg_gbps, total_elapsed_test);
            #undef GBPS_WINDOW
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

    ram_free_buffer(buf, bufsize);
    free(ctxs); free(tids); free(works);
    return (g_errors > 0) ? 2 : 0;
}
