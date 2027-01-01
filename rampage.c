/*
 * RAMpage - Aggressive userspace RAM stability tester for Linux & Windows
 *
 * Copyright 2026 Jaffech
 * SPDX-License-Identifier: Apache-2.0
 * Full license text: LICENSE. Copyright/attribution notice: NOTICE.
 *
 * 30 tests (index 0-29, see TESTS[]) covering DRAM timings, refresh and
 * retention, DQ signal integrity, load transients and the Infinity Fabric.
 * Without arguments main() enters run_interactive_menu(), any command line
 * option starts a single run without the menu (see run_cli()).
 *
 * Build: make (Linux dev build) / make dist (both distributable binaries)
 *        gcc -O2 -march=native -Wall -Wextra -std=c11 -o rampage rampage.c \
 *            -lpthread -lm
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <math.h>
#include <limits.h>
#include <immintrin.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  #include <conio.h>
  #include <io.h>
#else
  #include <sched.h>
  #include <termios.h>
  #include <sys/mman.h>
  #include <sys/sysinfo.h>
  #include <sys/stat.h>
  #include <dirent.h>
  #include <fcntl.h>
  #include <spawn.h>
  #include <sys/wait.h>
  #include <linux/input.h>
#endif

/* -------------------------------------------------------------------------
 * Program version
 *
 * Shown in the header of the interactive menu and in the start banner (the
 * separate help text / [8] Help was dropped in v0.6.2, see the comment on
 * the print_help() removal). Version numbers are assigned manually by the
 * user (see changelog) -- adjust this single spot on a version bump, the
 * rest of the program pulls it from here.
 * ---------------------------------------------------------------------- */
#define RAMPAGE_VERSION "0.12.4"

/* Platform tag for the log/CSV header: a pooled error statistics set has to
 * be able to tell a native Windows run from a Linux one (and from a Wine
 * run, which reports as windows here). */
#ifdef _WIN32
#define RAMPAGE_PLATFORM "windows"
#else
#define RAMPAGE_PLATFORM "linux"
#endif

/* -------------------------------------------------------------------------
 * Platform abstraction layer (Linux <-> Windows)
 *
 * RAMpage was originally Linux-only (mmap, get_nprocs, sched_setaffinity,
 * cpu_set_t). For Windows support (MinGW-w64, winpthreads provides the
 * pthread API itself) only the four genuinely OS-specific operations are
 * wrapped here: large anonymous memory block, logical CPU count, thread CPU
 * affinity, and (Windows only) enabling ANSI escape codes in the terminal.
 * The rest of the program (tests, CLI, logging) stays unchanged and
 * platform-neutral.
 * ---------------------------------------------------------------------- */

/* v5.14: CPU topology (which logical processors share a physical core).
 * Needed to place producer/consumer in ProdCons on guaranteed DIFFERENT
 * physical cores -- see the detailed rationale at ram_build_cpu_order().
 * The numbering of logical processors must NOT be guessed: the BIOS is free
 * to assign it in any order (NUMA first, core first, SMT first), and the two
 * operating systems do it differently in practice. It is therefore queried
 * at runtime. */
#define RAM_MAX_CPUS 256
#define RAM_MAX_SMT    8

typedef struct {
    int lp[RAM_MAX_CPUS][RAM_MAX_SMT]; /* logical processors per core        */
    int n[RAM_MAX_CPUS];               /* count of those per core            */
    int ncores;                        /* number of physical cores found     */
} RamCoreMap;

/* v0.8.1: L3 domains (= CCX/CCD on AMD). Needed by CCDCross to place
 * producer and consumer on guaranteed DIFFERENT CCDs, so that every
 * coherency transfer MUST travel across IOD and fabric.
 *
 * Distinction from RamCoreMap: the core topology only says which logical
 * processors share a physical core (SMT). It says nothing about which cores
 * share an L3 -- and on AMD that is exactly the CCD boundary. A 9800X3D
 * (1 CCD) has a single domain, a 9950X3D2 or 7900X has two. CCDCross is
 * structurally impossible on single-domain CPUs and reports SKIP there.
 *
 * As with RamCoreMap the mapping is queried from the OS at runtime and NOT
 * guessed from the CPU numbers -- same rationale as at
 * ram_build_cpu_order(): the BIOS is free to number in any order. */
#define RAM_MAX_L3 16

typedef struct {
    int lp[RAM_MAX_L3][RAM_MAX_CPUS];  /* logical processors per L3 domain   */
    int n[RAM_MAX_L3];                 /* count of those per domain          */
    int ndomains;                      /* number of L3 domains found         */
} RamL3Map;

/* Pure topology logic, kept apart from the OS queries so that it can be
 * checked against made-up machines (test/test_rampage.c). The detection
 * itself (sysfs / GetLogicalProcessorInformationEx) only fills the maps. */

/* Sorts the cores by their smallest logical processor: the order in which
 * the OS reports the cores is explicitly not guaranteed and may change
 * between calls. Without sorting, the thread distribution would not be
 * reproducible. */
static void topo_sort_cores(RamCoreMap *m)
{
    for (int i = 1; i < m->ncores; i++) {
        for (int j = i; j > 0 && m->lp[j-1][0] > m->lp[j][0]; j--) {
            int tmp_lp[RAM_MAX_SMT];
            memcpy(tmp_lp,     m->lp[j-1], sizeof(tmp_lp));
            memcpy(m->lp[j-1], m->lp[j],   sizeof(tmp_lp));
            memcpy(m->lp[j],   tmp_lp,     sizeof(tmp_lp));
            int tmp_n = m->n[j-1];
            m->n[j-1] = m->n[j];
            m->n[j]   = tmp_n;
        }
    }
}

/* Same for the L3 domains, so the CCDCross roles are reproducible. */
static void topo_sort_l3(RamL3Map *m)
{
    for (int i = 1; i < m->ndomains; i++) {
        for (int j = i; j > 0 && m->lp[j-1][0] > m->lp[j][0]; j--) {
            int tmp_lp[RAM_MAX_CPUS];
            memcpy(tmp_lp,     m->lp[j-1], sizeof(tmp_lp));
            memcpy(m->lp[j-1], m->lp[j],   sizeof(tmp_lp));
            memcpy(m->lp[j],   tmp_lp,     sizeof(tmp_lp));
            int tmp_n = m->n[j-1];
            m->n[j-1] = m->n[j];
            m->n[j]   = tmp_n;
        }
    }
}

/* Sorts the cores, then round-robin across them: first the 0th logical
 * processor of every core, then the 1st, and so on. Returns the count. */
static int topo_cpu_order(RamCoreMap *m, int *order, int max)
{
    int count = 0;

    topo_sort_cores(m);
    for (int k = 0; k < RAM_MAX_SMT && count < max; k++) {
        for (int c = 0; c < m->ncores && count < max; c++) {
            if (k < m->n[c])
                order[count++] = m->lp[c][k];
        }
    }
    return count;
}

/* v0.10.4: event melodies for the mainboard buzzer ([9] Sound), shared by the
 * Windows and the Linux player below. {Hz, ms}, Hz 0 = pause. Test failed:
 * two short high beeps. Run failed: high-high-LOW-high-high (played three
 * times). Run clean: rising C-E-G-C arpeggio. */
typedef struct { unsigned hz, ms; } RamNote;

static const RamNote MELODY_TEST_FAIL[] = {
    {1200, 130}, {0, 60}, {1200, 130},
};
static const RamNote MELODY_RUN_FAIL[] = {
    {1200, 130}, {0, 60}, {1200, 130}, {0, 80}, {400, 250}, {0, 80},
    {1200, 130}, {0, 60}, {1200, 130},
};
static const RamNote MELODY_RUN_OK[] = {
    {523, 180}, {0, 40}, {659, 180}, {0, 40}, {784, 180}, {0, 40},
    {1047, 350},
};
#define RAM_NOTES(m) (sizeof(m) / sizeof((m)[0]))

#ifdef _WIN32

static void *ram_alloc_buffer(size_t size)
{
    /* MEM_COMMIT|MEM_RESERVE reserves and commits directly; large buffers
     * (several GiB) are the equivalent of mmap(MAP_ANONYMOUS). Large pages
     * would require SeLockMemoryPrivilege (usually absent without admin
     * setup) -- hence deliberately normal pages here, which work without
     * special rights. Consequence (D-07, see the comment at DRAM_ROW):
     * without huge pages virtual adjacency is not physical adjacency --
     * affects the row/bank assumption of Hammer/QueueOverflow/FullRowConflict/
     * RowHopping. */
    void *p = VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE,
                            PAGE_READWRITE);
    return p; /* NULL on failure, analogous to the mmap MAP_FAILED handling in the caller */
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

static size_t ram_get_total_bytes(void)
{
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return 0;
    return (size_t)ms.ullTotalPhys;
}

/* The CPU model name is not directly available via API -> registry value
 * that Windows itself fills from CPUID at boot (no own CPUID parsing
 * needed, identical string to the one in Task Manager). */
static void ram_get_cpu_model(char *out, size_t outlen)
{
    HKEY hkey;
    const char *path =
        "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
    if (out == NULL || outlen == 0) return;
    out[0] = '\0';
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &hkey)
        != ERROR_SUCCESS) {
        snprintf(out, outlen, "Unknown CPU");
        return;
    }
    DWORD len = (DWORD)outlen;
    if (RegQueryValueExA(hkey, "ProcessorNameString", NULL, NULL,
                          (LPBYTE)out, &len) != ERROR_SUCCESS) {
        snprintf(out, outlen, "Unknown CPU");
    }
    RegCloseKey(hkey);
}

static int ram_get_ncpus(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int n = (int)si.dwNumberOfProcessors;
    return n > 0 ? n : 1;
}

/* v0.8.14: index -> logical CPU number. On Windows the two are identical;
 * the function exists so that the common code can address CPUs by index
 * without knowing whether the platform has gaps in its numbering (on Linux
 * it does as soon as taskset or a cgroup restricts the process, see the
 * counterpart there). */
static int ram_cpu_id_at(int index)
{
    int n = ram_get_ncpus();
    if (n <= 0) n = 1;
    if (index < 0) index = 0;
    return index % n;
}

/* v5.6: L3 cache size for the system info header in the error log. No
 * direct CPUID call needed - GetLogicalProcessorInformation() (available
 * since Windows XP SP3/Vista, no extra lib needed) returns an array of
 * SYSTEM_LOGICAL_PROCESSOR_INFORMATION entries, among them one
 * CACHE_DESCRIPTOR per cache level/core group. The first call with a NULL
 * buffer returns the required size (the usual Windows two-step pattern),
 * since the number of entries depends on the CPU topology. */
static size_t ram_get_l3_cache_bytes(void)
{
    DWORD len = 0;
    GetLogicalProcessorInformation(NULL, &len);
    if (len == 0) return 0;

    SYSTEM_LOGICAL_PROCESSOR_INFORMATION *buf =
        (SYSTEM_LOGICAL_PROCESSOR_INFORMATION *)malloc(len);
    if (!buf) return 0;

    size_t result = 0;
    if (GetLogicalProcessorInformation(buf, &len)) {
        DWORD count = len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION);
        for (DWORD i = 0; i < count; i++) {
            if (buf[i].Relationship == RelationCache &&
                buf[i].Cache.Level == 3) {
                result = buf[i].Cache.Size;
                break;
            }
        }
    }
    free(buf);
    return result;
}

/* v5.14: queries via GetLogicalProcessorInformationEx(RelationProcessorCore)
 * which logical processors belong to which physical core. The API returns
 * one PROCESSOR_RELATIONSHIP per active core; its GroupMask carries the bit
 * mask of that core's logical processors (GroupCount is always 1 for
 * RelationProcessorCore per the docs).
 * Only group 0 is considered: SetThreadAffinityMask() only takes effect
 * within the thread's processor group anyway, and >64 logical CPUs
 * (= several groups) are not relevant for the target hardware. If nothing
 * is found there, ram_build_cpu_order() falls back to the identity
 * order. */
static int ram_detect_cores(RamCoreMap *m)
{
    DWORD len = 0;
    m->ncores = 0;

    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    if (len == 0) return 0;

    BYTE *buf = (BYTE *)malloc(len);
    if (!buf) return 0;

    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
            (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)buf, &len)) {
        free(buf);
        return 0;
    }

    DWORD off = 0;
    while (off < len && m->ncores < RAM_MAX_CPUS) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e =
            (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(buf + off);
        if (e->Size == 0) break; /* guard against an endless loop */

        if (e->Relationship == RelationProcessorCore
            && e->Processor.GroupCount >= 1
            && e->Processor.GroupMask[0].Group == 0) {
            KAFFINITY mask = e->Processor.GroupMask[0].Mask;
            int cnt = 0;
            for (int b = 0; b < (int)(sizeof(KAFFINITY) * 8)
                            && cnt < RAM_MAX_SMT; b++) {
                if (mask & ((KAFFINITY)1 << b))
                    m->lp[m->ncores][cnt++] = b;
            }
            if (cnt > 0) {
                m->n[m->ncores] = cnt;
                m->ncores++;
            }
        }
        off += e->Size;
    }

    free(buf);
    return m->ncores > 0;
}

/* v0.8.1: Windows counterpart to the L3 domain detection. Same API as in
 * ram_detect_cores(), only with RelationCache instead of
 * RelationProcessorCore.
 *
 * The filter is on level 3; the type is deliberately NOT additionally
 * restricted to CacheUnified: there are platforms that report the L3 as
 * CacheData, and a level-3 cache on the target hardware is never a separate
 * instruction/data cache anyway.
 *
 * Access via e->Cache.GroupMask (the first member of the union) instead of
 * the newer GroupCount/GroupMasks[] layout -- only that compiles against
 * older mingw-w64 headers, and since we evaluate only group 0 just like
 * ram_detect_cores(), it is equivalent.
 *
 * Like ram_detect_cores(): if the query fails, 0 is reported and the caller
 * treats the topology as unknown (CCDCross then skips itself instead of
 * working on guessed numbers). */
static int ram_detect_l3_domains(RamL3Map *m)
{
    DWORD len = 0;
    m->ndomains = 0;

    GetLogicalProcessorInformationEx(RelationCache, NULL, &len);
    if (len == 0) return 0;

    BYTE *buf = (BYTE *)malloc(len);
    if (!buf) return 0;

    if (!GetLogicalProcessorInformationEx(RelationCache,
            (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)buf, &len)) {
        free(buf);
        return 0;
    }

    DWORD off = 0;
    while (off < len && m->ndomains < RAM_MAX_L3) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e =
            (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(buf + off);
        if (e->Size == 0) break; /* guard against an endless loop */

        if (e->Relationship == RelationCache
            && e->Cache.Level == 3
            && e->Cache.GroupMask.Group == 0) {
            KAFFINITY mask = e->Cache.GroupMask.Mask;
            int cnt = 0;
            for (int b = 0; b < (int)(sizeof(KAFFINITY) * 8)
                            && cnt < RAM_MAX_CPUS; b++) {
                if (mask & ((KAFFINITY)1 << b))
                    m->lp[m->ndomains][cnt++] = b;
            }
            if (cnt > 0) {
                m->n[m->ndomains] = cnt;
                m->ndomains++;
            }
        }
        off += e->Size;
    }

    free(buf);
    return m->ndomains > 0;
}

static void ram_set_thread_affinity(int cpu_id)
{
    DWORD_PTR mask = (DWORD_PTR)1 << (cpu_id % (sizeof(DWORD_PTR) * 8));
    SetThreadAffinityMask(GetCurrentThread(), mask);
}

/* v5.14: resets the affinity mask of the calling thread to ALL CPUs allowed
 * for the process. Needed for subthreads created from an already pinned
 * framework thread -- see the detailed rationale at
 * queueoverflow_aggressor(). */
static void ram_clear_thread_affinity(void)
{
    DWORD_PTR procmask = 0, sysmask = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &procmask, &sysmask)
        && procmask != 0)
        SetThreadAffinityMask(GetCurrentThread(), procmask);
}

static void *ram_aligned_alloc(size_t alignment, size_t size)
{
    return _aligned_malloc(size, alignment);
}

/* Windows consoles only support ANSI escape codes after an explicit opt-in
 * (Windows 10+). Without it the color codes show up as raw text.
 * On top of that: the output code page is NOT UTF-8 by default (usually
 * 850/1252) -> the UTF-8 encoded box drawing characters (box borders etc.)
 * in the program are then misinterpreted as mojibake. CP_UTF8 fixes it. */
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
    localtime_s(out, t); /* Windows CRT argument order: destination first, then time */
}

/* Pushes a log file through the OS cache onto the disk, see log_sync(). */
static void ram_file_sync(FILE *f)
{
    HANDLE h = (HANDLE)_get_osfhandle(_fileno(f));

    if (h != INVALID_HANDLE_VALUE) FlushFileBuffers(h);
}

/* v5.8: creates a directory relative to the current working directory
 * (Errorlogs folder, see main()). "Already exists" (ERROR_ALREADY_EXISTS)
 * is explicitly NOT an error case -- every program start after the very
 * first one hits exactly that, the directory is meant to persist across
 * several runs. */
static int ram_ensure_dir(const char *path)
{
    if (CreateDirectoryA(path, NULL)) return 1;
    return (GetLastError() == ERROR_ALREADY_EXISTS);
}

/* v0.9.7: error sound ([9] in the menu). The mainboard buzzer is only
 * reachable through PIT channel 2 and port 0x61 -- port I/O needs ring 0,
 * and Beep()/MessageBeep() have both gone through the audio stack for years.
 * inpoutx64.dll (which installs its own kernel driver) is therefore loaded
 * optionally at runtime and only from the directory of the .exe, never via
 * the DLL search path (no planting through the working directory). It is
 * not shipped. Without it, or when its driver does not open (no admin on the
 * first use, vulnerable-driver blocklist with Memory Integrity on),
 * MessageBeep() plays the system error sound over the speakers. */
typedef void  (__stdcall *inpout_out32_fn)(short, short);
typedef short (__stdcall *inpout_inp32_fn)(short);
typedef BOOL  (__stdcall *inpout_open_fn)(void);

static inpout_out32_fn g_inp_out32 = NULL;
static inpout_inp32_fn g_inp_inp32 = NULL;
static int             g_sound_pcspk = -1;  /* -1 = not probed yet */
static const char     *g_sound_desc  = "";

static void ram_sound_probe(void)
{
    if (g_sound_pcspk >= 0) return;
    g_sound_pcspk = 0;
    g_sound_desc  = "system sound, no inpoutx64.dll next to the .exe";

    char  path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    char *slash = strrchr(path, '\\');
    if (!slash || (size_t)(slash + 1 - path) + sizeof("inpoutx64.dll") > MAX_PATH)
        return;
    strcpy(slash + 1, "inpoutx64.dll");

    HMODULE h = LoadLibraryA(path);
    if (!h) return;
    /* via void(*)(void): FARPROC -> typed pointer, without -Wcast-function-type */
    inpout_out32_fn o  = (inpout_out32_fn)(void (*)(void))GetProcAddress(h, "Out32");
    inpout_inp32_fn i  = (inpout_inp32_fn)(void (*)(void))GetProcAddress(h, "Inp32");
    inpout_open_fn  op = (inpout_open_fn)(void (*)(void))GetProcAddress(h, "IsInpOutDriverOpen");
    if (!o || !i || !op || !op()) {
        FreeLibrary(h);
        g_sound_desc = "system sound, inpoutx64 driver not loaded";
        return;
    }
    g_inp_out32   = o;
    g_inp_inp32   = i;
    g_sound_pcspk = 1;
    g_sound_desc  = "PC speaker";
}

static void ram_pcspk_tone(unsigned hz, unsigned ms)
{
    unsigned div = 1193182u / hz;          /* PIT input clock */
    g_inp_out32(0x43, 0xB6);               /* channel 2, lo/hi, square wave */
    g_inp_out32(0x42, (short)(div & 0xFF));
    g_inp_out32(0x42, (short)(div >> 8));
    short p = g_inp_inp32(0x61);
    g_inp_out32(0x61, (short)(p | 3));     /* gate + speaker on */
    Sleep(ms);
    g_inp_out32(0x61, (short)(p & 0xFC));
}

static void ram_pcspk_melody(const RamNote *n, size_t cnt)
{
    for (size_t i = 0; i < cnt; i++) {
        if (n[i].hz) ram_pcspk_tone(n[i].hz, n[i].ms);
        else         Sleep(n[i].ms);
    }
}

/* Event sounds. PC speaker: failed test = MELODY_TEST_FAIL; run done with
 * errors = MELODY_RUN_FAIL x 3; run done and clean = MELODY_RUN_OK. Without
 * the speaker the system sounds stand in (error sound x2 / x3, one "complete"
 * sound for a clean run). */
static void ram_sound_sys_error(int count)
{
    for (int k = 0; k < count; k++) {
        MessageBeep(MB_ICONHAND);
        if (k + 1 < count) Sleep(700);  /* async, let it finish first */
    }
}

static void ram_sound_test_fail(void)
{
    ram_sound_probe();
    if (g_sound_pcspk != 1) { ram_sound_sys_error(2); return; }
    ram_pcspk_melody(MELODY_TEST_FAIL, RAM_NOTES(MELODY_TEST_FAIL));
}

static void ram_sound_run_fail(void)
{
    ram_sound_probe();
    if (g_sound_pcspk != 1) { ram_sound_sys_error(3); return; }
    for (int k = 0; k < 3; k++) {
        ram_pcspk_melody(MELODY_RUN_FAIL, RAM_NOTES(MELODY_RUN_FAIL));
        if (k < 2) Sleep(200);
    }
}

static void ram_sound_run_ok(void)
{
    ram_sound_probe();
    if (g_sound_pcspk != 1) { MessageBeep(MB_ICONASTERISK); return; }
    ram_pcspk_melody(MELODY_RUN_OK, RAM_NOTES(MELODY_RUN_OK));
}

/* Toggle feedback: one of each kind, so both are audible right away. */
static void ram_sound_test(void)
{
    ram_sound_probe();
    if (g_sound_pcspk != 1) {
        ram_sound_sys_error(1);
        MessageBeep(MB_ICONASTERISK);
        return;
    }
    ram_pcspk_melody(MELODY_TEST_FAIL, RAM_NOTES(MELODY_TEST_FAIL));
    Sleep(300);
    ram_pcspk_melody(MELODY_RUN_OK, RAM_NOTES(MELODY_RUN_OK));
}

#else /* Linux / POSIX */

/* Advise first, populate second. With THP mode `madvise` (Ubuntu/Debian
 * default) a MADV_HUGEPAGE on memory that MAP_POPULATE has already backed
 * with 4 KiB pages yields no huge pages at all (0 of 512 MiB, also after
 * 5 s; in this order 512 of 512 MiB). The whole buffer then ran on 4 KiB
 * pages, and everything that relies on physical adjacency (bank set search,
 * row-based tests, TLB reach of the random reads) lost its basis. Under THP
 * `always` (CachyOS) both orders give huge pages.
 * MADV_POPULATE_WRITE (Linux 5.14) faults the range in like MAP_POPULATE;
 * older kernels reject it with EINVAL, then one write per 4 KiB page does
 * the same. */
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
static void *ram_alloc_buffer(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    madvise(p, size, MADV_HUGEPAGE);
    if (madvise(p, size, MADV_POPULATE_WRITE) != 0) {
        volatile uint8_t *b = (volatile uint8_t *)p;
        for (size_t off = 0; off < size; off += 4096) b[off] = 0;
    }
    return p;
}

static void ram_free_buffer(void *p, size_t size)
{
    if (p) munmap(p, size);
}

static size_t ram_get_free_bytes(void)
{
    /* sysinfo().freeram counts ONLY strictly unused pages (corresponds to
     * /proc/meminfo "MemFree") -- reclaimable page cache/buffers do NOT
     * count. On a system with a lot of disk cache (normal and intended by
     * Linux) this massively underestimates the actually usable RAM (e.g.
     * 6.5 GB instead of ~20 GB per user report, while `free -h` showed
     * "available" correctly). Fix: read /proc/meminfo "MemAvailable"
     * (kernel estimate including reclaimable cache, present since Linux
     * 3.14, exactly what `free -h`/fastfetch display). Falls back to
     * sysinfo().freeram if /proc/meminfo is unreadable for any reason or
     * the field is missing (very old kernel). */
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            unsigned long kb;
            if (sscanf(line, "MemAvailable: %lu kB", &kb) == 1) {
                fclose(f);
                return (size_t)kb * 1024;
            }
        }
        fclose(f);
    }

    struct sysinfo si;
    if (sysinfo(&si) != 0) return 0;
    return (size_t)si.freeram * (size_t)si.mem_unit;
}

static size_t ram_get_total_bytes(void)
{
    struct sysinfo si;
    if (sysinfo(&si) != 0) return 0;
    return (size_t)si.totalram * (size_t)si.mem_unit;
}

/* No syscall for the CPU model name -> /proc/cpuinfo, first line with
 * "model name" (identical for all cores, one hit is enough). */
static void ram_get_cpu_model(char *out, size_t outlen)
{
    if (out == NULL || outlen == 0) return;
    snprintf(out, outlen, "Unknown CPU");

    FILE *f = fopen("/proc/cpuinfo", "r");
    if (!f) return;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "model name", 10) != 0) continue;
        char *colon = strchr(line, ':');
        if (!colon) break;
        colon++;
        while (*colon == ' ' || *colon == '\t') colon++;
        char *nl = strchr(colon, '\n');
        if (nl) *nl = '\0';
        snprintf(out, outlen, "%s", colon);
        break;
    }
    fclose(f);
}

/* v0.8.14: the number of CPUs this process may actually run on, not the
 * number the machine has. get_nprocs() counts every online CPU and does not
 * see an affinity restriction -- under "taskset -c 0-3" RAMpage started 16
 * threads on 4 CPUs, and the log header then documented 16 threads for a run
 * that had four. Everything derived from this value (thread count, chunk
 * size, the header) follows the restriction now.
 * The mask is queried from the process (getpid()), not from the calling
 * thread: workers get pinned to a single CPU in thread_worker(), and asking
 * from there would return 1. */
static int ram_get_ncpus(void)
{
    cpu_set_t cs;
    CPU_ZERO(&cs);
    if (sched_getaffinity(getpid(), sizeof(cpu_set_t), &cs) == 0) {
        int n = CPU_COUNT(&cs);
        if (n > 0) return n;
    }
    int n = get_nprocs();
    return n > 0 ? n : 1;
}

/* v0.8.14: index -> logical CPU number, counting only the allowed CPUs.
 * Deliberately NOT "index % ncpus": the allowed set is not the range
 * 0..n-1 as soon as the numbering has gaps ("taskset -c 8-11" allows 8..11).
 * A raw modulo would then hand out CPUs 0..3, every pthread_setaffinity_np()
 * on them fails with EINVAL, and since ram_set_thread_affinity() does not
 * evaluate the return value the threads would silently keep the inherited
 * mask -- the topology-aware placement would be gone without a trace. */
static int ram_cpu_id_at(int index)
{
    cpu_set_t cs;
    int n = ram_get_ncpus();
    if (n <= 0) n = 1;
    if (index < 0) index = 0;
    index %= n;

    CPU_ZERO(&cs);
    if (sched_getaffinity(getpid(), sizeof(cpu_set_t), &cs) == 0
        && CPU_COUNT(&cs) > 0) {
        int seen = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
            if (!CPU_ISSET(cpu, &cs)) continue;
            if (seen == index) return cpu;
            seen++;
        }
    }
    return index;   /* mask unreadable -> identity, as before v0.8.14 */
}

/* v5.6: L3 cache size for the system info header in the error log. No
 * syscall available for it -> sysfs: /sys/devices/system/cpu/cpu0/cache/
 * holds one indexN folder per cache level of this CPU (order not
 * guaranteed, e.g. index0=L1d, index1=L1i, index2=L2, index3=L3 is only the
 * usual layout, not a fixed mapping) - hence iterate over all indices and
 * look for the one with level=3 instead of assuming a fixed index. The size
 * file there has a format like "32768K" or "1M" (unit as last character). */
static size_t ram_get_l3_cache_bytes(void)
{
    for (int idx = 0; idx < 10; idx++) {
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/level", idx);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int level = 0;
        int ok = (fscanf(f, "%d", &level) == 1);
        fclose(f);
        if (!ok || level != 3) continue;

        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/size", idx);
        f = fopen(path, "r");
        if (!f) continue;
        char buf[32] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        if (n == 0) continue;

        char *end = NULL;
        double val = strtod(buf, &end);
        if (!end || end == buf || val <= 0) continue;
        size_t mult = 1;
        if (*end == 'K' || *end == 'k') mult = 1024UL;
        else if (*end == 'M' || *end == 'm') mult = 1024UL * 1024;
        else if (*end == 'G' || *end == 'g') mult = 1024UL * 1024 * 1024;
        return (size_t)(val * (double)mult);
    }
    return 0;
}

/* v5.14: Linux counterpart to the Windows topology detection. The source is
 * sysfs: /sys/devices/system/cpu/cpuN/topology/core_id together with
 * physical_package_id identifies the physical core uniquely (core_id alone
 * is not enough, it is only unique within a package and repeats on
 * multi-socket systems). Logical processors with the same (package, core)
 * are SMT siblings.
 * If reading fails (e.g. a container without complete sysfs),
 * ram_build_cpu_order() falls back to the identity order. */
static int ram_read_topology_id(int cpu, const char *what)
{
    char path[128];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/%s", cpu, what);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int val = -1;
    if (fscanf(f, "%d", &val) != 1) val = -1;
    fclose(f);
    return val;
}

/* Groups logical processors into physical cores: same (package, core) =
 * SMT siblings. cpu[i] / core[i] / pkg[i] describe processor i. */
static int topo_group_cores(const int *cpu, const int *core, const int *pkg,
                            int n, RamCoreMap *m)
{
    int key_pkg[RAM_MAX_CPUS], key_core[RAM_MAX_CPUS];

    m->ncores = 0;
    for (int i = 0; i < n; i++) {
        int found = -1;
        for (int c = 0; c < m->ncores; c++) {
            if (key_core[c] == core[i] && key_pkg[c] == pkg[i]) {
                found = c;
                break;
            }
        }
        if (found < 0) {
            if (m->ncores >= RAM_MAX_CPUS) break;
            found           = m->ncores++;
            key_core[found] = core[i];
            key_pkg[found]  = pkg[i];
            m->n[found]     = 0;
        }
        if (m->n[found] < RAM_MAX_SMT)
            m->lp[found][m->n[found]++] = cpu[i];
    }
    return m->ncores > 0;
}

static int ram_detect_cores(RamCoreMap *m)
{
    int ncpus = ram_get_ncpus();
    int cpu[RAM_MAX_CPUS], core[RAM_MAX_CPUS], pkg[RAM_MAX_CPUS];

    m->ncores = 0;
    if (ncpus <= 0) return 0;
    if (ncpus > RAM_MAX_CPUS) ncpus = RAM_MAX_CPUS;

    for (int i = 0; i < ncpus; i++) {
        /* v0.8.14: over the ALLOWED CPUs, not over 0..ncpus-1 -- under an
         * affinity restriction those are different sets. */
        cpu[i]  = ram_cpu_id_at(i);
        core[i] = ram_read_topology_id(cpu[i], "core_id");
        pkg[i]  = ram_read_topology_id(cpu[i], "physical_package_id");
        if (core[i] < 0) return 0;   /* sysfs unreadable -> fallback */
        if (pkg[i]  < 0) pkg[i] = 0;
    }
    return topo_group_cores(cpu, core, pkg, ncpus, m);
}

/* v0.8.1: Linux counterpart to the L3 domain detection (see RamL3Map).
 *
 * The source is /sys/devices/system/cpu/cpuN/cache/indexM/, where M is not
 * fixed -- the index number of the L3 differs between CPUs (with/without an
 * L1i entry, with/without L2 sharing). We therefore iterate over the index*
 * folders and take the one with level==3.
 *
 * The domain key is the SMALLEST CPU number from shared_cpu_list.
 * Deliberately not the file 'id' in the same folder: that only exists from
 * kernel 4.20 on and is missing in some containers, while shared_cpu_list
 * has always been there. The format is a range list ("0-7" or "0-7,16-23");
 * the leading number is always the minimum and thus identifies the domain
 * uniquely without having to parse the whole list.
 *
 * Unreadable (container without complete sysfs) -> 0, the caller then
 * treats the topology as unknown. */
/* Leading number of a cpulist ("0-7", "0-7,16-23", "12"), -1 if there is
 * none. The first number is the smallest CPU of the domain. */
static int topo_first_cpu(const char *list)
{
    char *end;
    long  v;

    if (!list) return -1;
    while (*list == ' ' || *list == '\t') list++;
    if (*list < '0' || *list > '9') return -1;
    v = strtol(list, &end, 10);
    return (v > INT_MAX) ? -1 : (int)v;
}

static int ram_read_l3_key(int cpu)
{
    for (int idx = 0; idx < 10; idx++) {
        char path[160];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu, idx);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int level = -1;
        if (fscanf(f, "%d", &level) != 1) level = -1;
        fclose(f);
        if (level != 3) continue;

        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list",
                 cpu, idx);
        f = fopen(path, "r");
        if (!f) return -1;
        char list[64] = "";
        if (!fgets(list, sizeof(list), f)) list[0] = '\0';
        fclose(f);
        return topo_first_cpu(list);
    }
    return -1;
}

/* Groups logical processors into L3 domains: same key = same domain.
 * cpu[i] / key[i] describe processor i. */
static int topo_group_l3(const int *cpu, const int *key, int n, RamL3Map *m)
{
    int dom_key[RAM_MAX_L3];

    m->ndomains = 0;
    for (int i = 0; i < n; i++) {
        int found = -1;
        for (int d = 0; d < m->ndomains; d++) {
            if (dom_key[d] == key[i]) { found = d; break; }
        }
        if (found < 0) {
            if (m->ndomains >= RAM_MAX_L3) break;
            found          = m->ndomains++;
            dom_key[found] = key[i];
            m->n[found]    = 0;
        }
        if (m->n[found] < RAM_MAX_CPUS)
            m->lp[found][m->n[found]++] = cpu[i];
    }
    return m->ndomains > 0;
}

static int ram_detect_l3_domains(RamL3Map *m)
{
    int ncpus = ram_get_ncpus();
    int cpu[RAM_MAX_CPUS], key[RAM_MAX_CPUS];

    m->ndomains = 0;
    if (ncpus <= 0) return 0;
    if (ncpus > RAM_MAX_CPUS) ncpus = RAM_MAX_CPUS;

    for (int i = 0; i < ncpus; i++) {
        cpu[i] = ram_cpu_id_at(i);   /* see ram_detect_cores() */
        key[i] = ram_read_l3_key(cpu[i]);
        if (key[i] < 0) return 0;   /* sysfs unreadable -> topology unknown */
    }
    return topo_group_l3(cpu, key, ncpus, m);
}

static void ram_set_thread_affinity(int cpu_id)
{
    cpu_set_t cs;
    CPU_ZERO(&cs);
    CPU_SET(cpu_id, &cs);
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cs);
}

/* v5.14: resets the affinity mask of the calling thread to ALL allowed
 * CPUs. Needed for subthreads created from an already pinned framework
 * thread -- on Linux a thread created via pthread_create() inherits the
 * mask of the creating thread, so such a subthread would otherwise
 * inevitably end up on exactly the one CPU of its parent (see the rationale
 * at queueoverflow_aggressor()).
 * The mask is fetched from the main thread via sched_getaffinity(getpid())
 * instead of being assembled as bits 0..ncpus-1: the main thread is never
 * pinned (only the workers in thread_worker()), so it still carries the
 * original mask. A self-built 0..n-1 range would be wrong as soon as the
 * CPU numbering has gaps (offline CPUs, cgroup or taskset restriction) --
 * it could contain a disallowed CPU, which makes the call fail entirely
 * with EINVAL and would leave the inherited single-CPU mask silently in
 * place. */
static void ram_clear_thread_affinity(void)
{
    cpu_set_t cs;
    CPU_ZERO(&cs);
    if (sched_getaffinity(getpid(), sizeof(cpu_set_t), &cs) == 0
        && CPU_COUNT(&cs) > 0) {
        pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cs);
        return;
    }
    /* fallback if sched_getaffinity() fails: bits 0..ncpus-1 */
    int n = ram_get_ncpus();
    if (n <= 0) n = 1;
    if (n > CPU_SETSIZE) n = CPU_SETSIZE;
    CPU_ZERO(&cs);
    for (int i = 0; i < n; i++)
        CPU_SET(i, &cs);
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cs);
}

static void *ram_aligned_alloc(size_t alignment, size_t size)
{
    return aligned_alloc(alignment, size);
}

static void ram_enable_ansi_console(void)
{
    /* Linux terminals understand ANSI natively anyway, nothing to do. */
}

static void ram_localtime(const time_t *t, struct tm *out)
{
    localtime_r(t, out);
}

/* Pushes a log file through the page cache onto the disk, see log_sync(). */
static void ram_file_sync(FILE *f)
{
    fsync(fileno(f));
}

/* v5.8: see the Windows variant above - EEXIST is the normal case from the
 * second program start on, not an error. 0755 (rwxr-xr-x) is enough, the
 * directory need not be more restrictive than the log files themselves. */
static int ram_ensure_dir(const char *path)
{
    if (mkdir(path, 0755) == 0) return 1;
    return (errno == EEXIST);
}

/* v0.9.7: see the Windows variant above. Here the buzzer is reachable
 * without a driver of our own via the pcspkr input device (EV_SND/SND_TONE),
 * which needs write access (root or the "input" group). Otherwise the
 * terminal bell plus, if installed, the freedesktop error sound through
 * pw-play/paplay. posix_spawnp() and not fork(): glibc spawns with
 * CLONE_VM|CLONE_VFORK, a fork() would have to duplicate the page tables of
 * the test buffer. */
#define PCSPKR_DEV   "/dev/input/by-path/platform-pcspkr-event-spkr"
#define ERROR_SOUND  "/usr/share/sounds/freedesktop/stereo/dialog-error.oga"
#define OK_SOUND     "/usr/share/sounds/freedesktop/stereo/complete.oga"

static int         g_sound_pcspk = -1;  /* -1 = not probed yet */
static int         g_spkr_fd     = -1;
static const char *g_sound_desc  = "";

static void ram_sound_probe(void)
{
    if (g_sound_pcspk >= 0) return;
    g_spkr_fd = open(PCSPKR_DEV, O_WRONLY | O_CLOEXEC);
    if (g_spkr_fd >= 0) {
        g_sound_pcspk = 1;
        g_sound_desc  = "PC speaker";
    } else {
        g_sound_pcspk = 0;
        g_sound_desc  = (errno == EACCES)
            ? "system sound, no write access to pcspkr"
            : "system sound, no pcspkr device";
    }
}

static void ram_pcspk_tone(unsigned hz, unsigned ms)
{
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type  = EV_SND;
    ev.code  = SND_TONE;
    ev.value = (int)hz;
    if (write(g_spkr_fd, &ev, sizeof(ev)) < 0) return;
    usleep(ms * 1000);
    ev.value = 0;
    if (write(g_spkr_fd, &ev, sizeof(ev)) < 0) return;
}

static void ram_play_system_sound(const char *file)
{
    fputs("\a", stdout);
    fflush(stdout);
    if (access(file, R_OK) != 0) return;

    while (waitpid(-1, NULL, WNOHANG) > 0) {}   /* reap earlier players */

    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) return;
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    static const char *players[] = { "pw-play", "paplay" };
    for (size_t i = 0; i < sizeof(players) / sizeof(players[0]); i++) {
        char *argv[] = { (char *)players[i], (char *)file, NULL };
        pid_t pid;
        if (posix_spawnp(&pid, players[i], &fa, NULL, argv, environ) == 0) break;
    }
    posix_spawn_file_actions_destroy(&fa);
}

static void ram_pcspk_melody(const RamNote *n, size_t cnt)
{
    for (size_t i = 0; i < cnt; i++) {
        if (n[i].hz) ram_pcspk_tone(n[i].hz, n[i].ms);
        else         usleep(n[i].ms * 1000);
    }
}

/* Event sounds. PC speaker: failed test = MELODY_TEST_FAIL; run done with
 * errors = MELODY_RUN_FAIL x 3; run done and clean = MELODY_RUN_OK. Without
 * the speaker the system sounds stand in (error sound x2 / x3, one "complete"
 * sound for a clean run). */
static void ram_sound_sys_error(int count)
{
    for (int k = 0; k < count; k++) {
        ram_play_system_sound(ERROR_SOUND);
        if (k + 1 < count) usleep(700000);
    }
}

static void ram_sound_test_fail(void)
{
    ram_sound_probe();
    if (g_sound_pcspk != 1) { ram_sound_sys_error(2); return; }
    ram_pcspk_melody(MELODY_TEST_FAIL, RAM_NOTES(MELODY_TEST_FAIL));
}

static void ram_sound_run_fail(void)
{
    ram_sound_probe();
    if (g_sound_pcspk != 1) { ram_sound_sys_error(3); return; }
    for (int k = 0; k < 3; k++) {
        ram_pcspk_melody(MELODY_RUN_FAIL, RAM_NOTES(MELODY_RUN_FAIL));
        if (k < 2) usleep(200000);
    }
}

static void ram_sound_run_ok(void)
{
    ram_sound_probe();
    if (g_sound_pcspk != 1) { ram_play_system_sound(OK_SOUND); return; }
    ram_pcspk_melody(MELODY_RUN_OK, RAM_NOTES(MELODY_RUN_OK));
}

/* Toggle feedback: one of each kind, so both are audible right away. */
static void ram_sound_test(void)
{
    ram_sound_probe();
    if (g_sound_pcspk != 1) {
        ram_sound_sys_error(1);
        usleep(700000);
        ram_play_system_sound(OK_SOUND);
        return;
    }
    ram_pcspk_melody(MELODY_TEST_FAIL, RAM_NOTES(MELODY_TEST_FAIL));
    usleep(300000);
    ram_pcspk_melody(MELODY_RUN_OK, RAM_NOTES(MELODY_RUN_OK));
}

#endif

/* -------------------------------------------------------------------------
 * v5.14: topology-aware CPU order
 *
 * Returns an order of logical processors in which consecutive entries are
 * guaranteed to sit on DIFFERENT physical cores: first one logical
 * processor per core, then the respective second one, and so on.
 *
 * Background: ProdCons has to place producer and consumer on different
 * physical cores so that the coherency traffic actually travels across the
 * fabric instead of being resolved in the shared L1/L2 of an SMT pair.
 * Which CPU numbers are SMT siblings must NOT be guessed for that:
 *   - On AMD, Linux usually numbers all first threads first (CPU 0..7 =
 *     cores 0..7), then all siblings (CPU 8..15).
 *   - Windows often assigns the numbers per core (LP 0,1 = core 0,
 *     LP 2,3 = core 1, ...).
 * A fixed rule such as "every second index" would therefore be right on
 * exactly one of the two platforms and maximally wrong on the other -- it
 * would put producer and consumer on exactly the same SMT pair. On top of
 * that the BIOS is fundamentally free to number in any order; there is no
 * guarantee for either variant. The mapping is therefore queried from the
 * OS at runtime (ram_detect_cores()).
 *
 * Fallback when the topology cannot be determined: identity order
 * (0,1,2,...). That is no worse than the state before v5.14 and in
 * particular never leads to misbehavior beyond thread placement.
 * ---------------------------------------------------------------------- */
static int ram_build_cpu_order(int *order, int max)
{
    int count = 0;

    if (!order || max <= 0) return 0;

    RamCoreMap *m = (RamCoreMap *)malloc(sizeof(RamCoreMap));
    if (m && ram_detect_cores(m) && m->ncores > 0)
        count = topo_cpu_order(m, order, max);   /* sorted, round-robin */
    free(m);

    if (count == 0) {                      /* fallback: identity */
        int ncpus = ram_get_ncpus();
        if (ncpus <= 0) ncpus = 1;
        for (int i = 0; i < ncpus && i < max; i++)
            order[count++] = ram_cpu_id_at(i);
    }
    return count;
}

/* -------------------------------------------------------------------------
 * v0.8.1: sorted L3 domain map for CCDCross
 *
 * Thin wrapper around ram_detect_l3_domains(): detects the domains and then
 * sorts them by their smallest logical processor. The sorting is needed for
 * the same reason as in ram_build_cpu_order(): the order in which the OS
 * reports the caches is not guaranteed and may change between calls --
 * without sorting, the role assignment of CCDCross would not be
 * reproducible between two runs.
 *
 * Returns: number of domains, 0 if the topology could not be determined.
 * ---------------------------------------------------------------------- */
static int ram_build_l3_map(RamL3Map *m)
{
    if (!m) return 0;
    if (!ram_detect_l3_domains(m) || m->ndomains <= 0) {
        m->ndomains = 0;
        return 0;
    }

    topo_sort_l3(m);
    return m->ndomains;
}

/* -------------------------------------------------------------------------
 * Configuration / Defaults
 * ---------------------------------------------------------------------- */
#define DEFAULT_MEM_PERCENT     90
#define DEFAULT_THREADS         0
#define DEFAULT_PASSES          3
#define DEFAULT_TEST_SECS       150
#define MAX_ERRORS              1024
#define HAMMER_REPS             500000
#define MODULO_X                20
#define CACHE_LINE              64
#define DRAM_ROW                4096    /* assumed DRAM row size in bytes   */
/* D-07: DRAM_ROW-based row/bank adjacency (Hammer, QueueOverflow, FullRowConflict,
 * RowHopping) assumes that neighboring virtual addresses are also physically
 * neighboring cells. That only holds with huge pages -- requested on Linux
 * via madvise(MADV_HUGEPAGE) (see ram_alloc_buffer()), deliberately NOT set
 * on Windows (see the comment there, SeLockMemoryPrivilege). On Windows
 * every normal 4 KiB page may therefore sit at an arbitrary physical
 * address -- the four tests named above do not reliably hit the same
 * physical row/bank boundaries there as on Linux. See also the README
 * ("Windows" section). */
/* v5.8: all errorlog_*.log files now land in this subfolder instead of
 * lying loose in the working directory (user request: several runs should
 * not clutter the main directory). Created at program start via
 * ram_ensure_dir() if not present yet -- see main(). */
#define ERRORLOG_DIR             "Errorlogs"

/* v5.4: 20 -> 12 characters, saves space in the progress line. 12 was
 * chosen deliberately because it divides cleanly into common test lengths
 * (60/120/180/240/300s, ...) -- with 120s, for example, a new # is added
 * every 10s, with 300s every 25s. */
#define PROGRESS_BAR_WIDTH      12

/* Fixed working windows for the row/bank sensitive tests (v5.0).
 *
 * Background: TM5/anta777 ("Ryzen3D DDR5", "Absolut") also allocates ~85-90%
 * of the available RAM (regardless of 32 or 128 GiB - exactly like we do),
 * but works inside that allocation with a much smaller, stable window
 * ("Testing Window Size (Mb)=1024" in both configs) and additionally varies
 * the block size there (1-512 MB depending on test type). Previously our
 * row/bank tests (Hammer, QueueOverflow, FullRowConflict, RowHopping) swept once
 * completely through ctx->size - with a multi-GB thread buffer that means
 * every single row is only touched once for a fraction of a second before
 * the test moves on and never returns. But it is exactly the repetition
 * rate on the same physical cells that makes retention/coupling/marginal
 * timing errors visible in the first place - TM5 finds such errors in
 * seconds precisely because of that, where our full sweep never hit them
 * with sufficient density.
 *
 * Fix: the window is derived ONCE per test invocation from ctx->seed and
 * stays fixed for the entire test_secs duration - inside it the full number
 * of iterations that fits into the time is run (maximum repetition rate).
 * Coverage of the whole buffer comes from different passes/test invocations
 * (new seed -> new window), not from within a single run - analogous to
 * TM5's fixed 1024 MB window with an equally large total allocation.
 *
 * 64 MiB instead of TM5's 1024 MB: chosen deliberately smaller (not adopted
 * 1:1), since the "Ryzen3D DDR5" config is from 2021 and per the user
 * should be laid out harder/more modern for today's hardware (9800X3D/
 * 9950X3D2, considerably more IMC bandwidth/cache than anta777's target
 * hardware back then) - a smaller window further increases the hit density
 * per row within test_secs, at the cost of slightly less bank/rank spread
 * per individual window (which comes from spreading across passes). */
#define STRESS_WINDOW_BYTES     (64UL * 1024 * 1024)

/* RandomRowMix (WrWrStress until v0.12.0) keeps its 256 MiB window, four
 * regions of 64 MiB. The old rationale -- the test lives on the DISTANCE
 * between the regions (tWRWR_SC/SD/DD) -- does not hold: the channel is
 * address bit 8 (UMC counters, review of tests 10-14, 15.11.2026), every
 * region holds both channels in equal parts, and four stores into four
 * regions look like four random stores into one at the bus. What the larger
 * window changes against STRESS_WINDOW_BYTES is not measured, so it stays.
 * It is windowed at all because it was the only write test running
 * scattered (Feistel-permuted) over the WHOLE chunk: measured 56.7 s per
 * iteration at 2x32 GiB, so only 2 completed iterations per 120 s
 * invocation, and at 2x64 GiB (129 s) not a single one - there it verified
 * nothing at all any more. With the window it is about 3 s per iteration,
 * and the repetition rate per row rises by roughly a factor of 19 (same
 * rationale as at STRESS_WINDOW_BYTES). */
#define RANDOMROWMIX_WINDOW_BYTES (256UL * 1024 * 1024)

/* -------------------------------------------------------------------------
 * ANSI colours
 * ---------------------------------------------------------------------- */
#define COL_RESET   "\033[0m"
#define COL_RED     "\033[1;31m"
#define COL_GREEN   "\033[1;32m"
#define COL_YELLOW  "\033[1;33m"
#define COL_CYAN    "\033[1;36m"
#define COL_BOLD    "\033[1m"
/* v5.7: hides/shows the terminal's blinking text cursor. Windows users
 * reported the console cursor visibly "flying along" the live progress
 * line as it gets rewritten in place via '\r' every ~500ms - the cursor
 * just sits wherever the last printf() left it, and the eye reads that as
 * it "wandering" across the screen. Standard fix: hide it for the
 * duration of the live-updating display, show it again afterwards. Works
 * through the same ENABLE_VIRTUAL_TERMINAL_PROCESSING opt-in that already
 * makes COL_RED/COL_GREEN/etc. work on Windows (see
 * ram_enable_ansi_console()), so no extra platform code is needed. */
#define COL_HIDE_CURSOR "\033[?25l"
#define COL_SHOW_CURSOR "\033[?25h"
/* v5.11: erase-to-end-of-line. User report (tester, CachyOS): when
 * started via "sudo ./rampage", several snapshots appeared side by side in
 * the \r-updated live progress line instead of cleanly overwriting each
 * other. print_progress() itself is correctly serialized via g_mutex (the
 * only writer is the main thread) - no race in the code. Suspected cause:
 * sudo (CachyOS sudoers default "use_pty") does not attach the program
 * directly to the real TTY but relays through its own pseudo terminal;
 * under the extreme load typical here (32 threads, ~90% RAM) that relay or
 * the terminal window can be starved by the scheduler for a moment, several
 * \r updates pile up and are delivered late/bundled. \033[K after every
 * update is the correct general safeguard for this: it reliably erases
 * everything from the current cursor position to end of line, regardless of
 * whether and how much line lengths differ between two updates - replacing
 * the previous stopgap of appending three spaces on suspicion in
 * print_progress(). RAMpage itself does not need root (see
 * ram_alloc_buffer()/ram_get_*()) - sudo was unnecessary here and is at the
 * same time the mechanism that triggers the bug in the first place;
 * README/README_en corrected, sudo no longer recommended. */
#define COL_CLEAR_EOL   "\033[K"
/* v5.1: marks the currently active preset line in the "Recommended Tests"
 * menu green. First implemented as black text on a green background,
 * changed in v5.2 on user feedback ("that hurts your eyes") to plain green
 * text without a background - a standard SGR code, no truecolor, so it also
 * works through ENABLE_VIRTUAL_TERMINAL_PROCESSING on Windows and in any
 * 16-color terminal. */
#define COL_PRESET_HL "\033[1;32m"
/* Auto-generated from assets/RAMpage_notitle.png (200x100 downsample,
 * logo without subtitle -- quarter-block rendering: 2x2 pixels per
 * character, 100x50 characters. */
#define LOGO_W 200
#define LOGO_H 100
static const uint8_t LOGO_RGB[LOGO_H][LOGO_W][3] = {
  {{8,9,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{8,10,12},{9,10,13},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{8,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,13},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,13},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{10,10,13},{10,11,13},{10,11,13},{10,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{10,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12}},
  {{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,13},{9,9,12},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,9,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{8,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{8,9,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,9,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,13},{9,10,12},{9,10,13},{8,10,12},{8,9,12},{8,10,12},{8,9,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,13},{9,9,13},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{8,10,12},{9,10,12},{9,9,12},{9,10,13},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,9,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,13},{8,10,12},{9,9,13},{9,9,13},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{8,9,13},{9,9,12},{9,9,13},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,13},{9,10,13},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{8,9,12},{9,9,13},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{8,10,12},{8,9,12},{9,10,13},{9,9,13},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,13},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,13},{9,9,13},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{8,10,12},{8,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{8,9,13},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{10,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,12},{8,10,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{10,10,12},{9,9,12},{9,10,13},{10,10,13},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{10,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{10,10,13},{10,10,13},{10,10,13},{10,10,13},{9,10,12},{10,10,13},{9,10,13},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{10,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{8,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,9,12},{9,9,12},{8,10,13},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{8,10,12},{8,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{8,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{8,10,12},{10,10,12},{11,10,12},{8,10,12},{6,10,12},{6,10,12},{7,10,12},{6,9,12},{6,10,12},{7,10,12},{6,9,12},{7,10,12},{11,9,12},{10,10,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{8,9,12},{8,10,12},{8,9,12},{9,10,12},{12,9,12},{8,9,12},{6,9,12},{6,9,12},{6,9,12},{6,9,12},{6,10,12},{6,9,12},{6,9,12},{7,10,12},{11,10,12},{10,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{10,10,12},{12,10,12},{8,10,12},{7,10,12},{6,9,12},{7,9,12},{6,10,12},{6,9,12},{10,10,12},{11,10,13},{9,9,12},{11,9,12},{7,10,12},{6,10,12},{6,9,12},{6,9,12},{6,10,12},{6,10,12},{10,10,12},{11,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,13},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,13},{9,9,13},{8,9,12},{9,10,13},{9,9,13},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13}},
  {{8,9,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{8,10,12},{8,10,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{8,10,12},{8,9,12},{8,9,12},{9,9,12},{8,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{13,10,12},{6,10,12},{0,9,12},{9,10,12},{15,10,12},{14,10,12},{14,9,12},{14,9,12},{14,10,12},{14,9,12},{15,10,12},{11,10,12},{0,9,12},{3,10,12},{12,10,12},{10,9,12},{8,10,12},{8,10,12},{8,10,12},{9,9,12},{12,10,12},{6,10,12},{0,9,12},{8,9,12},{15,10,12},{14,10,12},{14,10,12},{14,10,12},{14,10,12},{14,10,12},{14,9,12},{12,10,12},{0,10,12},{1,9,12},{12,9,12},{10,9,12},{8,10,12},{9,10,12},{9,9,12},{10,9,12},{12,10,12},{5,10,12},{0,9,13},{10,10,12},{15,9,12},{14,10,12},{14,9,12},{15,10,12},{14,10,12},{0,9,12},{0,9,12},{6,10,12},{0,9,12},{10,10,12},{15,10,12},{13,10,12},{14,10,12},{14,9,12},{14,9,12},{0,10,12},{0,9,12},{12,10,12},{11,9,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,13},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,13},{9,10,13},{8,10,12},{9,9,13},{9,10,13},{9,10,13},{9,10,12},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12}},
  {{8,9,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{8,9,12},{8,10,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{5,10,12},{0,9,12},{23,9,12},{159,12,13},{226,13,13},{232,13,13},{231,13,13},{231,13,13},{231,13,13},{231,13,13},{231,13,13},{231,13,13},{228,13,13},{175,12,13},{38,9,12},{0,9,12},{2,9,12},{9,10,12},{8,9,12},{9,9,12},{5,9,12},{0,10,12},{19,10,12},{149,11,13},{225,13,13},{232,13,13},{231,13,13},{231,13,13},{231,13,13},{231,13,13},{231,13,13},{231,13,13},{230,13,13},{182,12,13},{48,10,12},{0,9,12},{2,9,12},{9,9,12},{8,10,12},{9,9,12},{5,9,12},{0,9,12},{28,10,12},{165,12,13},{227,13,13},{232,13,13},{231,13,13},{231,13,13},{231,13,13},{231,13,13},{202,12,13},{73,10,13},{20,10,12},{166,12,13},{226,13,13},{232,13,13},{231,13,13},{231,13,13},{231,13,13},{231,13,13},{200,12,13},{77,10,12},{0,9,12},{0,9,12},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,13},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,13},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{8,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{8,10,12},{8,10,11},{8,9,12},{8,10,12},{9,10,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,11},{6,10,12},{28,10,13},{154,12,13},{210,12,13},{218,12,13},{194,12,13},{204,12,13},{202,12,13},{203,12,13},{203,12,13},{203,12,13},{202,12,13},{204,12,13},{197,12,13},{216,12,13},{214,12,13},{166,11,13},{46,9,12},{5,9,12},{11,10,12},{6,9,12},{25,9,12},{147,11,13},{208,12,13},{220,12,13},{191,12,13},{204,12,13},{202,12,13},{202,12,13},{203,12,13},{203,12,13},{202,12,13},{204,12,13},{196,12,13},{211,12,13},{218,12,13},{175,12,13},{54,10,12},{5,9,12},{11,10,12},{6,10,12},{30,10,12},{151,12,13},{208,12,13},{216,13,13},{193,12,13},{204,12,13},{202,12,13},{202,13,13},{203,12,13},{199,12,13},{199,12,13},{216,12,13},{204,12,13},{217,12,13},{195,12,13},{204,12,13},{202,12,13},{202,12,13},{203,12,13},{199,12,13},{208,12,13},{223,13,12},{179,12,13},{74,10,12},{4,9,12},{10,10,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,13},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,9,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12}},
  {{8,9,12},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{8,9,12},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{13,9,12},{0,9,12},{118,11,12},{255,13,13},{254,13,13},{215,13,13},{12,10,12},{0,10,12},{3,10,12},{2,10,12},{1,9,12},{1,10,12},{2,10,12},{1,9,12},{1,9,12},{189,12,13},{255,13,13},{255,13,13},{170,12,12},{0,9,12},{14,9,12},{0,9,12},{117,11,13},{255,13,13},{255,13,13},{223,13,13},{18,10,12},{0,9,12},{3,9,12},{1,9,12},{2,9,12},{1,9,12},{2,9,12},{2,9,12},{0,9,12},{175,12,13},{255,13,13},{255,13,13},{186,12,13},{0,9,12},{14,9,12},{0,9,12},{136,11,13},{255,13,13},{255,13,13},{207,13,13},{6,10,12},{0,10,12},{2,9,12},{2,9,12},{5,10,12},{0,9,12},{127,11,12},{255,13,13},{255,13,13},{208,12,13},{10,10,12},{0,10,12},{2,10,12},{2,9,12},{5,10,12},{0,9,12},{133,11,13},{255,13,13},{255,13,13},{217,12,13},{15,9,12},{8,10,13},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{10,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,13},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12}},
  {{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{8,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{12,9,12},{0,9,12},{120,11,12},{252,13,13},{243,13,13},{230,13,13},{27,10,12},{5,9,12},{11,10,12},{9,10,12},{10,10,12},{10,9,12},{10,10,12},{9,10,12},{12,9,12},{207,12,13},{248,13,13},{252,13,13},{171,12,12},{0,9,11},{14,9,12},{0,9,12},{121,11,12},{252,13,13},{243,13,13},{235,13,13},{35,10,12},{4,9,12},{11,9,12},{9,10,12},{10,10,12},{9,10,12},{10,9,12},{10,9,12},{8,9,12},{194,12,13},{251,13,13},{251,13,13},{185,12,13},{1,10,12},{14,9,12},{0,9,12},{140,11,13},{252,13,13},{246,13,13},{222,13,13},{21,10,12},{8,10,13},{11,10,12},{10,10,12},{13,10,12},{1,9,12},{151,11,13},{254,13,13},{245,13,13},{225,13,13},{25,10,12},{6,9,12},{11,10,12},{10,9,12},{13,10,12},{1,10,12},{154,11,13},{254,13,13},{246,13,13},{212,12,13},{17,10,12},{7,10,12},{10,10,13},{9,10,12},{11,10,12},{10,10,12},{8,10,12},{8,9,12},{8,10,12},{8,9,12},{10,10,12},{11,10,12},{9,9,12},{9,9,13},{8,9,12},{10,10,12},{12,9,12},{10,9,12},{8,9,12},{8,9,12},{8,10,12},{8,9,12},{10,10,12},{11,9,12},{9,9,12},{9,9,12},{9,9,12},{10,9,12},{12,10,12},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{8,10,12},{10,10,12},{10,9,12},{9,9,12},{9,10,12},{9,9,12},{10,10,12},{12,9,12},{9,9,12},{8,10,12},{8,9,12},{8,10,12},{8,10,12},{10,10,12},{10,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{8,10,12},{8,9,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12}},
  {{8,9,12},{8,10,12},{9,10,13},{9,9,13},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{8,10,12},{8,9,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{8,10,12},{8,9,12},{9,10,12},{8,9,12},{8,10,12},{8,9,12},{9,9,12},{9,9,12},{8,10,12},{13,9,12},{0,10,12},{117,11,12},{253,13,13},{244,13,13},{227,13,13},{29,10,12},{9,10,12},{14,10,12},{13,10,12},{13,10,12},{13,9,12},{13,9,12},{12,10,12},{15,10,12},{204,12,13},{249,13,13},{253,13,13},{169,12,12},{0,9,11},{14,9,12},{0,9,12},{119,11,13},{252,13,13},{244,13,13},{233,13,13},{35,9,12},{6,10,12},{13,9,12},{12,10,12},{12,9,12},{12,9,12},{12,9,12},{12,9,12},{10,9,12},{192,12,13},{252,13,13},{252,13,13},{183,12,13},{2,10,12},{14,10,12},{0,9,12},{137,11,13},{253,13,13},{247,13,13},{217,12,13},{18,10,12},{7,10,12},{10,10,13},{9,10,12},{11,9,12},{0,9,12},{145,11,12},{253,13,13},{246,13,13},{220,13,13},{22,10,12},{5,9,12},{10,10,12},{9,10,12},{12,9,12},{0,9,12},{149,11,13},{253,13,13},{248,13,13},{210,12,13},{17,10,12},{7,9,12},{10,9,12},{6,10,12},{0,9,12},{2,10,12},{7,10,13},{6,10,12},{5,10,12},{7,10,12},{1,10,12},{0,10,13},{7,10,12},{9,10,12},{9,9,12},{5,10,12},{0,9,12},{2,9,12},{6,9,12},{6,9,12},{6,9,12},{6,9,12},{0,10,12},{0,9,12},{7,10,12},{9,9,12},{10,9,12},{5,9,12},{0,9,12},{3,9,12},{6,10,12},{5,10,12},{5,10,12},{6,9,12},{0,9,12},{4,9,12},{9,9,12},{9,10,12},{10,10,12},{4,10,12},{0,9,12},{3,10,12},{6,10,12},{6,10,12},{6,10,13},{7,10,12},{0,9,12},{4,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,9,12},{9,9,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12}},
  {{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{8,10,12},{8,9,12},{9,10,12},{8,10,12},{8,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{8,10,12},{8,9,13},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{13,10,13},{0,9,12},{126,11,13},{255,13,13},{250,13,13},{226,13,13},{8,9,13},{0,9,12},{0,9,12},{0,10,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{200,12,13},{252,13,13},{255,13,13},{180,12,13},{0,9,12},{14,9,12},{0,9,11},{125,11,13},{255,13,13},{252,13,13},{232,13,13},{16,9,12},{0,10,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{185,12,13},{255,13,13},{255,13,13},{195,12,13},{1,10,12},{14,9,12},{0,9,12},{146,11,13},{255,13,13},{255,13,13},{232,12,13},{18,9,12},{6,9,12},{9,9,12},{9,9,12},{12,10,12},{0,9,12},{154,11,12},{255,13,13},{251,13,13},{234,13,13},{23,9,12},{5,10,12},{9,10,12},{9,10,12},{12,10,12},{0,9,12},{159,12,13},{255,13,13},{255,13,13},{225,12,13},{17,10,12},{7,9,13},{8,10,12},{15,10,12},{97,11,13},{203,12,13},{225,13,13},{223,13,13},{223,13,13},{225,13,13},{200,12,13},{95,11,13},{14,10,12},{8,10,12},{6,9,12},{20,10,12},{112,11,12},{208,12,13},{225,13,13},{223,13,13},{223,13,13},{225,13,13},{198,12,13},{91,10,12},{12,9,12},{7,10,12},{6,9,12},{21,9,12},{113,11,12},{209,12,13},{225,13,13},{223,13,13},{223,13,13},{226,13,13},{198,12,13},{48,10,12},{4,9,13},{12,10,12},{4,9,12},{24,10,12},{122,11,13},{213,12,13},{225,13,13},{223,13,13},{223,13,13},{226,13,13},{194,12,13},{45,10,12},{3,10,12},{10,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{10,10,13},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12}},
  {{8,9,12},{8,9,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{9,9,12},{8,10,12},{8,10,12},{8,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{10,9,12},{4,9,12},{55,10,12},{201,12,13},{230,13,13},{202,12,13},{127,11,13},{133,11,13},{134,11,13},{133,11,13},{130,11,13},{130,11,12},{130,11,12},{132,11,12},{122,11,12},{191,12,12},{245,13,13},{224,12,13},{84,10,12},{2,9,12},{12,10,12},{5,9,12},{44,10,12},{180,12,13},{221,13,13},{210,12,13},{150,11,13},{161,12,13},{160,12,13},{160,12,13},{160,11,12},{160,12,13},{160,12,13},{161,12,13},{152,11,13},{192,12,13},{224,12,13},{203,12,13},{85,11,12},{3,9,12},{12,9,12},{4,9,12},{59,10,13},{197,12,13},{219,12,13},{126,11,12},{6,9,12},{10,10,12},{9,9,12},{9,9,12},{10,10,12},{3,9,12},{63,10,12},{212,12,13},{234,13,13},{127,11,13},{7,9,12},{10,10,12},{9,9,12},{9,10,12},{11,9,12},{3,9,12},{66,10,12},{201,12,13},{218,12,13},{120,11,13},{6,10,12},{7,9,12},{19,9,12},{200,12,13},{255,13,13},{164,12,12},{105,11,13},{112,11,12},{112,11,12},{104,11,12},{171,12,12},{255,13,13},{194,12,13},{12,10,12},{31,10,12},{212,12,13},{255,13,13},{154,11,13},{106,11,13},{113,11,12},{113,11,12},{104,11,12},{181,12,13},{255,13,13},{181,12,13},{7,10,12},{34,10,12},{219,13,13},{255,13,13},{148,11,12},{104,10,12},{112,11,12},{110,10,12},{112,11,12},{87,10,12},{20,10,12},{9,10,12},{4,10,12},{41,10,12},{223,13,13},{255,13,13},{140,11,13},{106,11,13},{112,11,12},{110,11,12},{112,11,13},{84,10,12},{21,10,12},{7,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12}},
  {{8,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{9,10,12},{8,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{8,10,12},{9,9,12},{8,10,12},{8,9,12},{8,9,12},{9,10,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{9,9,12},{8,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{10,9,12},{0,9,12},{67,10,12},{153,11,12},{216,12,13},{248,13,13},{255,13,13},{254,13,13},{255,13,13},{255,13,13},{255,13,13},{255,13,13},{255,13,13},{255,13,13},{224,13,13},{82,10,12},{14,9,12},{0,9,12},{9,9,12},{9,10,12},{10,10,12},{0,9,12},{70,10,12},{152,11,13},{207,12,13},{252,13,13},{255,13,13},{255,13,13},{255,13,13},{255,13,13},{255,13,13},{255,13,13},{255,13,13},{255,13,13},{223,12,13},{167,11,13},{102,10,12},{5,10,12},{8,9,12},{9,10,12},{10,9,13},{0,10,13},{80,11,12},{118,11,12},{13,10,12},{4,9,12},{10,10,12},{8,9,12},{9,9,12},{8,9,12},{9,10,12},{0,9,12},{14,10,12},{27,9,12},{0,9,12},{7,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{0,9,12},{85,11,12},{113,10,12},{11,10,12},{6,10,12},{3,9,12},{35,10,12},{244,13,13},{255,13,13},{102,11,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{118,11,12},{251,13,13},{238,13,13},{23,10,12},{56,10,12},{251,13,13},{254,13,13},{77,10,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{127,11,13},{254,13,13},{232,13,13},{16,10,12},{59,10,12},{255,13,13},{254,13,13},{81,10,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{8,9,12},{13,10,12},{0,9,12},{71,10,12},{255,13,13},{254,13,13},{55,10,12},{0,9,12},{0,9,13},{0,10,12},{0,10,13},{0,9,12},{6,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{8,10,12},{8,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,9,12},{8,9,12},{9,9,12},{8,10,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{8,9,12},{8,10,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{8,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{8,10,12},{9,9,12},{8,9,12},{8,10,12},{8,9,12},{8,10,12},{12,10,12},{1,9,12},{89,10,12},{254,13,13},{254,13,13},{200,12,13},{178,12,13},{240,13,13},{195,12,13},{112,11,12},{49,10,12},{51,10,12},{63,10,12},{65,10,12},{57,10,12},{21,10,12},{0,9,12},{6,10,12},{11,9,12},{8,10,12},{12,10,12},{1,9,12},{94,10,13},{255,13,13},{255,13,13},{212,12,13},{50,10,12},{46,10,12},{48,10,12},{47,10,12},{47,10,12},{47,10,12},{47,10,12},{49,10,12},{39,10,12},{168,12,13},{255,13,13},{255,13,13},{158,11,13},{1,9,12},{14,10,12},{0,10,12},{108,11,13},{255,13,13},{255,13,13},{193,12,13},{11,10,12},{8,10,12},{9,10,12},{9,9,12},{8,10,12},{8,10,12},{10,9,12},{7,10,12},{4,9,12},{11,9,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{11,10,12},{0,9,12},{119,11,13},{255,13,13},{255,13,13},{185,12,13},{10,9,12},{4,10,12},{28,10,12},{230,13,13},{254,13,13},{122,11,12},{33,10,12},{43,10,12},{43,10,12},{33,10,12},{136,11,13},{255,13,13},{230,13,13},{17,9,12},{41,10,12},{229,13,13},{252,13,13},{114,10,12},{45,10,12},{54,10,12},{54,11,12},{44,10,12},{151,11,13},{254,13,13},{204,12,13},{11,10,12},{48,10,12},{245,13,13},{254,13,13},{81,10,13},{7,10,12},{39,10,12},{40,10,12},{41,9,12},{22,10,12},{0,9,12},{6,9,12},{1,9,12},{57,10,12},{246,13,13},{253,13,13},{88,11,12},{33,10,12},{42,10,12},{40,10,12},{41,10,12},{22,10,13},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12}},
  {{8,9,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{8,10,12},{13,10,12},{0,10,12},{125,11,12},{255,13,13},{244,13,13},{226,13,13},{155,12,13},{247,13,13},{255,13,13},{237,13,13},{156,12,12},{47,10,12},{0,9,12},{0,9,12},{0,9,12},{8,9,12},{11,10,12},{9,10,12},{9,10,12},{9,10,12},{12,10,12},{0,9,12},{125,11,13},{255,13,13},{243,13,13},{237,13,13},{27,10,12},{0,9,12},{1,9,12},{0,10,12},{0,10,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{195,12,13},{252,13,13},{252,13,13},{191,12,13},{2,9,12},{13,10,12},{0,9,12},{145,11,13},{255,13,13},{245,13,13},{226,12,13},{20,10,12},{6,10,12},{9,10,12},{8,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{10,9,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{12,10,12},{0,9,12},{157,11,13},{254,13,13},{246,13,13},{219,12,13},{18,9,12},{8,9,12},{2,9,12},{98,11,12},{223,12,13},{235,12,13},{245,13,13},{246,13,13},{245,13,13},{246,13,13},{234,13,13},{161,11,13},{59,10,12},{8,9,12},{1,9,12},{112,10,12},{224,12,13},{238,13,13},{248,13,13},{248,13,13},{248,13,13},{247,13,13},{237,13,13},{218,12,13},{80,10,12},{2,9,13},{3,10,12},{128,11,13},{147,11,13},{3,10,12},{150,11,13},{246,13,13},{245,13,13},{246,13,13},{221,13,13},{119,11,12},{24,10,12},{8,9,12},{6,9,12},{126,11,12},{230,13,13},{238,13,13},{246,13,13},{246,13,13},{245,13,13},{248,13,13},{212,12,13},{50,10,12},{3,9,12},{11,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12}},
  {{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{8,10,12},{8,9,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{13,10,12},{0,9,12},{118,11,12},{254,13,13},{245,13,13},{226,13,13},{12,10,12},{48,10,12},{161,12,13},{247,13,13},{255,13,13},{252,13,13},{170,12,13},{62,10,12},{0,9,12},{0,9,12},{11,10,12},{11,9,12},{8,10,12},{9,9,12},{12,10,12},{0,9,12},{119,11,13},{255,13,13},{245,13,13},{232,13,13},{33,10,12},{6,10,12},{12,9,12},{11,10,13},{11,10,12},{11,9,12},{11,9,12},{11,10,12},{8,9,12},{190,12,13},{253,13,13},{254,13,13},{184,12,13},{2,9,12},{13,10,12},{0,9,12},{138,11,13},{255,13,13},{248,13,13},{219,12,13},{18,9,12},{7,10,13},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{11,10,12},{0,9,12},{150,11,13},{255,13,13},{249,13,13},{212,12,13},{18,10,12},{3,10,12},{24,10,12},{211,12,13},{253,13,13},{135,11,12},{57,10,12},{66,11,12},{62,10,12},{64,10,12},{48,10,12},{2,9,12},{0,10,12},{3,9,12},{44,10,12},{228,13,13},{253,13,13},{114,11,12},{46,10,12},{55,10,12},{55,10,12},{45,10,12},{150,11,13},{254,13,13},{203,12,13},{12,10,12},{40,10,12},{227,13,13},{240,13,13},{69,10,12},{25,10,12},{65,10,12},{69,11,12},{58,10,13},{167,11,13},{255,13,13},{192,12,13},{2,9,12},{49,10,12},{229,13,13},{248,13,13},{106,11,12},{60,11,12},{68,10,12},{66,11,12},{68,11,13},{48,10,12},{13,9,12},{8,10,13},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{8,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{8,10,13},{9,10,12},{9,10,12}},
  {{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,10,12},{9,9,12},{8,10,12},{8,10,12},{12,9,12},{0,9,12},{118,11,12},{254,13,13},{245,13,13},{226,13,13},{27,10,12},{0,9,12},{0,9,12},{50,10,12},{157,11,13},{244,13,13},{255,13,13},{250,13,13},{168,12,13},{60,10,12},{0,9,12},{0,9,12},{10,9,12},{9,10,12},{12,9,12},{0,9,12},{119,11,13},{254,13,13},{245,13,13},{231,13,13},{32,10,12},{3,9,12},{10,9,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{6,9,12},{189,12,13},{253,13,13},{254,13,13},{183,12,13},{1,9,12},{14,10,12},{0,9,12},{137,11,13},{254,13,13},{248,13,13},{218,12,13},{18,10,12},{6,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{12,10,12},{0,9,12},{149,11,13},{254,13,13},{249,13,13},{211,12,13},{18,9,12},{0,9,12},{34,10,12},{239,13,13},{253,13,13},{107,11,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{0,9,12},{10,9,12},{13,9,12},{0,9,12},{58,10,12},{241,13,13},{252,13,13},{87,11,12},{0,9,12},{2,9,12},{2,10,12},{0,9,12},{135,11,13},{252,13,13},{223,13,13},{15,10,12},{61,10,12},{255,13,13},{255,13,13},{86,10,13},{0,9,12},{0,9,12},{0,10,12},{0,9,12},{138,11,12},{251,13,13},{224,13,13},{3,10,12},{71,11,12},{255,13,13},{255,13,13},{54,10,12},{0,9,12},{0,9,12},{0,9,12},{0,9,13},{0,9,12},{5,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,13},{9,9,13},{8,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,13},{9,9,13},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12}},
  {{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{8,10,12},{8,10,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{9,10,12},{13,10,12},{0,9,12},{125,11,12},{255,13,13},{241,13,13},{234,13,13},{26,9,12},{6,9,12},{13,10,12},{0,9,12},{0,9,12},{50,10,12},{157,12,13},{244,13,13},{255,13,13},{250,13,13},{168,12,12},{56,10,12},{1,9,12},{9,9,12},{12,10,12},{0,9,12},{127,11,12},{255,13,13},{242,13,13},{239,13,13},{34,10,12},{3,9,12},{10,9,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{7,9,12},{199,12,13},{251,13,13},{252,13,13},{193,12,13},{1,9,12},{14,9,12},{0,9,12},{146,11,13},{255,13,13},{245,13,13},{227,13,13},{20,10,12},{6,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{8,9,12},{9,9,12},{12,10,12},{0,10,12},{158,11,13},{255,13,13},{246,13,13},{220,12,13},{19,10,12},{0,9,12},{34,10,12},{248,13,13},{255,13,13},{119,11,12},{2,9,12},{14,10,12},{11,10,12},{11,10,12},{11,10,12},{9,9,12},{11,10,12},{0,9,12},{58,10,12},{253,13,13},{255,13,13},{99,11,12},{2,10,12},{14,10,12},{14,10,12},{2,10,12},{146,11,13},{255,13,13},{230,13,13},{19,10,12},{36,10,12},{231,13,13},{255,13,13},{127,11,12},{76,10,12},{86,10,12},{86,11,13},{76,10,13},{172,12,12},{255,13,13},{183,12,13},{2,9,12},{46,10,12},{233,13,13},{255,13,13},{121,11,12},{78,10,12},{85,11,12},{84,11,13},{85,11,12},{63,10,12},{16,10,12},{7,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,13},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{10,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12}},
  {{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,13},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,11},{9,9,12},{8,9,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{9,9,12},{12,10,12},{1,9,12},{86,10,12},{253,13,13},{255,13,13},{193,12,13},{14,10,12},{7,10,12},{9,9,12},{11,10,12},{12,9,12},{0,10,12},{0,9,12},{50,10,12},{157,12,13},{243,13,13},{255,13,13},{255,13,13},{119,11,12},{1,9,12},{13,9,12},{1,9,12},{81,10,12},{247,13,13},{255,13,13},{199,12,13},{18,10,12},{7,10,12},{10,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{10,10,12},{3,9,12},{146,11,13},{255,13,13},{255,13,13},{141,11,13},{1,10,12},{14,9,12},{1,9,12},{99,11,13},{253,13,13},{255,13,13},{183,12,13},{10,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{8,9,12},{8,10,12},{8,9,12},{8,9,12},{9,9,12},{11,9,11},{1,9,12},{109,11,13},{255,13,13},{255,13,13},{174,12,13},{9,9,12},{8,9,12},{12,10,12},{144,12,13},{184,12,13},{46,10,12},{4,9,12},{10,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{10,10,12},{7,10,12},{18,9,13},{158,12,13},{180,12,13},{35,10,12},{5,10,12},{10,10,12},{10,10,12},{3,10,12},{61,10,12},{190,12,13},{128,11,13},{9,9,12},{6,9,12},{31,10,12},{134,11,13},{223,12,13},{238,13,13},{236,13,13},{236,13,13},{238,13,13},{208,12,13},{97,10,12},{16,9,12},{9,10,12},{6,9,12},{35,10,13},{140,11,13},{227,13,13},{238,13,13},{236,13,13},{236,13,13},{239,13,13},{205,12,13},{46,10,12},{3,9,12},{11,10,12},{9,10,12},{9,9,12},{9,10,13},{11,12,14},{11,13,15},{12,13,14},{11,13,14},{12,13,14},{12,14,15},{11,13,14},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{10,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{8,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{8,10,12},{8,9,12}},
  {{8,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,11},{9,9,12},{8,10,12},{8,10,12},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{8,9,11},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{8,10,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{3,9,12},{60,10,13},{90,11,12},{21,10,12},{5,10,12},{10,10,12},{9,9,12},{8,10,12},{8,9,12},{11,10,12},{12,10,12},{0,10,12},{0,10,12},{47,10,12},{111,11,12},{130,11,12},{56,10,12},{5,9,11},{9,9,12},{9,10,12},{2,9,12},{53,10,12},{85,11,12},{22,9,12},{4,10,12},{10,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{7,9,12},{8,9,12},{73,10,12},{73,10,12},{7,9,12},{7,9,12},{9,10,12},{9,10,12},{3,10,12},{60,10,13},{83,10,12},{17,10,12},{5,10,12},{10,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{4,9,12},{63,10,12},{80,11,13},{14,9,12},{6,10,12},{10,10,12},{6,10,12},{0,9,12},{0,10,12},{2,10,12},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,13},{9,9,12},{5,9,12},{0,9,12},{0,10,12},{4,10,12},{9,9,12},{9,10,13},{8,9,12},{9,10,12},{1,10,12},{0,9,12},{0,9,12},{7,9,12},{10,10,12},{2,9,12},{0,9,12},{15,10,12},{21,10,12},{21,9,12},{21,10,12},{22,10,12},{9,9,12},{0,10,12},{6,10,12},{9,10,12},{9,10,12},{2,10,12},{0,9,12},{16,10,12},{22,9,12},{21,9,12},{20,10,12},{21,9,12},{8,10,12},{6,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,8,11},{0,0,2},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{11,12,14},{10,11,13},{9,10,12},{9,10,12},{9,11,13},{11,13,14},{10,12,13},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,13},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12}},
  {{8,9,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{8,9,11},{9,9,12},{9,9,12},{9,9,11},{8,9,12},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,9,12},{10,9,12},{0,9,12},{0,10,12},{6,10,12},{9,10,12},{8,9,12},{8,10,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{10,9,12},{11,10,12},{0,10,12},{0,9,12},{0,9,12},{0,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{0,9,12},{0,9,12},{6,9,12},{10,9,13},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{0,9,12},{0,10,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{10,10,12},{0,9,12},{0,9,12},{7,10,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{9,9,12},{8,10,12},{9,9,12},{8,10,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{0,9,12},{0,9,12},{7,9,12},{9,10,12},{8,10,12},{9,10,12},{11,9,12},{11,9,12},{10,9,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{11,10,12},{11,10,12},{10,10,12},{8,9,12},{9,9,13},{9,9,12},{9,9,12},{11,9,12},{11,9,12},{11,9,12},{9,9,12},{9,10,12},{10,10,12},{11,9,12},{6,10,12},{5,10,12},{5,9,12},{5,10,12},{5,10,12},{8,9,12},{11,10,12},{9,10,12},{8,9,12},{9,9,13},{10,10,12},{11,10,12},{6,10,12},{5,9,13},{5,9,12},{5,9,12},{4,9,12},{8,9,12},{9,9,12},{9,9,12},{8,10,12},{10,10,13},{7,8,9},{7,8,5},{86,116,64},{109,145,81},{110,144,81},{112,147,81},{92,120,65},{77,101,55},{65,85,47},{0,0,0},{2,1,5},{10,11,14},{11,12,14},{5,5,8},{0,0,4},{2,0,7},{8,8,12},{10,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12}},
  {{8,9,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,13},{9,10,12},{9,9,12},{9,10,12},{8,9,13},{9,10,12},{11,10,12},{12,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{11,10,12},{12,9,12},{13,10,12},{10,10,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{11,10,12},{12,9,12},{10,10,12},{9,9,12},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{11,9,12},{11,10,12},{9,9,12},{8,9,12},{9,10,12},{8,9,12},{9,9,12},{11,10,11},{12,9,12},{10,10,13},{9,9,13},{9,10,12},{8,10,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,13},{11,10,12},{11,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,13},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{8,10,12},{8,10,12},{8,9,12},{9,10,13},{10,10,12},{10,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{10,10,12},{12,10,12},{10,10,12},{9,9,12},{10,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,11},{10,10,12},{0,0,1},{0,0,0},{139,186,104},{157,217,119},{104,168,91},{105,169,89},{103,167,87},{108,174,93},{101,157,83},{54,72,37},{23,28,16},{1,0,1},{0,0,0},{15,20,11},{47,65,35},{41,57,32},{13,19,12},{6,7,8},{10,11,13},{10,11,13},{7,9,12},{7,8,11},{11,13,14},{10,12,13},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{8,9,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12}},
  {{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{8,9,12},{8,9,12},{8,10,12},{8,9,12},{9,9,12},{8,9,11},{8,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{9,10,13},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,13},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,9,13},{9,9,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{8,9,12},{10,11,12},{11,11,12},{10,10,12},{8,10,12},{8,9,12},{8,9,12},{8,10,12},{8,10,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{6,8,12},{3,7,12},{6,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,13},{8,9,8},{4,4,3},{47,63,36},{90,120,67},{85,144,75},{70,137,69},{46,112,56},{48,114,57},{49,118,59},{46,115,58},{58,122,62},{92,158,83},{105,162,84},{104,153,80},{98,142,76},{74,130,67},{86,153,79},{93,158,80},{24,39,18},{0,0,0},{7,6,11},{3,1,6},{6,7,6},{8,9,7},{0,0,0},{1,0,4},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{10,12,13},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12}},
  {{8,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{8,9,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{8,10,12},{8,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,9,13},{8,9,12},{9,10,12},{8,9,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,11},{8,9,12},{9,9,12},{9,10,12},{4,7,12},{0,3,11},{6,7,12},{12,12,12},{10,10,12},{8,9,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,13},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{19,13,12},{33,18,10},{16,11,10},{7,8,12},{9,9,12},{9,10,12},{9,9,12},{9,11,13},{0,0,1},{0,0,0},{111,154,84},{171,233,129},{76,143,73},{49,119,58},{60,129,64},{61,132,66},{61,131,66},{61,132,66},{59,130,65},{51,121,59},{63,133,66},{73,143,72},{74,142,73},{59,127,64},{49,119,59},{50,111,56},{50,74,39},{45,63,34},{19,24,12},{14,20,9},{83,117,64},{118,167,89},{74,105,55},{45,65,34},{3,4,3},{8,9,9},{10,11,13},{6,5,9},{1,0,6},{5,4,9},{6,7,9},{9,11,12},{9,11,13},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{8,9,12},{9,9,12},{8,9,12},{8,10,12}},
  {{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{8,9,11},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,10,12},{8,10,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,11},{8,10,12},{8,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{9,10,12},{7,8,12},{30,22,13},{55,37,15},{18,15,12},{0,0,10},{4,6,11},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{8,10,12},{8,9,12},{9,9,13},{8,9,12},{9,10,12},{9,10,12},{11,11,12},{0,1,11},{104,67,19},{246,160,37},{94,64,21},{0,2,10},{12,11,12},{9,10,12},{9,10,13},{0,0,1},{36,49,27},{66,87,48},{76,130,69},{62,132,67},{59,125,64},{59,129,65},{55,123,61},{47,105,54},{49,107,56},{49,108,56},{50,114,57},{56,124,62},{59,130,65},{57,130,64},{55,125,62},{57,124,62},{52,119,59},{57,125,62},{70,143,73},{90,159,81},{112,171,85},{112,173,85},{83,150,77},{64,127,67},{71,133,72},{29,56,31},{0,0,0},{0,0,1},{2,0,5},{13,17,10},{32,47,24},{12,18,10},{6,8,5},{4,1,6},{4,1,6},{7,8,9},{9,11,13},{9,12,13},{10,12,13},{9,9,12},{9,10,12},{9,10,11},{9,9,12}},
  {{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,10,13},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,9,12},{8,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{10,10,13},{10,11,12},{10,11,13},{10,10,13},{9,9,11},{8,9,11},{8,9,11},{8,8,11},{8,9,11},{8,9,11},{8,8,11},{8,9,11},{9,9,12},{8,9,11},{8,9,11},{7,9,11},{8,9,11},{9,9,12},{9,10,12},{10,11,13},{10,11,13},{10,11,13},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{12,12,13},{0,0,7},{140,112,44},{255,230,91},{177,129,46},{106,59,12},{44,29,14},{4,7,12},{10,10,12},{8,10,12},{9,10,12},{8,10,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{14,12,12},{7,1,6},{107,78,25},{251,207,67},{98,79,29},{0,0,7},{12,11,12},{9,9,11},{10,11,11},{9,12,6},{111,152,86},{193,251,143},{103,162,89},{47,115,57},{59,129,65},{55,122,63},{36,71,43},{23,24,28},{28,32,33},{28,30,32},{23,35,30},{19,47,31},{37,82,44},{42,92,48},{47,106,55},{51,116,58},{82,155,80},{78,150,77},{56,125,63},{56,123,63},{61,126,65},{60,128,65},{56,121,62},{52,116,59},{50,118,59},{39,77,38},{43,72,34},{30,48,23},{19,29,14},{48,83,40},{102,174,87},{84,144,74},{77,131,69},{26,49,24},{14,30,15},{0,0,0},{1,0,2},{3,0,5},{3,0,5},{9,9,12},{9,10,12},{9,9,12},{8,9,12}},
  {{8,10,12},{9,9,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,9,13},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{8,9,12},{8,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{8,9,11},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{8,10,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{10,11,12},{11,11,13},{10,10,12},{4,6,9},{4,6,10},{3,4,8},{1,2,6},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,1,1},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,1},{4,6,10},{3,4,8},{3,4,8},{3,4,9},{10,10,12},{10,10,13},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,10,12},{8,10,12},{8,10,12},{8,10,12},{8,9,11},{10,11,13},{3,3,8},{88,83,43},{164,161,77},{156,116,40},{167,95,16},{58,36,13},{5,6,11},{13,12,12},{10,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{12,11,12},{1,2,11},{104,68,18},{227,149,35},{150,100,29},{42,26,12},{21,15,12},{8,8,12},{10,10,13},{2,1,4},{0,0,0},{109,154,81},{141,200,110},{115,174,95},{80,143,76},{53,120,62},{61,130,68},{30,63,38},{37,36,42},{96,98,97},{86,87,87},{81,82,83},{77,77,78},{61,60,62},{44,42,47},{41,40,46},{26,47,36},{23,52,32},{67,109,61},{70,119,66},{46,108,55},{56,118,60},{98,167,85},{85,152,79},{57,124,63},{58,127,64},{56,127,62},{64,135,67},{67,139,68},{80,150,76},{94,158,83},{64,130,65},{51,119,60},{57,126,63},{59,127,64},{49,107,55},{47,102,53},{43,97,46},{37,82,38},{25,52,26},{24,52,26},{7,11,9},{5,5,7},{8,9,11},{8,9,11}},
  {{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{8,10,12},{8,9,12},{8,10,12},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{8,10,12},{9,10,12},{8,10,12},{9,9,12},{8,9,12},{8,9,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{8,9,11},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{8,10,12},{8,9,12},{8,9,11},{8,10,12},{8,9,12},{8,10,11},{9,9,11},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{10,11,13},{12,12,13},{4,7,10},{0,0,6},{0,0,0},{14,9,3},{16,9,3},{20,18,12},{23,21,15},{31,25,15},{175,148,96},{199,168,111},{194,163,106},{192,159,101},{191,158,101},{192,162,105},{172,135,82},{159,116,64},{193,160,102},{190,156,97},{194,160,100},{197,164,106},{46,35,20},{14,9,4},{23,19,12},{22,18,11},{17,14,8},{0,0,0},{5,5,7},{11,11,12},{10,10,12},{9,10,13},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{0,2,8},{0,0,4},{0,0,9},{0,1,12},{0,2,11},{0,4,12},{0,4,12},{3,6,12},{9,9,11},{9,10,12},{9,9,12},{8,10,12},{8,10,12},{9,9,12},{12,12,13},{0,0,7},{120,108,40},{251,225,81},{227,200,75},{38,40,22},{0,1,10},{10,11,12},{3,4,4},{12,15,8},{16,23,12},{120,168,90},{121,182,97},{45,113,57},{56,125,63},{60,132,65},{30,66,39},{17,27,24},{62,62,64},{100,102,101},{60,64,69},{37,43,51},{43,49,56},{54,60,66},{75,80,83},{81,86,87},{74,75,78},{71,71,75},{32,29,39},{16,16,22},{26,35,32},{28,42,34},{30,57,37},{34,68,42},{32,78,43},{42,98,50},{57,122,62},{55,119,62},{57,124,63},{55,124,62},{54,122,62},{57,124,64},{58,127,64},{58,130,67},{49,109,58},{1,0,1},{0,0,0},{11,26,11},{39,85,43},{69,147,75},{39,86,43},{1,3,1},{1,1,0},{8,8,10},{8,9,11}},
  {{8,9,12},{8,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{8,10,12},{8,9,11},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{12,12,14},{13,13,14},{12,13,14},{12,12,14},{12,13,14},{13,13,15},{12,13,14},{12,12,14},{9,10,13},{9,9,12},{8,9,11},{8,9,12},{9,9,12},{9,10,13},{11,11,12},{2,4,7},{0,0,0},{22,15,6},{60,43,21},{76,57,31},{196,152,88},{201,156,90},{214,175,109},{210,169,103},{188,143,78},{241,194,120},{238,192,120},{239,194,121},{252,211,138},{219,178,113},{139,98,52},{210,169,103},{247,206,132},{243,202,129},{245,204,131},{234,192,120},{221,179,110},{194,148,85},{190,145,80},{219,181,112},{221,182,114},{212,176,113},{87,73,45},{9,9,7},{0,0,0},{0,0,1},{9,9,11},{9,9,12},{9,10,13},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{10,12,13},{12,13,13},{12,11,13},{8,9,11},{54,30,9},{71,39,13},{63,37,14},{38,24,13},{6,8,12},{9,9,12},{9,9,12},{8,10,12},{8,9,12},{9,9,12},{8,9,12},{7,8,11},{19,20,15},{32,31,20},{31,28,18},{13,13,12},{9,9,12},{11,12,14},{0,0,0},{87,119,64},{171,227,126},{102,161,87},{58,126,64},{62,130,66},{55,119,61},{50,116,58},{16,35,23},{62,61,66},{106,107,106},{80,83,85},{40,46,54},{44,50,57},{58,62,67},{51,56,62},{43,49,57},{46,51,59},{47,53,60},{49,55,62},{72,77,78},{70,74,76},{73,74,78},{68,70,75},{46,48,56},{41,44,49},{39,44,44},{39,47,46},{19,25,26},{31,60,36},{53,116,59},{57,123,62},{58,127,63},{57,124,63},{56,126,63},{41,84,44},{33,59,33},{15,37,19},{12,30,16},{13,28,15},{37,80,42},{58,129,68},{22,52,28},{0,0,0},{4,4,4},{8,8,11},{8,9,11}},
  {{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{8,10,12},{8,10,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{9,10,12},{8,9,12},{9,9,11},{8,9,12},{11,12,14},{13,13,15},{13,13,14},{13,13,14},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{3,3,4},{6,6,7},{8,9,12},{9,10,13},{10,11,13},{7,7,8},{0,0,0},{33,26,14},{121,98,58},{138,103,54},{168,116,56},{220,173,101},{239,191,113},{226,178,102},{215,158,83},{202,141,69},{143,100,50},{163,115,55},{201,140,64},{206,147,72},{219,164,85},{170,123,61},{81,50,22},{183,136,71},{222,169,92},{213,162,87},{229,180,102},{173,129,72},{115,79,39},{225,185,117},{242,201,128},{233,192,120},{233,192,121},{210,167,103},{215,170,101},{136,101,55},{111,80,41},{70,56,31},{0,0,0},{0,0,0},{5,5,6},{8,8,11},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{10,11,12},{0,2,10},{188,143,49},{251,183,56},{232,129,20},{128,71,15},{3,4,10},{12,11,12},{9,10,12},{12,12,12},{11,11,12},{8,10,12},{8,9,12},{9,10,12},{6,7,11},{2,4,10},{3,4,10},{7,8,11},{4,4,6},{4,5,5},{4,7,4},{96,129,73},{145,205,114},{76,140,73},{52,122,60},{61,134,67},{36,79,45},{18,33,28},{55,61,58},{96,97,96},{93,96,97},{50,56,63},{37,44,52},{44,50,57},{67,71,74},{65,70,73},{42,48,56},{42,48,56},{42,48,56},{41,47,55},{42,48,56},{44,50,58},{43,50,58},{49,55,62},{63,68,72},{62,67,71},{72,77,81},{55,59,63},{12,13,19},{7,7,9},{22,56,34},{48,105,56},{59,129,63},{54,125,62},{50,118,59},{37,30,8},{33,13,0},{23,40,19},{20,37,18},{22,67,37},{21,67,38},{22,57,32},{11,33,16},{0,0,0},{6,7,9},{8,9,12},{8,8,11}},
  {{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,13},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{8,10,12},{8,10,11},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{10,10,13},{11,11,14},{13,13,15},{0,0,2},{0,0,0},{0,0,0},{0,0,0},{98,82,51},{141,114,69},{133,108,67},{135,110,69},{132,107,66},{130,105,64},{135,109,67},{129,105,66},{11,8,5},{0,0,0},{7,7,6},{8,8,7},{0,0,2},{1,1,0},{120,98,57},{185,152,93},{255,218,134},{213,163,90},{120,78,35},{154,115,63},{214,152,72},{216,147,63},{213,145,64},{209,143,65},{129,89,45},{117,81,42},{183,124,55},{184,123,54},{184,123,52},{158,106,48},{95,65,34},{155,104,45},{214,143,60},{209,143,63},{222,154,70},{160,109,50},{104,73,38},{205,153,80},{220,166,88},{234,191,117},{241,199,125},{153,108,56},{129,83,37},{221,172,100},{250,199,119},{212,175,109},{170,139,87},{70,58,35},{0,0,0},{7,6,6},{8,7,8},{8,9,12},{9,10,13},{10,11,13},{10,11,13},{11,11,14},{10,11,13},{9,9,12},{9,10,12},{9,10,12},{10,11,12},{0,1,9},{195,154,48},{255,208,65},{251,211,88},{132,111,56},{0,0,2},{11,11,12},{5,7,11},{0,0,9},{0,1,10},{9,10,12},{8,9,12},{8,10,12},{10,10,12},{10,11,12},{10,11,13},{11,13,15},{2,3,1},{35,53,27},{142,197,109},{122,178,98},{58,127,64},{53,120,60},{57,125,63},{58,129,65},{30,49,36},{19,15,24},{81,85,87},{92,97,97},{77,81,83},{66,70,75},{60,65,70},{43,49,57},{39,45,53},{37,44,52},{40,46,54},{39,45,53},{42,48,56},{44,50,58},{43,50,57},{43,49,57},{43,49,57},{42,48,56},{40,46,54},{42,49,57},{35,40,48},{17,20,24},{2,0,0},{15,38,22},{31,78,47},{51,113,59},{63,136,67},{37,89,48},{16,60,34},{119,109,42},{179,158,58},{157,132,45},{160,136,47},{123,81,18},{76,40,4},{0,0,0},{2,1,2},{6,6,8},{8,8,10},{8,9,12},{8,9,12}},
  {{8,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,11},{8,9,12},{8,9,11},{9,9,12},{12,12,14},{11,12,13},{0,0,3},{0,0,0},{0,0,0},{64,51,30},{114,91,56},{104,84,52},{103,83,51},{211,173,109},{253,207,130},{244,199,125},{245,200,125},{249,205,130},{249,205,130},{252,207,131},{242,199,124},{159,125,73},{135,107,64},{108,84,50},{10,5,1},{52,42,25},{176,138,78},{218,165,89},{223,168,91},{207,153,80},{211,152,76},{192,131,58},{146,96,42},{112,73,32},{101,68,29},{99,66,28},{87,58,24},{71,47,20},{78,51,23},{81,53,22},{76,50,22},{81,54,24},{76,50,22},{61,40,18},{74,49,20},{92,62,26},{93,61,25},{83,54,22},{134,89,38},{186,124,56},{197,131,54},{197,132,56},{170,127,69},{168,130,76},{197,157,96},{199,158,95},{226,187,117},{231,193,122},{242,201,127},{255,221,141},{183,146,88},{131,98,53},{15,10,4},{0,0,0},{7,6,5},{5,5,6},{0,2,6},{0,2,6},{0,2,6},{5,7,10},{12,13,14},{11,11,13},{9,10,13},{10,10,12},{6,7,11},{77,51,13},{139,97,27},{255,201,74},{210,173,63},{138,123,44},{24,23,16},{20,15,11},{120,77,21},{84,56,20},{4,5,11},{10,10,12},{9,10,12},{9,9,12},{9,10,12},{7,8,10},{7,8,9},{0,0,0},{45,64,35},{151,220,120},{94,162,84},{52,120,60},{59,128,64},{56,125,62},{57,125,63},{22,42,28},{8,16,14},{15,17,19},{19,17,21},{36,36,39},{50,52,54},{48,52,56},{44,50,56},{55,60,65},{66,72,77},{67,71,75},{66,70,75},{45,51,59},{39,45,54},{43,49,56},{43,48,56},{43,49,56},{43,49,57},{45,50,59},{40,47,54},{19,21,26},{14,18,18},{7,24,13},{28,69,37},{44,103,56},{51,117,60},{61,138,70},{38,59,27},{6,3,0},{158,116,33},{229,177,54},{241,200,75},{249,212,79},{192,129,37},{119,69,17},{0,0,0},{5,5,5},{10,10,13},{8,9,12},{8,9,12},{9,9,12}},
  {{8,9,12},{8,9,12},{9,9,12},{8,10,12},{9,10,13},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{8,10,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{8,10,12},{8,9,12},{8,9,12},{9,9,12},{8,9,11},{9,9,12},{8,9,12},{12,12,14},{12,13,14},{0,0,0},{0,0,0},{23,18,8},{72,59,37},{140,116,75},{206,168,105},{249,202,126},{243,198,125},{245,199,126},{232,190,120},{228,187,118},{231,190,120},{229,188,119},{205,160,97},{200,156,94},{196,152,89},{192,147,85},{204,150,83},{135,98,55},{6,6,4},{114,95,60},{186,154,96},{234,182,103},{178,120,53},{180,123,55},{185,124,54},{190,127,56},{115,77,33},{66,43,18},{30,19,9},{18,11,6},{43,30,17},{51,35,20},{53,34,15},{39,22,6},{49,32,15},{60,40,20},{61,41,21},{50,32,15},{36,21,5},{41,26,11},{41,28,15},{32,20,10},{19,10,3},{58,38,15},{91,60,25},{147,99,47},{169,115,55},{123,83,40},{127,85,39},{211,156,81},{219,166,88},{235,192,117},{251,210,134},{185,146,87},{147,110,62},{184,138,77},{193,143,80},{123,95,55},{87,67,39},{0,0,0},{0,0,0},{31,20,8},{30,20,9},{28,18,8},{11,7,3},{0,0,0},{0,0,2},{4,4,5},{8,9,10},{12,12,14},{0,0,12},{17,15,12},{104,62,10},{205,161,44},{255,236,73},{36,32,17},{21,16,13},{137,91,25},{91,62,21},{3,5,11},{10,10,12},{8,9,11},{8,9,11},{9,10,13},{5,5,7},{9,13,6},{74,106,55},{107,150,80},{95,163,88},{66,136,70},{58,123,63},{58,125,64},{61,133,67},{61,135,67},{49,111,57},{45,107,54},{24,62,31},{15,41,21},{7,21,12},{0,0,0},{2,3,6},{11,8,13},{13,12,17},{20,19,24},{39,40,43},{47,49,52},{64,69,72},{66,71,75},{47,54,60},{45,52,59},{44,50,58},{44,50,58},{48,54,62},{39,45,51},{5,5,8},{11,22,15},{23,65,37},{45,105,53},{69,145,71},{45,103,53},{19,70,40},{61,63,25},{174,148,54},{213,172,62},{224,177,64},{209,147,44},{181,110,24},{66,39,10},{27,16,7},{5,5,6},{7,7,8},{9,9,12},{8,10,12},{8,9,12},{9,10,12}},
  {{8,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{8,10,12},{8,9,12},{8,9,12},{8,10,12},{8,9,11},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{8,9,12},{9,9,11},{8,9,12},{8,9,11},{8,9,12},{8,9,12},{10,10,12},{11,10,11},{0,0,0},{0,0,0},{97,78,48},{139,113,71},{216,177,108},{232,189,117},{248,202,127},{237,195,123},{230,190,120},{230,189,118},{231,191,121},{220,176,108},{213,166,98},{210,164,99},{205,161,98},{187,137,76},{179,131,71},{149,106,57},{146,103,56},{91,65,35},{38,25,12},{0,0,0},{205,164,97},{250,199,119},{216,164,89},{210,145,64},{201,138,62},{93,63,28},{86,57,24},{49,33,16},{29,20,11},{54,36,17},{71,47,22},{84,57,31},{89,61,34},{83,56,30},{69,46,22},{66,43,21},{81,55,28},{88,61,33},{82,56,30},{62,40,19},{69,46,22},{94,65,36},{81,56,30},{78,53,26},{51,34,17},{15,9,4},{38,24,13},{47,32,16},{111,73,35},{165,111,51},{204,137,56},{196,130,52},{176,131,70},{173,134,77},{166,125,67},{171,130,71},{224,184,114},{238,197,123},{255,212,134},{237,193,119},{130,91,44},{104,70,31},{55,37,17},{109,75,35},{163,113,56},{139,97,47},{125,89,46},{69,49,25},{0,0,0},{0,1,2},{3,4,6},{11,10,11},{10,10,12},{0,0,7},{56,50,22},{112,93,34},{20,18,13},{2,4,10},{0,0,10},{0,3,11},{9,10,11},{8,9,11},{8,9,11},{9,9,12},{11,11,14},{0,0,2},{1,3,0},{147,204,110},{168,228,123},{75,140,72},{53,122,61},{60,129,67},{53,117,62},{34,75,40},{30,66,37},{33,70,40},{39,78,45},{38,85,47},{35,84,46},{42,96,51},{44,99,52},{29,67,36},{16,38,21},{14,36,19},{8,26,13},{2,8,8},{0,0,5},{17,15,19},{23,21,25},{23,23,29},{29,31,38},{48,54,60},{47,54,59},{33,38,44},{21,23,28},{0,0,0},{26,63,32},{53,114,60},{56,122,61},{66,147,71},{46,86,42},{18,23,12},{114,81,21},{230,178,55},{230,189,70},{235,197,75},{205,149,47},{171,104,24},{16,10,1},{0,0,1},{10,11,13},{9,9,12},{8,10,12},{8,10,12},{9,10,12},{9,10,13}},
  {{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{8,10,12},{8,9,12},{9,10,12},{8,9,12},{8,10,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{8,9,11},{8,9,11},{8,9,12},{8,9,11},{9,9,12},{9,9,11},{9,9,12},{9,10,12},{9,10,11},{9,9,9},{0,0,1},{0,0,0},{75,62,37},{106,87,54},{223,182,114},{251,205,129},{232,190,120},{232,190,120},{230,190,120},{213,169,102},{207,161,96},{212,167,101},{213,168,101},{197,149,83},{191,141,77},{185,136,75},{180,131,72},{169,125,69},{160,118,65},{131,94,52},{120,85,48},{0,0,0},{80,63,37},{169,131,75},{161,112,52},{153,99,41},{158,105,46},{168,114,52},{132,88,38},{21,12,5},{25,17,9},{79,54,30},{87,60,32},{71,48,24},{59,39,19},{68,46,23},{74,50,26},{86,59,33},{81,57,31},{36,23,11},{42,28,15},{58,40,22},{58,40,22},{50,33,17},{43,28,14},{62,43,22},{74,51,27},{85,59,33},{63,43,21},{66,43,21},{35,23,12},{20,13,7},{42,27,12},{101,67,30},{179,122,56},{165,112,49},{149,98,42},{137,89,37},{198,145,73},{236,182,99},{241,198,122},{246,205,131},{217,175,106},{202,159,95},{191,132,64},{126,86,40},{0,0,0},{40,27,13},{98,67,34},{143,101,51},{190,136,70},{180,131,69},{176,130,68},{80,57,28},{4,2,0},{8,6,5},{9,8,8},{13,12,12},{1,2,9},{0,0,7},{6,7,11},{6,8,12},{0,3,12},{0,6,12},{9,10,12},{8,9,12},{8,9,12},{8,9,10},{6,7,8},{33,45,26},{77,106,56},{118,175,94},{111,175,92},{69,138,70},{56,128,64},{44,92,50},{27,57,35},{46,48,50},{53,48,56},{49,46,52},{48,43,52},{33,41,39},{29,44,37},{38,69,44},{41,88,47},{37,78,44},{27,64,37},{35,84,45},{43,102,55},{40,92,48},{40,90,48},{21,51,26},{11,30,15},{7,21,12},{10,19,15},{5,1,10},{9,6,12},{12,10,14},{7,10,10},{7,22,13},{38,89,47},{66,140,70},{57,124,64},{50,117,60},{28,51,26},{50,41,13},{209,170,57},{219,167,55},{212,149,40},{211,142,33},{100,61,14},{65,38,10},{10,6,1},{2,2,3},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12}},
  {{8,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{8,9,12},{9,10,12},{8,9,12},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{8,9,12},{8,9,11},{9,9,11},{8,9,11},{9,10,13},{10,10,12},{9,8,9},{0,0,0},{0,0,0},{57,46,26},{116,92,56},{214,176,111},{254,208,132},{232,191,121},{230,190,120},{234,193,122},{223,180,111},{208,163,97},{208,163,98},{206,160,95},{189,141,79},{183,133,72},{185,136,75},{185,137,76},{186,138,78},{183,136,77},{137,99,54},{127,91,50},{137,98,53},{131,93,51},{0,0,0},{147,124,75},{255,227,142},{191,139,72},{156,104,47},{149,101,49},{123,81,38},{29,18,8},{53,35,18},{77,52,27},{70,48,24},{71,48,25},{81,56,30},{85,59,32},{41,27,13},{25,16,7},{34,24,13},{31,21,11},{10,5,0},{4,2,0},{4,1,0},{4,1,0},{7,3,0},{6,3,1},{0,0,0},{15,10,5},{42,29,15},{46,30,14},{79,54,29},{76,51,28},{72,48,25},{22,14,6},{24,16,7},{55,36,19},{112,74,34},{198,132,57},{213,145,62},{203,136,57},{199,134,57},{183,140,80},{175,139,87},{154,104,51},{151,102,48},{181,137,77},{136,102,57},{33,21,9},{31,20,10},{37,25,12},{73,50,25},{103,71,36},{129,92,47},{166,119,61},{168,121,64},{172,124,66},{47,31,15},{0,0,0},{4,4,5},{8,8,9},{13,12,12},{4,7,11},{28,17,10},{115,59,11},{78,42,12},{4,7,12},{10,10,12},{10,10,13},{7,8,8},{0,0,0},{81,112,61},{193,255,144},{96,158,84},{44,114,56},{59,129,65},{59,128,65},{21,33,27},{46,43,49},{102,104,103},{87,91,93},{74,79,82},{71,76,79},{65,68,73},{67,69,76},{55,55,61},{44,42,49},{48,50,53},{47,51,51},{37,53,43},{30,67,39},{43,84,49},{41,80,46},{32,74,42},{36,89,49},{43,99,53},{39,92,49},{29,70,32},{21,51,24},{8,20,13},{17,44,24},{41,98,51},{49,109,56},{64,136,69},{47,105,55},{18,63,36},{61,48,14},{125,76,15},{225,184,63},{234,196,73},{230,178,57},{230,170,47},{36,28,7},{0,0,0},{7,7,9},{7,8,10},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{8,9,11},{8,9,11}},
  {{8,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{8,10,12},{8,9,12},{9,10,12},{8,10,12},{8,9,12},{9,9,12},{8,9,12},{8,9,12},{8,9,11},{9,10,12},{9,9,11},{9,8,9},{0,0,0},{0,0,0},{59,47,29},{113,92,58},{184,150,94},{254,207,129},{232,190,120},{229,189,120},{217,173,106},{214,170,105},{215,172,108},{201,155,92},{179,130,70},{207,161,96},{217,174,108},{193,146,85},{184,136,75},{186,138,77},{186,139,78},{189,141,81},{183,136,77},{142,104,59},{131,95,53},{62,42,21},{49,33,16},{60,37,16},{159,119,63},{207,160,93},{184,131,66},{210,144,66},{165,113,52},{71,45,19},{57,37,16},{75,52,29},{78,54,30},{64,43,22},{66,44,22},{52,35,18},{41,27,15},{13,8,4},{4,3,1},{20,12,5},{31,19,9},{50,31,12},{54,34,13},{57,35,13},{57,35,13},{48,29,11},{29,17,6},{12,6,1},{7,4,0},{0,0,0},{18,11,5},{44,29,14},{66,44,23},{71,48,25},{62,41,21},{58,39,20},{19,11,5},{67,43,18},{164,111,51},{169,115,53},{157,107,49},{158,108,50},{165,123,67},{164,124,69},{192,143,79},{209,161,93},{242,198,121},{213,167,96},{171,114,52},{58,39,18},{0,0,0},{45,31,16},{75,50,26},{111,80,42},{155,115,64},{188,141,78},{219,166,92},{132,97,50},{81,58,28},{10,7,2},{3,3,5},{11,12,13},{0,3,11},{59,42,19},{255,173,44},{168,114,31},{0,1,8},{9,9,10},{6,6,8},{8,10,9},{32,46,24},{67,103,53},{116,178,95},{77,143,73},{54,127,62},{49,114,58},{42,95,52},{12,16,16},{78,80,81},{98,100,99},{44,49,56},{33,40,49},{43,49,57},{39,46,54},{35,42,51},{57,63,68},{71,76,79},{68,72,75},{73,77,81},{66,67,72},{45,43,51},{43,40,47},{47,43,52},{32,40,40},{24,44,31},{40,77,45},{43,86,49},{43,89,51},{44,94,51},{45,104,55},{46,108,56},{59,132,65},{55,123,62},{49,109,58},{36,71,38},{8,21,13},{161,138,52},{240,194,67},{211,161,48},{217,165,46},{148,95,23},{91,53,13},{21,13,3},{3,2,2},{9,9,12},{8,9,12},{8,10,11},{8,9,12},{8,10,12},{9,9,12},{8,10,12},{9,9,12}},
  {{8,9,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{8,9,11},{8,9,12},{9,9,12},{9,10,12},{9,9,9},{0,0,2},{0,0,0},{64,52,32},{108,87,54},{187,153,97},{254,207,131},{235,192,122},{230,191,123},{216,172,106},{208,163,96},{214,168,100},{209,163,96},{183,135,75},{185,137,78},{188,141,81},{183,135,75},{181,132,74},{184,136,76},{185,137,78},{185,138,78},{185,138,78},{171,126,71},{159,117,66},{137,100,57},{129,93,52},{13,9,5},{0,0,0},{165,124,67},{215,162,88},{192,146,80},{164,116,58},{165,112,55},{116,79,38},{19,10,0},{60,41,20},{68,46,24},{67,46,24},{74,51,28},{54,36,19},{1,0,0},{9,4,0},{48,31,14},{59,39,19},{69,45,22},{53,35,17},{26,16,7},{23,13,5},{23,14,6},{27,16,8},{57,38,18},{60,38,17},{52,31,11},{36,22,7},{14,8,2},{4,1,0},{0,0,0},{29,19,10},{51,35,18},{74,51,27},{72,49,26},{61,40,18},{24,15,6},{92,63,32},{126,86,43},{148,99,46},{151,103,47},{221,170,95},{240,190,108},{246,203,126},{246,203,126},{243,201,125},{230,183,110},{217,149,70},{75,50,23},{1,1,0},{50,34,17},{75,50,25},{139,102,55},{214,162,91},{175,132,72},{165,124,69},{170,122,63},{153,108,52},{8,5,1},{0,0,1},{9,9,9},{0,0,7},{63,54,22},{255,238,80},{180,152,56},{0,0,9},{11,12,11},{2,3,1},{47,66,35},{162,225,120},{111,177,92},{41,113,53},{56,126,62},{60,133,66},{27,62,36},{19,36,28},{52,55,55},{86,86,86},{73,76,80},{41,48,56},{53,57,62},{82,85,85},{72,76,78},{53,58,64},{40,46,54},{40,46,54},{39,45,53},{39,45,53},{46,53,59},{53,59,66},{64,70,73},{71,76,79},{60,65,70},{51,53,60},{30,30,40},{26,25,35},{8,1,12},{18,34,22},{47,106,54},{55,120,60},{58,128,64},{47,108,55},{18,67,39},{51,56,24},{73,28,0},{165,127,43},{227,188,67},{231,191,61},{249,210,61},{93,68,15},{0,0,0},{8,8,9},{9,9,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{8,10,12}},
  {{8,9,12},{9,9,11},{9,9,12},{8,10,12},{9,10,13},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{8,10,12},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,11},{8,10,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,11},{8,9,12},{8,9,12},{8,9,11},{8,9,11},{9,9,12},{11,11,13},{11,11,12},{8,8,8},{0,0,2},{0,0,0},{43,36,22},{117,97,61},{199,163,102},{252,204,127},{233,191,120},{230,192,124},{213,171,106},{208,163,100},{201,154,91},{199,151,86},{215,170,103},{212,166,100},{187,139,78},{185,138,78},{185,138,78},{186,138,79},{186,139,79},{185,137,78},{184,137,77},{184,137,77},{185,137,78},{142,103,57},{128,91,50},{136,98,55},{125,90,50},{18,13,6},{3,2,1},{169,130,71},{223,170,93},{207,159,90},{185,131,67},{164,110,53},{111,76,37},{30,19,8},{62,42,22},{59,39,20},{62,42,22},{50,33,17},{17,12,6},{13,9,5},{54,34,14},{62,41,20},{51,32,15},{39,25,12},{0,0,0},{48,37,20},{95,72,39},{80,58,31},{44,32,16},{11,6,2},{30,19,8},{40,25,12},{53,33,14},{44,28,10},{33,20,7},{18,10,3},{0,0,0},{1,0,0},{58,39,20},{70,47,24},{70,47,25},{72,49,25},{57,37,18},{99,65,28},{213,142,59},{208,140,59},{209,143,63},{210,150,71},{181,140,84},{173,135,79},{178,140,84},{166,127,74},{152,102,47},{49,33,15},{0,0,0},{53,35,17},{81,54,27},{121,84,42},{178,125,64},{161,114,59},{160,113,58},{146,102,52},{130,90,45},{93,64,32},{45,30,14},{0,0,0},{4,4,8},{39,35,20},{154,135,51},{102,85,32},{0,0,5},{6,5,5},{0,0,0},{74,104,55},{151,219,115},{86,148,78},{55,124,61},{54,119,60},{50,116,60},{24,45,31},{51,50,54},{104,107,107},{96,97,97},{59,63,69},{43,49,57},{58,62,67},{65,69,72},{66,70,72},{56,61,65},{41,48,56},{43,49,57},{43,49,57},{43,50,57},{42,48,55},{41,47,55},{40,47,55},{39,45,54},{41,47,55},{42,48,56},{37,43,49},{25,29,34},{7,4,8},{18,36,25},{33,82,46},{55,119,60},{64,140,69},{54,105,52},{16,25,13},{113,103,39},{217,176,64},{208,161,56},{217,166,57},{175,117,33},{149,85,15},{32,19,2},{2,1,0},{9,9,10},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,9,11},{8,9,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,10,11},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{8,9,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{8,9,12},{8,9,11},{8,9,11},{8,9,12},{8,9,12},{9,10,12},{12,12,14},{9,10,10},{0,0,1},{0,0,0},{0,0,0},{64,52,32},{125,104,65},{176,146,94},{255,211,135},{234,191,121},{232,192,125},{221,180,114},{208,163,97},{206,160,94},{208,163,99},{208,162,99},{205,158,94},{185,136,75},{183,134,75},{186,138,78},{186,138,78},{186,138,78},{185,138,79},{186,138,78},{185,137,78},{184,137,78},{184,137,78},{184,137,78},{145,105,59},{129,93,52},{136,98,56},{125,90,50},{10,7,3},{0,0,0},{73,47,20},{166,121,62},{201,152,86},{168,118,60},{168,115,55},{122,83,39},{38,23,9},{68,46,25},{73,50,28},{71,49,28},{11,7,4},{14,9,4},{56,37,19},{65,45,23},{60,40,20},{16,10,3},{1,1,0},{89,65,33},{166,124,67},{205,153,84},{200,146,79},{158,115,62},{73,52,27},{43,30,15},{0,0,0},{37,23,9},{50,31,13},{41,24,8},{35,19,4},{5,3,0},{8,5,2},{74,50,26},{85,58,32},{85,58,32},{87,60,33},{23,14,4},{56,36,13},{166,113,52},{156,106,50},{160,108,49},{161,110,52},{164,123,67},{164,126,73},{169,130,76},{154,115,63},{149,102,49},{52,35,17},{0,0,0},{42,27,12},{65,42,19},{93,65,32},{140,99,51},{157,113,60},{159,116,62},{183,132,69},{186,133,69},{165,116,61},{83,58,30},{0,0,0},{13,12,11},{7,7,10},{0,0,6},{0,0,5},{0,0,0},{23,34,17},{77,108,55},{92,138,72},{87,159,80},{55,125,62},{61,130,66},{42,96,51},{29,74,42},{15,27,20},{41,38,41},{54,53,54},{57,58,60},{58,62,64},{53,58,62},{58,65,70},{57,64,70},{46,52,59},{47,54,62},{46,53,60},{42,48,55},{40,46,53},{39,45,53},{42,48,56},{43,49,57},{43,49,57},{43,49,57},{44,50,57},{48,54,62},{22,25,29},{9,16,15},{13,31,23},{30,63,38},{51,115,59},{52,116,58},{46,110,58},{45,79,37},{26,0,0},{138,105,34},{230,187,66},{227,186,66},{246,221,87},{139,109,40},{48,25,5},{11,9,5},{3,4,6},{8,9,11},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,9,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{9,10,12},{9,11,13},{13,13,15},{13,13,14},{12,13,14},{11,11,13},{9,10,13},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{8,9,11},{8,9,12},{9,10,12},{10,11,13},{12,12,14},{9,8,9},{4,5,6},{0,0,0},{0,0,0},{69,57,36},{135,111,70},{120,98,61},{195,160,99},{255,208,130},{237,194,122},{231,191,122},{219,178,113},{208,163,102},{198,153,93},{182,133,74},{205,160,96},{213,170,104},{187,138,78},{182,134,74},{186,138,79},{186,138,78},{186,138,78},{186,138,79},{186,139,79},{186,138,79},{186,138,79},{185,138,79},{185,137,78},{184,136,78},{184,137,77},{146,106,58},{129,92,51},{112,80,45},{102,72,40},{50,35,19},{44,30,17},{0,0,0},{156,126,72},{255,206,123},{211,152,76},{218,149,67},{179,123,58},{51,32,13},{38,24,10},{71,50,28},{67,46,25},{1,0,0},{41,27,13},{73,48,25},{61,41,21},{60,40,20},{3,2,1},{2,1,1},{115,83,43},{191,138,72},{168,122,64},{148,106,57},{159,114,61},{188,136,73},{143,103,54},{54,37,20},{31,21,10},{9,4,0},{27,15,3},{39,22,5},{7,4,1},{8,4,2},{70,47,24},{79,55,29},{84,59,32},{88,61,32},{14,8,3},{47,30,12},{157,105,48},{151,103,47},{157,106,49},{162,115,56},{238,196,120},{241,196,119},{224,171,93},{214,158,81},{211,142,64},{69,47,21},{0,0,0},{37,24,11},{62,40,19},{92,63,31},{128,90,45},{134,94,48},{133,94,49},{126,89,46},{125,88,46},{120,84,44},{59,41,20},{0,0,0},{0,1,10},{0,3,11},{12,13,13},{10,11,9},{2,3,2},{52,74,39},{172,235,124},{116,178,93},{44,114,55},{58,127,62},{56,125,61},{49,108,56},{46,103,54},{20,55,29},{6,29,13},{8,29,14},{3,8,8},{2,0,5},{11,9,15},{23,24,29},{26,27,32},{38,42,45},{52,56,59},{49,54,58},{43,51,58},{57,63,68},{68,73,77},{48,54,61},{43,48,56},{42,48,55},{44,49,57},{43,49,58},{36,43,49},{9,6,11},{8,20,10},{29,77,43},{39,92,48},{65,139,67},{50,112,56},{6,43,26},{74,89,40},{154,138,52},{193,155,51},{226,172,56},{209,158,53},{204,127,30},{71,42,9},{0,0,0},{10,9,10},{10,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12}},
  {{8,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,11},{8,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{10,10,13},{10,11,12},{4,4,6},{0,0,0},{0,0,0},{0,0,0},{0,0,3},{4,4,6},{6,6,8},{9,9,12},{8,9,11},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,11},{9,9,12},{10,10,13},{10,11,13},{8,8,11},{6,6,7},{0,0,2},{0,0,0},{0,0,0},{2,2,1},{115,95,62},{123,100,64},{203,168,107},{254,209,132},{245,199,125},{237,194,122},{232,191,121},{226,184,116},{211,165,99},{207,161,94},{208,163,99},{197,150,88},{188,140,80},{184,136,77},{182,133,74},{185,137,77},{186,138,78},{185,138,78},{186,138,78},{186,138,79},{186,138,79},{186,139,79},{186,138,79},{185,138,79},{185,138,78},{185,137,78},{185,137,78},{184,136,77},{170,124,69},{159,115,64},{90,62,33},{81,55,30},{88,61,33},{78,53,29},{0,0,0},{102,75,39},{191,140,74},{188,131,64},{163,110,50},{166,112,52},{150,103,50},{75,51,22},{55,37,18},{76,52,27},{42,28,15},{20,12,5},{30,20,10},{59,39,20},{59,40,19},{36,23,11},{2,1,0},{7,5,3},{93,68,36},{120,87,45},{163,117,63},{157,113,60},{163,116,63},{162,116,63},{163,117,64},{105,75,40},{33,21,10},{19,11,4},{23,12,2},{1,1,0},{1,0,0},{64,43,22},{75,51,26},{69,47,24},{71,49,24},{56,37,19},{92,61,28},{204,136,57},{207,139,60},{214,146,65},{220,155,73},{230,184,109},{221,173,99},{191,128,55},{186,124,55},{184,124,59},{57,38,18},{1,0,0},{49,33,17},{77,52,27},{132,91,45},{189,134,68},{182,129,68},{190,137,72},{144,103,54},{120,84,43},{99,67,35},{45,30,16},{8,3,0},{106,59,12},{91,52,14},{7,7,9},{3,2,4},{0,0,0},{45,63,33},{152,212,111},{83,144,73},{51,119,59},{58,128,63},{60,132,65},{63,137,68},{63,138,69},{63,128,67},{65,127,67},{43,96,52},{33,76,39},{24,57,28},{16,39,22},{7,24,12},{4,21,9},{6,11,10},{3,0,5},{8,6,11},{18,17,22},{37,37,42},{48,50,53},{36,41,46},{40,47,54},{46,53,61},{48,55,63},{30,35,40},{17,19,24},{7,16,11},{17,44,23},{48,110,56},{48,110,56},{46,112,57},{49,93,47},{10,13,4},{102,87,32},{239,188,64},{229,183,59},{240,202,69},{232,186,62},{124,78,19},{35,20,4},{1,1,0},{9,8,10},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12}},
  {{8,9,12},{8,10,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{5,6,7},{4,4,6},{0,0,0},{3,3,1},{115,97,61},{113,89,52},{112,81,43},{52,37,19},{0,0,0},{4,4,5},{9,10,12},{8,9,11},{8,8,12},{9,9,12},{9,9,12},{10,10,13},{9,10,13},{9,10,13},{5,5,7},{4,5,6},{0,0,1},{0,0,0},{58,45,26},{117,93,55},{109,88,54},{135,111,70},{244,200,127},{248,203,129},{234,191,121},{226,184,116},{232,191,121},{219,176,107},{205,159,93},{201,155,92},{184,134,75},{196,150,86},{214,169,102},{195,147,85},{184,135,76},{187,139,79},{186,138,78},{185,138,78},{185,138,78},{185,137,78},{186,138,79},{185,138,79},{186,138,79},{185,138,79},{185,138,79},{185,138,78},{185,138,78},{185,137,78},{186,137,78},{185,137,78},{188,140,79},{181,134,76},{111,80,45},{97,69,39},{78,54,30},{71,49,26},{39,27,14},{37,24,12},{60,39,18},{149,101,46},{162,110,52},{175,120,56},{216,151,72},{168,117,56},{39,24,10},{36,24,11},{64,45,25},{43,30,16},{8,5,2},{26,16,8},{62,41,20},{69,45,22},{38,25,12},{24,16,7},{0,0,0},{17,12,6},{102,75,41},{119,85,44},{136,95,49},{143,101,54},{183,132,70},{148,105,55},{102,69,35},{43,29,15},{0,0,0},{24,15,7},{34,23,11},{83,58,31},{92,63,35},{70,48,24},{64,43,22},{133,92,45},{149,102,50},{143,97,45},{149,101,47},{156,107,51},{155,107,52},{206,151,77},{210,152,75},{204,140,64},{167,113,52},{79,52,25},{26,17,8},{0,0,0},{40,26,12},{66,43,20},{86,59,29},{121,85,44},{144,101,53},{159,112,59},{170,121,64},{162,116,61},{110,76,39},{46,31,18},{21,13,0},{242,150,27},{204,128,22},{0,0,0},{28,41,20},{88,126,65},{92,140,72},{92,159,80},{53,121,59},{57,128,63},{50,108,57},{37,76,45},{34,75,41},{31,69,37},{57,111,58},{74,141,72},{58,124,64},{60,135,67},{67,138,70},{72,134,72},{54,113,60},{41,97,51},{23,56,30},{14,39,20},{15,41,22},{10,27,15},{9,24,16},{3,8,7},{5,4,8},{12,13,18},{23,24,30},{25,26,33},{18,19,24},{10,13,13},{19,52,30},{32,80,43},{54,123,60},{43,101,51},{21,63,36},{18,43,24},{101,83,29},{184,154,54},{219,167,58},{214,157,51},{203,125,25},{137,84,16},{2,2,1},{0,0,1},{5,5,6},{8,8,11},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12}},
  {{8,9,12},{8,9,12},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{8,10,11},{9,9,12},{9,9,12},{8,9,11},{5,5,6},{5,5,6},{0,0,0},{17,13,6},{147,121,76},{166,133,81},{229,174,100},{195,146,81},{81,59,32},{44,33,21},{7,8,9},{8,8,10},{8,9,11},{9,9,12},{9,9,12},{9,9,12},{6,7,9},{2,2,3},{1,2,3},{3,3,4},{4,4,2},{0,0,0},{88,72,43},{170,138,86},{204,166,103},{245,198,123},{243,198,124},{244,198,125},{228,187,119},{221,178,110},{215,168,98},{207,160,93},{200,154,92},{209,164,101},{215,170,103},{199,151,86},{183,134,74},{184,135,76},{181,132,73},{184,136,76},{185,138,78},{185,137,77},{185,137,78},{185,137,78},{185,137,78},{185,138,78},{185,138,78},{185,138,79},{184,138,78},{185,137,79},{185,138,78},{185,138,78},{185,138,79},{185,137,79},{185,137,78},{184,137,78},{184,136,77},{180,133,75},{155,111,62},{141,102,57},{81,56,31},{74,51,28},{87,60,32},{49,33,18},{0,0,0},{37,25,12},{160,110,50},{217,151,70},{197,137,64},{203,142,67},{154,107,50},{142,100,45},{80,56,28},{70,48,26},{59,40,21},{20,13,6},{17,11,6},{18,11,6},{19,12,6},{32,21,10},{73,49,22},{49,33,14},{0,0,0},{11,7,3},{42,30,16},{90,62,31},{172,121,63},{137,97,52},{113,80,44},{64,45,24},{0,0,0},{76,52,27},{86,60,32},{72,49,25},{70,47,24},{117,79,39},{141,95,45},{179,120,54},{187,127,58},{167,115,54},{164,113,53},{166,114,55},{159,109,52},{135,90,42},{134,90,42},{147,100,48},{95,65,31},{0,0,0},{14,8,3},{35,22,9},{63,43,21},{85,58,30},{101,70,35},{128,90,46},{114,80,42},{109,76,40},{104,73,38},{90,63,33},{39,27,14},{13,8,4},{22,20,7},{240,211,81},{209,184,71},{0,0,0},{56,81,42},{165,234,123},{121,185,98},{46,116,57},{57,124,61},{59,133,65},{38,80,45},{13,9,18},{54,55,58},{62,60,65},{35,43,41},{23,43,31},{30,53,36},{22,39,28},{42,82,46},{65,129,67},{58,123,62},{57,128,63},{75,145,73},{84,154,78},{64,128,67},{45,105,56},{40,94,51},{24,64,35},{20,54,27},{15,44,22},{13,38,19},{13,39,21},{8,13,12},{7,15,8},{45,104,54},{53,115,60},{71,143,71},{53,110,55},{8,43,28},{45,50,21},{190,135,37},{241,203,70},{250,227,88},{225,186,64},{191,118,26},{68,42,9},{1,0,0},{9,8,8},{9,10,13},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,8,10},{1,0,0},{0,0,0},{90,64,33},{150,112,61},{237,192,118},{227,183,116},{147,101,51},{95,64,30},{0,0,0},{0,0,2},{7,8,11},{7,8,11},{8,10,12},{5,5,8},{0,0,1},{0,0,1},{5,4,2},{2,2,0},{140,114,70},{198,162,100},{188,154,95},{190,155,98},{218,179,112},{246,201,126},{233,191,120},{226,186,118},{227,186,117},{219,177,109},{195,148,86},{192,144,82},{188,139,77},{185,137,77},{183,135,75},{191,144,83},{198,151,89},{190,142,81},{184,136,76},{185,137,78},{186,138,78},{186,138,79},{186,138,78},{185,138,79},{186,138,79},{186,138,78},{185,137,78},{185,138,78},{185,137,78},{184,138,78},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{185,138,78},{185,138,78},{185,138,78},{185,138,78},{185,137,77},{180,133,75},{164,119,66},{155,112,62},{113,81,45},{105,74,42},{76,52,28},{70,49,26},{62,43,23},{11,7,4},{22,15,6},{75,51,23},{156,108,53},{152,105,52},{172,117,56},{194,137,66},{191,135,68},{179,127,61},{133,93,45},{103,70,36},{146,104,52},{160,115,57},{155,110,54},{145,102,51},{107,74,36},{36,24,10},{5,3,2},{1,1,1},{0,0,0},{47,32,15},{136,97,52},{117,84,46},{114,81,45},{70,48,24},{23,13,4},{66,45,24},{74,51,27},{87,60,31},{90,62,32},{106,73,37},{117,80,39},{164,111,51},{177,121,56},{196,135,61},{203,141,65},{203,140,64},{200,138,64},{183,126,59},{157,107,51},{105,72,35},{76,51,25},{3,2,1},{29,18,8},{57,36,15},{77,52,27},{96,67,38},{125,87,46},{162,114,59},{143,100,52},{133,93,49},{103,73,39},{86,59,30},{6,4,1},{0,0,0},{28,29,17},{244,226,98},{222,215,93},{112,159,86},{104,160,85},{69,136,68},{69,135,69},{58,130,64},{53,118,59},{34,82,44},{25,49,31},{24,23,27},{87,90,89},{94,97,97},{82,82,84},{75,73,77},{70,68,73},{72,70,75},{44,49,50},{18,29,27},{25,36,31},{27,42,32},{32,49,33},{42,84,47},{51,109,56},{54,123,61},{68,134,68},{78,145,75},{69,141,70},{84,156,76},{61,127,65},{50,115,60},{28,71,38},{27,66,37},{56,123,63},{58,128,64},{55,127,65},{47,91,44},{35,26,9},{193,176,75},{241,202,75},{212,162,53},{196,126,29},{156,99,21},{40,22,4},{17,9,2},{1,1,0},{7,7,9},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,13},{9,10,13},{9,10,12},{9,10,12},{10,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,10},{2,1,1},{0,0,0},{124,89,49},{197,144,79},{181,134,76},{181,134,77},{179,130,72},{151,109,58},{111,78,42},{47,33,17},{8,6,4},{9,6,4},{1,0,1},{8,6,3},{15,11,5},{69,51,27},{190,147,87},{194,157,99},{227,185,116},{241,196,122},{237,193,121},{236,191,119},{229,186,115},{224,182,114},{221,178,110},{218,172,104},{197,150,88},{193,147,86},{213,167,100},{201,154,91},{185,137,78},{186,138,79},{186,138,78},{184,135,76},{182,134,75},{184,136,76},{186,138,78},{184,136,76},{183,135,76},{161,117,66},{136,98,56},{165,121,69},{189,140,80},{185,137,78},{186,137,78},{185,138,78},{185,138,78},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{186,137,79},{185,138,79},{186,138,78},{185,137,77},{183,136,76},{185,137,77},{184,136,77},{155,112,60},{148,106,57},{150,108,60},{143,103,58},{91,64,35},{81,57,31},{76,52,28},{69,47,25},{58,39,21},{24,15,9},{22,14,7},{23,15,7},{40,27,13},{134,93,47},{147,103,52},{144,101,50},{146,101,50},{158,109,53},{136,95,48},{136,96,50},{121,85,43},{39,27,12},{12,8,4},{7,4,2},{49,32,15},{62,42,21},{74,51,28},{89,63,34},{117,84,47},{126,90,49},{151,108,59},{127,88,47},{87,59,30},{22,14,7},{20,13,5},{111,76,38},{131,90,44},{167,113,53},{167,114,55},{129,89,44},{124,84,41},{124,86,43},{121,84,43},{170,116,55},{180,121,57},{156,107,53},{127,86,42},{22,14,6},{15,10,4},{1,1,1},{29,18,8},{57,37,16},{68,46,23},{86,60,30},{97,68,35},{111,78,44},{114,80,45},{119,84,47},{72,49,26},{16,10,5},{3,3,1},{0,0,4},{30,25,14},{224,162,42},{220,184,59},{143,205,109},{113,175,94},{47,117,57},{54,121,60},{59,128,63},{45,99,53},{11,21,20},{48,53,52},{94,94,93},{68,71,75},{46,51,58},{49,54,61},{50,56,63},{53,59,66},{51,58,64},{62,65,69},{75,75,78},{71,72,76},{69,68,73},{34,33,39},{24,26,31},{28,37,34},{29,41,35},{29,46,34},{29,51,34},{45,89,50},{63,126,66},{55,116,60},{55,121,61},{53,117,60},{52,115,59},{57,124,63},{52,113,58},{18,57,34},{45,56,24},{97,53,9},{204,153,50},{230,187,65},{226,179,58},{245,182,51},{144,107,26},{0,0,0},{3,4,6},{8,9,11},{8,9,11},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,10,12},{8,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,13},{8,9,11},{1,1,1},{0,0,1},{36,26,14},{71,51,28},{129,92,51},{146,105,58},{182,131,71},{183,132,72},{180,129,70},{152,109,59},{123,86,47},{127,90,49},{57,37,17},{106,82,48},{219,178,109},{216,174,106},{237,192,119},{235,191,118},{228,185,116},{229,187,119},{219,176,109},{190,141,80},{192,144,82},{191,144,82},{188,139,79},{186,138,78},{185,137,78},{185,138,78},{190,143,83},{189,142,81},{186,138,78},{185,137,78},{185,137,77},{185,137,77},{186,138,78},{183,135,76},{184,137,78},{166,122,68},{139,100,55},{133,96,54},{136,99,55},{179,131,74},{186,137,78},{185,137,77},{185,137,78},{185,137,78},{185,137,77},{185,137,77},{185,137,77},{185,137,78},{185,138,78},{185,137,78},{184,137,77},{186,138,78},{154,112,62},{144,103,57},{179,132,74},{184,135,75},{180,131,73},{177,129,72},{149,107,60},{140,100,57},{121,86,48},{106,74,41},{73,50,27},{73,50,27},{75,51,27},{69,47,24},{54,37,19},{57,38,19},{15,8,4},{13,9,5},{13,9,4},{11,8,4},{15,10,5},{23,15,7},{15,10,5},{7,5,2},{4,3,1},{11,7,4},{59,39,20},{65,45,23},{81,56,31},{105,74,41},{136,98,55},{147,107,60},{179,132,73},{180,132,75},{188,138,77},{162,117,64},{132,93,51},{80,56,30},{72,49,26},{27,18,9},{76,51,23},{189,130,60},{184,127,58},{181,124,58},{174,119,57},{160,109,52},{151,102,51},{117,80,40},{107,72,36},{29,19,10},{11,7,3},{0,0,0},{10,5,2},{39,23,9},{56,38,17},{83,56,31},{103,73,34},{222,184,53},{156,126,39},{63,41,22},{70,49,24},{74,50,27},{26,17,10},{0,0,0},{26,14,7},{15,10,6},{3,4,2},{57,65,25},{133,186,87},{66,135,68},{61,128,64},{56,123,61},{55,121,61},{57,128,63},{42,86,49},{12,10,17},{50,54,56},{93,98,101},{57,63,69},{37,44,52},{54,59,64},{60,64,69},{46,52,60},{40,46,55},{46,52,59},{48,54,61},{50,56,63},{50,57,63},{57,63,66},{65,69,73},{73,74,78},{75,74,78},{55,57,63},{36,41,51},{29,35,38},{16,21,22},{16,29,19},{53,117,59},{57,126,63},{55,123,61},{56,125,63},{56,110,56},{21,13,2},{101,86,33},{237,214,87},{232,195,71},{227,174,52},{190,141,43},{141,86,20},{60,38,9},{1,0,0},{7,6,7},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12}},
  {{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{7,8,10},{7,8,10},{0,0,0},{0,0,0},{78,55,30},{104,74,41},{135,97,53},{138,99,55},{143,102,56},{99,70,38},{78,53,27},{89,61,32},{191,153,92},{226,184,116},{232,189,119},{229,185,116},{224,182,113},{197,150,87},{188,140,79},{192,145,83},{189,141,80},{184,135,76},{185,136,77},{185,136,76},{185,137,77},{185,137,78},{186,138,78},{186,138,79},{185,136,78},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{184,136,78},{186,138,78},{166,122,69},{137,99,54},{138,100,55},{131,94,53},{157,114,64},{184,135,76},{185,136,77},{184,136,76},{184,136,77},{184,136,77},{184,136,77},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{184,136,77},{183,136,77},{184,136,77},{187,138,78},{150,109,61},{134,96,52},{146,104,57},{151,108,58},{185,136,77},{180,132,75},{125,90,50},{121,86,47},{120,85,47},{111,79,44},{109,77,43},{91,63,34},{75,51,27},{74,50,26},{72,49,25},{73,49,25},{66,45,23},{57,38,20},{57,38,20},{60,41,20},{53,34,16},{45,28,13},{46,29,13},{50,32,14},{65,44,23},{77,52,28},{104,72,40},{119,84,45},{138,98,53},{149,108,60},{184,135,77},{182,135,77},{187,139,78},{170,125,70},{169,124,70},{182,134,74},{187,137,76},{161,118,65},{154,111,63},{78,54,28},{52,35,17},{36,25,12},{35,24,11},{110,75,36},{119,82,42},{116,79,39},{126,87,42},{50,34,16},{9,6,3},{16,11,6},{41,26,11},{1,0,0},{23,14,6},{57,36,14},{68,45,22},{82,56,30},{87,61,31},{103,74,34},{167,133,41},{234,203,58},{100,81,25},{0,0,3},{14,7,3},{53,32,5},{206,123,25},{108,60,12},{0,7,6},{104,171,86},{107,183,93},{51,122,59},{53,123,60},{55,126,62},{50,115,58},{29,71,39},{31,49,39},{61,65,72},{90,87,81},{88,77,64},{51,53,55},{38,44,53},{70,73,74},{84,85,84},{54,58,64},{40,47,55},{42,49,56},{42,48,56},{42,48,56},{42,48,56},{42,49,57},{42,49,57},{46,52,60},{48,54,60},{45,51,58},{45,51,59},{31,35,41},{15,15,20},{10,17,13},{28,68,40},{52,115,60},{58,128,64},{29,78,44},{31,60,34},{51,41,14},{109,79,21},{202,136,35},{199,139,37},{234,184,59},{166,128,39},{14,5,0},{9,6,4},{6,6,8},{8,8,10},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12}},
  {{8,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{8,9,12},{8,9,11},{2,2,3},{11,7,4},{71,50,27},{77,54,29},{80,57,31},{72,50,27},{52,34,16},{56,38,19},{156,117,67},{192,145,83},{224,181,113},{216,171,104},{185,136,76},{188,140,80},{189,141,80},{186,137,77},{184,135,76},{184,135,76},{184,135,76},{185,137,77},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{185,137,78},{185,137,77},{185,137,77},{189,141,80},{167,123,70},{135,96,54},{138,100,56},{134,96,54},{164,120,67},{188,139,78},{186,138,79},{190,142,81},{185,138,78},{184,137,77},{184,137,78},{185,137,78},{185,138,79},{185,138,79},{184,137,78},{185,138,78},{185,138,78},{181,134,76},{180,133,75},{147,106,59},{133,94,51},{134,96,52},{136,98,53},{171,125,70},{163,119,67},{125,90,50},{118,85,47},{71,49,26},{73,50,26},{77,53,29},{97,68,37},{113,79,44},{84,58,31},{68,46,23},{71,48,25},{71,48,25},{73,50,26},{71,48,24},{68,46,24},{50,31,13},{41,24,7},{79,54,28},{94,66,36},{121,86,46},{126,90,49},{141,101,56},{156,113,62},{184,136,76},{183,135,77},{183,135,76},{173,127,70},{171,124,68},{114,82,46},{21,16,10},{107,79,44},{182,134,74},{178,131,72},{179,131,73},{156,111,60},{137,98,54},{91,64,35},{74,51,27},{17,12,6},{18,12,6},{17,11,6},{11,7,3},{7,4,2},{31,22,11},{83,58,32},{66,46,25},{1,0,0},{27,17,8},{73,48,26},{69,46,24},{71,48,24},{69,47,22},{46,25,12},{136,109,40},{255,252,123},{134,121,50},{29,23,0},{147,81,14},{202,122,29},{255,209,60},{145,119,33},{13,29,15},{102,174,85},{93,168,82},{59,127,62},{58,125,62},{60,131,65},{44,100,53},{1,5,17},{41,40,39},{86,88,85},{117,97,66},{194,134,50},{92,75,55},{35,44,56},{49,53,59},{45,50,58},{39,45,53},{40,46,54},{42,47,55},{41,47,55},{42,48,56},{44,50,57},{44,50,58},{44,50,58},{42,49,57},{42,48,56},{42,48,56},{30,35,42},{14,16,20},{3,5,3},{28,69,37},{35,85,45},{52,115,59},{60,126,63},{11,42,25},{65,71,30},{252,221,80},{247,210,73},{235,190,63},{227,172,55},{172,104,24},{89,50,11},{0,0,0},{4,5,6},{10,11,14},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,9,12},{9,9,12},{9,9,12}},
  {{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{8,8,10},{8,8,10},{6,5,4},{6,4,3},{5,3,1},{15,10,4},{29,19,8},{158,122,70},{230,180,107},{217,172,105},{192,145,84},{187,139,79},{185,136,76},{185,136,76},{185,136,76},{186,137,77},{186,138,78},{185,137,78},{184,136,77},{184,136,77},{184,136,77},{185,137,78},{184,136,77},{183,136,77},{184,136,78},{184,137,78},{185,137,78},{185,137,78},{184,137,78},{184,137,78},{185,137,78},{181,135,76},{181,134,76},{156,115,64},{130,94,53},{130,94,53},{133,95,53},{162,118,66},{189,140,79},{171,125,70},{156,112,61},{180,133,74},{186,139,79},{185,137,78},{184,137,77},{184,136,77},{187,139,79},{190,142,81},{183,138,79},{180,134,76},{149,108,61},{130,92,52},{133,95,52},{133,96,52},{134,97,54},{134,97,54},{135,97,53},{131,94,52},{135,97,55},{128,92,51},{13,9,5},{39,26,14},{83,56,30},{93,65,35},{109,76,42},{89,61,33},{71,47,24},{73,49,25},{72,49,26},{73,49,26},{53,33,14},{22,13,4},{55,37,18},{81,56,29},{115,82,45},{134,97,54},{148,107,59},{158,115,63},{184,136,76},{184,136,76},{185,136,76},{185,136,76},{188,139,78},{175,128,71},{164,118,66},{115,80,41},{46,26,6},{13,4,0},{11,8,3},{169,123,68},{202,148,82},{191,141,78},{190,143,82},{158,115,63},{152,109,60},{116,83,45},{112,80,44},{95,67,35},{84,58,30},{91,64,33},{93,65,35},{92,65,36},{69,48,26},{0,0,0},{30,20,9},{89,61,32},{87,59,31},{84,57,31},{62,43,22},{0,0,0},{46,43,24},{248,220,113},{248,220,116},{244,218,110},{220,151,41},{214,146,36},{254,232,122},{186,207,112},{96,171,84},{69,136,68},{58,128,64},{44,123,67},{43,122,63},{40,120,57},{48,104,48},{53,50,21},{127,111,41},{176,150,54},{11,11,12},{10,11,20},{28,30,37},{37,40,48},{51,56,60},{52,57,61},{52,58,64},{57,62,68},{48,54,60},{49,55,62},{47,52,60},{42,48,56},{42,48,56},{42,49,56},{43,49,56},{47,54,62},{37,42,49},{13,14,18},{8,15,12},{13,40,22},{47,106,54},{57,130,63},{40,98,51},{35,83,45},{32,50,23},{57,63,25},{121,105,36},{141,115,37},{193,144,43},{210,152,44},{116,78,19},{5,3,1},{6,5,4},{6,6,8},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12}},
  {{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{8,9,11},{6,7,9},{9,9,10},{0,0,0},{60,47,27},{215,169,99},{204,158,94},{189,140,78},{187,139,78},{186,138,78},{186,138,79},{187,139,79},{186,138,78},{186,138,79},{186,138,78},{185,137,79},{185,138,79},{185,138,78},{185,137,79},{184,137,78},{183,135,77},{186,137,78},{188,140,79},{185,138,78},{184,137,78},{184,137,78},{184,137,78},{183,137,78},{185,138,79},{191,143,82},{160,118,67},{136,97,54},{124,89,50},{90,64,37},{95,68,39},{135,97,54},{163,119,67},{185,136,76},{174,130,73},{171,129,77},{184,137,79},{184,136,76},{188,139,79},{189,141,80},{191,142,81},{171,126,71},{161,118,67},{144,104,59},{135,97,54},{138,99,54},{138,98,55},{135,97,54},{133,96,54},{116,84,47},{113,81,45},{116,83,47},{118,85,48},{92,66,36},{68,47,26},{2,1,1},{39,27,14},{82,56,30},{75,51,27},{76,51,27},{75,51,27},{74,50,27},{73,49,26},{65,42,20},{61,40,18},{18,11,5},{0,0,0},{90,64,34},{144,104,57},{146,105,58},{151,109,61},{181,134,75},{186,138,77},{185,136,75},{185,136,76},{186,137,77},{179,132,74},{169,123,67},{148,107,60},{103,72,38},{131,107,83},{161,149,137},{128,121,115},{2,3,4},{54,39,21},{80,59,32},{205,162,97},{220,172,102},{185,136,74},{184,135,74},{148,106,57},{137,97,51},{137,98,53},{140,100,54},{129,92,50},{120,85,47},{102,72,39},{84,58,31},{3,0,1},{9,2,2},{28,15,8},{12,3,2},{0,0,0},{34,13,0},{87,40,6},{126,92,30},{250,216,69},{253,239,194},{255,255,255},{250,222,116},{247,219,102},{254,247,212},{218,214,123},{165,186,76},{61,131,68},{60,127,58},{141,150,35},{145,160,55},{139,173,100},{177,185,87},{255,223,58},{175,157,50},{19,64,34},{20,47,24},{10,30,17},{8,21,12},{6,16,10},{6,8,10},{12,11,16},{20,20,25},{22,23,28},{39,41,46},{51,55,59},{47,52,59},{47,54,62},{45,51,59},{44,51,58},{43,50,58},{38,44,51},{17,18,22},{7,3,6},{19,46,26},{28,76,41},{49,109,56},{57,127,63},{30,76,40},{23,66,35},{22,53,28},{18,47,26},{4,33,21},{12,37,20},{41,56,24},{48,55,22},{24,15,2},{1,1,4},{10,10,13},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{11,11,13},{12,12,12},{12,11,13},{9,10,13},{9,9,12},{9,10,13},{9,9,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,9,12},{9,9,12}},
  {{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,11},{8,9,12},{8,9,12},{9,9,11},{8,9,12},{8,8,11},{3,2,2},{2,1,1},{57,40,21},{135,101,58},{216,169,103},{197,150,88},{186,138,77},{187,139,79},{187,139,79},{186,138,79},{186,138,79},{185,138,79},{185,138,79},{186,138,79},{185,138,79},{185,138,79},{186,139,80},{185,137,79},{185,138,79},{189,140,80},{172,127,72},{156,114,65},{181,135,76},{190,142,81},{189,141,80},{188,141,80},{190,142,81},{171,126,71},{156,113,65},{143,104,59},{132,95,54},{112,80,46},{71,51,28},{92,65,36},{139,98,54},{163,119,66},{187,137,76},{213,166,99},{233,187,116},{193,144,83},{181,132,73},{159,117,66},{155,113,65},{153,112,64},{135,97,55},{128,92,52},{129,93,53},{130,93,52},{116,82,45},{110,78,43},{110,79,45},{109,79,45},{104,74,42},{100,72,40},{86,60,34},{82,57,31},{4,3,2},{0,0,0},{57,38,19},{70,47,25},{75,51,27},{76,51,27},{77,52,28},{73,49,26},{68,46,23},{67,45,24},{59,38,18},{49,30,12},{11,6,2},{1,0,0},{90,64,34},{133,96,53},{162,116,64},{179,129,71},{181,133,74},{184,135,75},{184,135,75},{183,136,76},{187,139,78},{172,127,71},{133,94,51},{122,88,50},{76,51,24},{163,152,142},{255,255,255},{185,185,186},{6,6,5},{0,0,0},{5,2,0},{188,142,76},{212,160,89},{185,136,74},{185,137,75},{144,103,55},{130,91,48},{133,94,49},{131,93,50},{126,89,48},{125,89,47},{99,68,37},{70,48,25},{127,84,18},{158,120,37},{138,132,62},{141,129,58},{140,128,67},{186,145,50},{242,166,26},{243,189,44},{248,206,44},{250,234,182},{254,255,255},{253,247,220},{253,243,204},{251,226,119},{252,211,52},{250,208,56},{177,180,52},{185,189,83},{255,232,177},{255,232,154},{255,241,95},{235,211,85},{142,153,54},{106,136,57},{39,104,57},{59,122,63},{73,137,70},{47,103,54},{31,80,45},{18,47,26},{8,27,15},{7,28,14},{8,29,15},{7,15,12},{6,3,6},{13,13,16},{20,21,26},{28,31,38},{34,37,44},{38,44,52},{27,30,36},{4,13,7},{6,22,12},{29,69,36},{51,114,59},{56,125,61},{59,132,64},{38,92,48},{30,78,41},{10,27,13},{4,12,6},{0,0,0},{3,3,1},{11,38,21},{9,35,20},{0,0,0},{3,4,4},{8,10,12},{8,9,11},{8,9,12},{11,11,12},{12,12,13},{11,12,13},{0,3,11},{0,0,10},{0,0,10},{6,7,11},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,13},{9,10,12},{9,9,12},{9,10,13},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{8,8,11},{5,4,3},{2,1,1},{138,106,62},{216,164,96},{180,131,72},{185,136,76},{186,137,78},{185,137,78},{186,138,79},{185,138,79},{186,138,79},{186,138,79},{185,137,79},{185,138,79},{185,138,78},{185,137,78},{184,137,78},{191,142,81},{177,131,75},{154,112,63},{139,101,56},{129,92,51},{146,107,59},{150,110,61},{151,110,61},{150,109,61},{150,110,61},{140,101,56},{128,91,50},{129,92,52},{134,97,55},{114,81,45},{64,44,22},{83,59,31},{145,104,58},{148,107,59},{153,111,61},{185,138,77},{199,149,85},{186,137,77},{182,134,75},{166,122,68},{162,118,66},{161,118,66},{165,121,68},{169,124,70},{168,123,69},{168,122,68},{130,92,51},{107,75,42},{87,60,34},{83,57,31},{44,29,15},{21,14,7},{9,5,2},{11,6,2},{47,32,18},{60,41,21},{77,53,28},{77,52,28},{75,51,27},{76,52,28},{78,54,29},{71,48,26},{60,39,20},{60,40,20},{53,34,15},{53,32,11},{18,9,2},{0,0,0},{24,17,9},{41,29,16},{136,98,55},{163,118,66},{182,135,76},{185,137,77},{185,137,77},{185,137,77},{185,137,77},{180,133,75},{174,128,71},{146,107,62},{76,50,23},{148,134,119},{255,255,255},{130,130,130},{0,0,0},{6,5,4},{12,7,4},{60,43,20},{108,78,41},{196,143,78},{189,139,76},{115,82,45},{98,68,37},{128,90,49},{129,91,50},{126,89,48},{115,81,45},{84,59,32},{65,44,23},{77,52,11},{162,113,29},{255,183,55},{255,215,87},{255,252,109},{255,245,159},{250,244,204},{251,242,196},{252,239,189},{253,238,183},{253,235,169},{252,248,241},{252,252,252},{253,243,197},{251,244,203},{251,245,204},{255,250,210},{255,245,199},{255,244,148},{212,199,111},{95,111,37},{72,92,36},{5,37,29},{21,59,36},{34,87,44},{49,109,55},{75,148,74},{82,155,78},{82,154,80},{69,138,73},{69,135,72},{45,100,55},{40,96,51},{26,69,35},{14,42,24},{13,37,20},{9,34,17},{9,19,15},{7,7,10},{8,10,13},{6,4,7},{16,43,22},{31,81,46},{43,100,52},{59,131,65},{41,98,52},{32,81,45},{26,44,20},{19,30,12},{32,68,34},{36,83,42},{26,80,41},{30,79,41},{14,35,18},{0,0,0},{7,7,8},{7,7,9},{8,9,12},{9,9,12},{6,8,12},{0,1,11},{0,0,10},{0,0,8},{121,82,22},{175,117,30},{167,111,29},{37,27,15},{2,6,11},{10,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12}},
  {{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{7,8,10},{7,7,8},{0,0,0},{0,0,0},{133,102,58},{203,153,88},{183,135,75},{186,138,77},{186,137,78},{186,138,78},{185,138,78},{185,138,79},{186,138,79},{186,138,79},{186,138,79},{186,138,79},{185,138,78},{187,139,79},{183,136,77},{157,115,66},{144,105,60},{132,94,52},{129,92,52},{122,88,51},{127,91,50},{129,92,51},{127,91,51},{127,91,51},{127,91,50},{129,92,51},{132,95,52},{132,94,52},{138,100,56},{111,79,44},{56,37,18},{69,48,25},{111,80,46},{122,87,49},{131,93,51},{148,107,59},{153,111,62},{180,132,73},{187,138,77},{186,137,77},{187,138,78},{187,138,78},{186,138,78},{185,137,77},{186,137,78},{186,138,77},{174,128,72},{172,127,73},{187,146,89},{192,153,94},{162,131,80},{143,114,68},{41,33,20},{19,15,9},{17,10,4},{23,13,6},{67,45,24},{79,55,29},{82,56,31},{73,50,28},{66,45,24},{66,44,23},{64,43,21},{65,43,21},{45,26,8},{42,24,6},{31,18,5},{24,13,3},{1,0,0},{0,0,0},{75,53,30},{96,70,41},{170,126,71},{189,140,79},{185,137,77},{185,137,77},{186,137,77},{185,138,78},{192,142,81},{169,124,70},{124,88,48},{118,92,64},{114,103,91},{126,122,118},{130,132,134},{36,37,39},{0,0,0},{0,0,0},{8,5,2},{128,92,49},{131,94,51},{99,70,39},{103,73,41},{134,96,53},{134,96,53},{107,75,41},{100,70,38},{79,54,27},{53,35,16},{0,0,0},{17,6,0},{62,26,4},{127,80,19},{202,132,24},{223,180,79},{253,232,132},{252,242,206},{255,255,255},{254,250,238},{253,242,204},{251,248,238},{254,253,251},{254,253,248},{254,252,243},{251,246,231},{255,227,143},{230,202,110},{102,119,38},{84,97,45},{44,65,69},{53,65,66},{65,60,65},{56,61,59},{36,50,43},{31,46,38},{19,40,28},{38,70,40},{48,86,47},{60,116,60},{70,140,71},{65,131,68},{68,136,69},{66,133,68},{82,151,77},{59,121,63},{53,117,60},{41,92,48},{39,88,45},{31,72,38},{14,39,23},{35,79,43},{53,118,61},{53,121,60},{58,133,66},{42,68,32},{29,27,12},{129,102,34},{150,113,38},{63,51,19},{54,52,21},{41,54,25},{27,46,21},{9,25,13},{3,3,4},{9,10,13},{9,10,12},{9,10,11},{6,8,11},{18,15,13},{70,47,18},{86,65,25},{182,155,70},{250,196,70},{231,159,43},{214,139,35},{45,33,15},{1,4,11},{10,11,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{8,9,11},{8,9,12},{1,1,2},{1,0,0},{55,39,21},{81,57,31},{156,111,59},{169,123,68},{187,138,78},{186,137,78},{186,138,78},{186,138,79},{186,138,79},{186,137,79},{185,137,78},{186,138,79},{186,138,78},{185,138,78},{185,137,78},{175,129,72},{168,122,68},{134,96,54},{133,96,53},{139,101,57},{114,82,46},{93,66,38},{127,91,51},{138,99,56},{135,98,55},{136,98,55},{136,98,55},{133,96,54},{131,94,53},{119,85,47},{108,77,43},{97,69,39},{75,53,29},{37,26,14},{0,0,0},{84,60,32},{150,109,61},{128,92,51},{129,92,51},{153,111,62},{165,120,67},{187,138,77},{189,139,78},{188,139,78},{187,138,78},{187,138,78},{184,136,76},{183,135,77},{187,139,79},{187,139,78},{210,163,97},{221,176,109},{239,194,122},{244,198,123},{227,186,117},{214,176,112},{104,84,53},{81,65,39},{0,0,0},{25,15,6},{71,48,24},{73,49,25},{67,44,23},{64,43,22},{60,38,18},{51,31,13},{38,22,6},{36,20,5},{40,24,7},{47,27,7},{19,11,4},{2,2,2},{0,0,0},{7,5,2},{157,116,64},{190,141,79},{184,137,77},{186,138,78},{186,139,79},{185,138,78},{186,137,77},{176,129,72},{172,127,73},{147,106,57},{100,65,27},{74,53,28},{47,37,27},{52,37,22},{57,39,20},{106,74,38},{89,65,36},{102,72,40},{101,71,40},{128,91,51},{142,102,56},{122,86,47},{113,80,43},{69,48,24},{45,31,16},{22,14,7},{13,8,4},{0,0,0},{32,27,8},{104,88,24},{155,125,51},{214,162,71},{233,202,123},{255,240,159},{251,233,161},{251,234,168},{253,248,230},{254,255,255},{255,255,255},{254,254,255},{251,249,230},{252,228,138},{243,201,46},{172,167,42},{124,128,32},{23,48,45},{50,67,66},{89,88,89},{70,73,77},{64,70,75},{68,72,76},{71,73,76},{66,67,71},{53,52,57},{47,45,52},{49,45,54},{28,35,34},{13,29,22},{31,65,39},{31,69,41},{46,85,47},{67,113,61},{57,120,63},{60,133,66},{61,133,67},{70,144,72},{59,125,65},{42,99,53},{49,111,57},{57,128,65},{50,116,58},{44,108,55},{33,38,14},{45,14,0},{200,158,54},{236,190,68},{233,198,76},{213,177,64},{139,78,16},{76,37,5},{0,0,0},{5,5,5},{9,9,12},{8,9,11},{10,10,12},{3,6,11},{34,25,13},{188,120,23},{202,147,47},{201,144,47},{185,118,26},{42,29,12},{1,3,10},{10,10,11},{9,9,11},{9,9,12},{8,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,13},{10,10,13},{4,3,3},{2,1,1},{121,85,47},{169,121,66},{190,141,79},{190,141,80},{186,138,78},{186,138,78},{185,138,78},{186,137,78},{186,138,78},{185,138,79},{186,138,79},{186,138,79},{185,137,78},{187,139,79},{190,141,81},{158,115,63},{145,104,58},{139,100,56},{129,93,53},{129,93,52},{80,57,31},{42,29,15},{101,72,40},{109,78,44},{111,79,44},{112,80,45},{110,79,45},{122,88,50},{134,97,55},{121,87,48},{107,76,43},{97,68,39},{93,65,37},{44,30,17},{0,0,0},{51,35,17},{106,75,41},{144,104,58},{145,104,58},{130,93,53},{132,94,53},{159,116,65},{160,117,65},{160,117,66},{158,116,64},{158,116,64},{183,136,77},{190,142,80},{187,139,78},{187,139,78},{183,134,75},{179,132,73},{197,152,89},{205,160,96},{209,163,97},{213,169,103},{248,203,129},{240,197,123},{130,107,67},{61,47,28},{0,0,0},{26,16,6},{43,28,13},{51,33,14},{45,27,9},{36,20,4},{37,22,6},{39,22,6},{26,15,4},{22,12,3},{7,4,1},{0,0,0},{0,0,0},{8,6,2},{158,117,65},{190,141,79},{183,136,76},{185,137,77},{185,137,78},{185,137,77},{185,137,77},{185,137,77},{189,140,80},{171,126,71},{149,108,61},{133,94,51},{105,72,37},{150,108,59},{164,118,66},{195,143,80},{192,141,79},{140,101,55},{141,101,55},{131,93,51},{129,92,51},{67,47,26},{43,29,15},{18,12,5},{1,0,0},{60,33,6},{90,58,14},{138,99,25},{194,155,47},{255,245,74},{255,226,85},{255,227,103},{255,222,132},{244,214,146},{247,227,172},{248,234,179},{252,248,236},{254,255,255},{251,242,200},{251,239,176},{255,247,181},{255,240,189},{242,228,174},{155,172,66},{107,127,41},{51,56,72},{73,76,83},{61,66,68},{38,45,53},{56,60,64},{40,46,56},{18,27,48},{42,49,60},{71,76,78},{69,74,77},{73,78,81},{66,69,74},{55,56,61},{58,58,63},{57,56,61},{33,33,41},{9,6,18},{26,48,36},{28,61,39},{30,62,33},{39,88,47},{54,119,63},{58,127,64},{65,136,68},{78,154,77},{47,103,54},{11,51,29},{96,99,40},{199,165,56},{223,173,55},{217,168,52},{208,143,40},{181,117,28},{41,24,5},{16,10,3},{4,5,5},{6,6,8},{8,9,12},{8,9,12},{8,10,12},{9,10,12},{7,8,11},{1,4,10},{1,3,8},{0,2,8},{3,5,10},{7,8,11},{8,9,12},{8,9,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12}},
  {{8,9,12},{8,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,11},{9,9,12},{9,9,12},{9,9,12},{8,10,12},{8,9,12},{8,9,11},{8,9,12},{9,10,12},{11,11,14},{11,12,14},{7,7,8},{5,5,5},{0,0,0},{0,0,0},{126,89,49},{154,111,62},{168,123,69},{174,127,71},{185,137,78},{185,137,77},{185,137,77},{185,137,78},{185,137,78},{185,138,79},{185,137,79},{186,138,79},{191,143,82},{170,125,70},{156,114,63},{140,101,57},{134,97,54},{145,105,59},{116,84,48},{42,29,16},{48,33,18},{60,41,22},{88,60,33},{88,61,34},{90,63,35},{86,60,33},{82,57,32},{93,66,36},{101,72,40},{99,70,39},{105,74,42},{98,69,38},{82,57,32},{61,42,24},{46,32,18},{12,8,4},{0,0,0},{64,45,26},{84,61,34},{124,89,50},{120,87,49},{136,98,55},{141,101,56},{133,96,54},{135,97,54},{137,99,54},{150,109,61},{154,112,63},{157,115,64},{155,113,62},{177,131,74},{190,141,79},{185,136,76},{186,137,76},{181,132,73},{181,133,73},{199,153,89},{205,161,97},{252,206,130},{204,167,107},{139,113,69},{47,39,23},{3,1,0},{27,15,3},{38,22,5},{40,23,6},{36,20,5},{21,12,4},{5,2,1},{0,0,0},{0,0,0},{2,1,0},{0,0,0},{7,5,2},{154,114,63},{188,139,78},{182,134,75},{184,136,77},{184,136,77},{184,136,77},{182,135,76},{183,136,77},{185,137,77},{175,127,72},{159,115,63},{166,121,67},{177,131,74},{198,148,84},{196,146,82},{166,120,66},{154,111,60},{120,86,47},{128,91,50},{71,50,27},{45,31,17},{14,9,5},{0,0,0},{1,2,5},{14,11,9},{68,41,17},{78,52,18},{104,77,20},{102,83,33},{94,89,40},{80,61,18},{63,33,1},{166,130,39},{242,216,118},{250,226,154},{255,247,174},{255,240,172},{251,235,167},{255,217,82},{246,202,49},{134,153,55},{215,209,121},{255,248,175},{255,248,188},{241,220,159},{165,132,48},{135,114,63},{43,49,59},{50,54,59},{59,64,71},{103,96,67},{172,158,72},{107,103,64},{30,37,50},{40,45,52},{38,44,52},{44,50,58},{48,54,61},{61,67,71},{65,71,74},{51,57,62},{38,44,50},{25,26,34},{18,17,26},{2,0,1},{10,25,15},{48,109,58},{55,120,61},{53,114,59},{58,120,62},{40,67,32},{4,4,1},{153,119,37},{232,179,57},{228,185,68},{232,195,70},{174,122,34},{138,87,19},{4,2,0},{0,0,2},{10,10,13},{8,9,12},{8,9,12},{12,12,12},{12,13,13},{10,12,13},{8,9,12},{10,10,12},{9,10,12},{9,11,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12}},
  {{8,9,12},{9,9,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{10,10,13},{12,12,14},{8,9,11},{0,0,3},{0,0,3},{0,0,0},{0,0,0},{72,51,27},{88,63,35},{140,101,56},{146,105,59},{145,103,57},{158,114,64},{185,136,76},{184,136,77},{185,137,77},{185,137,78},{188,140,80},{189,141,81},{191,144,83},{182,136,78},{159,116,66},{143,103,58},{136,97,54},{137,99,56},{137,99,56},{127,91,52},{80,57,32},{0,0,0},{31,21,11},{52,35,19},{35,25,14},{41,28,16},{39,27,15},{71,50,27},{96,67,37},{88,62,34},{86,59,33},{87,60,33},{86,60,33},{86,60,33},{86,60,33},{88,62,35},{93,65,36},{69,48,26},{49,34,19},{25,16,8},{23,15,7},{52,37,21},{47,35,20},{60,43,25},{72,52,29},{110,77,42},{108,76,42},{110,78,42},{116,82,46},{115,82,46},{117,83,46},{118,84,47},{134,97,54},{145,106,59},{160,117,65},{161,117,65},{182,134,74},{186,138,77},{181,132,72},{184,136,75},{198,153,90},{199,153,90},{217,167,97},{80,61,34},{0,0,0},{12,7,3},{20,11,3},{17,9,2},{10,5,1},{0,0,0},{0,0,0},{3,2,0},{8,4,1},{0,0,0},{0,0,0},{6,4,1},{156,116,64},{191,142,80},{182,134,75},{183,135,76},{183,135,76},{188,139,78},{196,145,81},{191,141,80},{185,136,76},{192,143,80},{200,150,84},{201,151,84},{202,152,85},{172,127,71},{166,121,68},{134,95,51},{138,98,52},{101,71,39},{59,42,23},{14,10,4},{0,0,0},{3,3,5},{6,6,7},{8,8,11},{7,9,11},{0,3,11},{0,1,9},{0,0,10},{0,0,6},{0,0,0},{60,55,21},{126,122,54},{198,181,96},{255,248,157},{212,202,106},{124,137,39},{211,189,57},{250,219,69},{169,171,62},{121,142,53},{41,111,61},{90,124,45},{142,135,39},{246,215,139},{255,226,135},{255,246,83},{209,185,85},{18,31,55},{34,44,55},{34,40,51},{62,63,53},{106,101,62},{83,81,60},{58,59,58},{47,52,58},{44,49,57},{42,48,56},{42,48,56},{41,47,55},{39,45,53},{42,47,55},{47,54,62},{26,30,35},{10,13,15},{14,35,21},{17,48,28},{48,111,56},{63,137,66},{42,100,52},{8,52,31},{46,69,32},{161,140,50},{199,161,51},{225,174,55},{205,140,33},{217,144,32},{89,56,11},{21,10,1},{8,6,6},{6,6,8},{8,9,12},{8,9,11},{9,9,12},{0,0,8},{0,0,5},{0,0,9},{13,13,13},{10,11,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,9,12},{9,9,12},{9,10,13},{8,9,12},{9,9,12},{9,10,12}},
  {{8,9,11},{8,10,11},{8,10,11},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{8,9,12},{7,7,9},{6,7,9},{0,0,2},{6,5,4},{61,42,22},{63,44,23},{80,58,31},{90,65,35},{150,108,58},{157,113,63},{145,104,58},{147,106,60},{165,119,67},{176,129,72},{190,141,79},{188,140,78},{189,141,79},{190,142,80},{165,121,68},{156,114,64},{165,122,68},{153,112,63},{137,98,54},{126,90,49},{114,81,45},{121,87,49},{117,84,48},{50,35,19},{26,18,10},{6,5,6},{0,0,0},{0,0,0},{15,7,1},{20,11,2},{13,7,1},{28,19,9},{41,30,17},{37,26,15},{37,27,14},{37,27,15},{37,26,15},{36,26,14},{37,26,14},{39,27,15},{36,25,14},{52,35,19},{63,43,23},{51,34,18},{40,24,11},{3,1,0},{0,0,0},{0,0,0},{0,0,0},{30,20,8},{31,20,9},{25,17,7},{40,28,15},{47,34,19},{50,36,20},{48,34,19},{70,49,27},{85,60,33},{121,85,46},{139,99,53},{181,134,74},{184,136,75},{187,138,77},{187,138,76},{186,137,76},{171,125,69},{152,106,57},{55,38,20},{0,0,0},{1,1,1},{0,0,0},{0,0,0},{1,0,0},{23,12,3},{24,13,3},{27,15,4},{24,14,4},{18,11,3},{4,2,1},{6,5,2},{138,101,56},{174,128,72},{184,135,76},{182,133,74},{186,136,76},{155,114,64},{90,67,37},{130,95,51},{192,142,79},{190,141,79},{199,149,84},{181,134,75},{160,116,63},{134,95,52},{134,95,52},{92,66,35},{56,40,22},{36,25,12},{0,0,0},{3,3,4},{6,6,7},{9,9,11},{9,10,12},{10,10,11},{10,9,11},{14,13,12},{8,9,11},{0,0,4},{61,53,23},{167,148,50},{228,187,55},{255,227,88},{209,165,63},{123,93,6},{84,97,31},{0,75,49},{184,166,52},{255,219,61},{94,134,62},{32,110,60},{62,127,61},{24,76,43},{7,35,24},{105,71,0},{119,85,7},{121,119,64},{134,117,59},{150,111,55},{112,89,57},{40,48,58},{48,55,64},{46,53,67},{44,50,60},{47,51,57},{45,50,57},{42,48,55},{43,48,56},{44,49,56},{44,50,57},{46,51,59},{38,43,51},{31,36,43},{16,15,21},{0,0,0},{24,65,36},{34,82,46},{56,119,61},{66,143,72},{51,94,47},{13,20,9},{77,65,22},{234,177,54},{238,192,67},{241,204,75},{210,149,39},{202,133,28},{44,30,6},{0,0,1},{11,11,12},{8,9,12},{8,9,11},{9,10,12},{8,8,10},{128,112,39},{169,155,58},{90,82,34},{0,0,5},{2,5,11},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,11},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{8,9,12},{8,9,11},{9,9,12},{8,8,10},{0,0,0},{9,6,3},{77,53,28},{96,68,35},{140,100,53},{137,98,54},{151,109,60},{153,110,61},{144,104,57},{144,104,57},{145,105,57},{146,106,59},{165,120,67},{164,120,67},{163,119,67},{166,121,68},{165,122,68},{163,119,68},{143,104,58},{130,93,52},{123,88,48},{122,87,48},{122,88,51},{109,78,45},{100,71,39},{64,45,25},{42,29,17},{0,0,0},{0,0,2},{3,5,8},{0,0,2},{4,2,1},{39,22,6},{42,24,7},{42,24,8},{25,14,3},{14,7,1},{16,8,1},{15,7,1},{15,7,1},{15,7,1},{14,6,1},{14,6,1},{13,7,1},{15,8,1},{9,4,0},{0,0,0},{0,0,0},{3,1,0},{3,3,3},{4,4,5},{5,5,5},{5,5,5},{0,1,4},{0,1,3},{0,1,3},{0,0,2},{0,0,1},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{131,96,53},{167,122,67},{181,133,74},{181,133,75},{163,118,66},{155,113,63},{158,116,66},{125,91,52},{62,43,23},{27,18,10},{0,0,0},{3,1,0},{20,11,4},{23,13,4},{27,15,4},{40,22,6},{38,21,5},{37,21,5},{37,21,4},{41,23,5},{12,7,2},{0,0,1},{48,34,18},{78,57,31},{158,115,64},{168,123,67},{195,144,82},{129,94,52},{0,0,0},{67,47,23},{192,141,80},{185,135,76},{171,124,69},{147,106,59},{128,90,49},{77,54,29},{60,42,24},{31,21,10},{0,0,0},{0,2,5},{6,6,7},{8,8,11},{9,10,12},{8,9,12},{7,8,11},{0,4,11},{0,4,11},{0,0,6},{40,33,13},{147,122,37},{163,135,44},{161,145,54},{136,104,32},{121,69,8},{64,39,7},{0,0,1},{27,63,34},{72,144,72},{126,152,61},{156,162,59},{79,133,63},{55,126,62},{60,130,65},{53,112,57},{42,97,49},{5,44,30},{1,30,23},{0,9,7},{23,22,7},{106,69,18},{73,48,19},{12,13,21},{33,34,37},{51,54,55},{44,47,50},{40,46,52},{46,51,59},{47,54,62},{46,51,59},{45,50,57},{43,48,56},{47,54,61},{30,35,41},{11,13,17},{13,26,20},{12,35,19},{41,95,50},{51,117,59},{54,121,60},{47,110,58},{30,52,25},{54,35,11},{198,169,67},{226,177,61},{211,156,47},{213,153,43},{129,80,17},{69,39,7},{4,1,0},{2,2,3},{9,9,12},{9,9,11},{8,9,12},{8,9,12},{8,9,10},{125,111,42},{157,142,56},{150,130,50},{118,98,37},{55,44,20},{4,5,10},{10,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,11},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{9,9,11},{9,10,12},{9,9,11},{1,1,1},{20,14,7},{148,106,58},{158,113,62},{147,105,58},{148,106,58},{147,105,57},{145,105,57},{146,104,57},{146,105,58},{146,105,58},{145,105,58},{142,102,56},{141,102,55},{142,102,57},{127,91,51},{113,81,45},{111,79,45},{117,84,48},{123,88,50},{111,79,45},{110,79,45},{70,50,28},{53,38,22},{52,37,20},{3,2,1},{0,0,0},{0,0,0},{9,5,1},{22,12,3},{18,10,3},{23,13,3},{39,22,6},{39,22,6},{39,22,6},{41,23,7},{42,24,7},{42,25,8},{43,25,8},{42,24,7},{43,25,7},{44,25,8},{46,26,7},{38,22,7},{23,14,4},{12,7,2},{0,0,0},{4,4,4},{4,5,6},{7,8,10},{8,9,12},{8,10,12},{9,10,13},{10,10,13},{10,10,13},{9,10,12},{12,12,14},{13,13,14},{1,2,3},{0,0,0},{58,40,20},{87,60,31},{170,125,69},{189,140,78},{187,138,77},{179,131,74},{132,95,53},{127,91,51},{68,48,28},{37,26,15},{0,0,0},{0,0,0},{0,0,0},{9,5,2},{44,25,7},{43,25,7},{39,22,6},{38,22,6},{45,27,10},{47,29,11},{50,30,12},{50,31,12},{22,13,4},{10,5,0},{0,0,0},{3,2,2},{62,44,24},{97,70,38},{170,125,72},{144,105,58},{84,58,32},{92,65,35},{110,78,42},{125,90,50},{140,100,57},{111,79,44},{62,44,24},{10,7,2},{0,0,0},{0,0,3},{6,6,7},{10,11,13},{9,10,13},{8,9,11},{8,9,11},{7,9,12},{13,12,12},{53,30,12},{70,49,19},{133,105,36},{121,95,32},{152,130,43},{99,83,29},{0,0,1},{0,0,9},{0,1,12},{0,3,7},{0,0,0},{82,127,63},{143,212,110},{76,145,77},{35,109,59},{44,105,55},{44,101,52},{33,72,40},{36,78,43},{41,91,48},{53,117,61},{49,110,57},{45,101,52},{31,79,42},{0,26,19},{5,31,19},{10,30,15},{5,14,9},{2,0,5},{6,4,9},{7,7,11},{19,19,24},{25,25,30},{32,35,42},{37,42,50},{46,53,61},{48,55,63},{22,25,28},{5,1,5},{23,55,33},{32,82,47},{52,114,58},{60,133,66},{43,98,51},{13,56,34},{65,55,18},{133,80,17},{217,172,58},{215,168,57},{236,193,66},{253,207,67},{66,49,10},{0,0,0},{6,6,5},{6,7,9},{9,10,12},{8,9,11},{8,9,12},{8,10,12},{9,10,12},{0,0,9},{0,0,4},{61,50,22},{154,127,43},{65,52,22},{3,4,10},{11,11,12},{9,9,11},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12}},
  {{8,9,11},{8,9,11},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,11},{9,9,12},{8,9,11},{4,5,6},{3,4,4},{0,0,0},{15,10,5},{142,102,55},{150,107,59},{150,107,60},{146,105,58},{129,92,51},{128,91,50},{130,92,51},{128,91,50},{126,89,49},{125,89,49},{126,90,50},{125,89,49},{124,89,50},{110,79,45},{98,70,39},{104,74,41},{93,66,37},{45,32,18},{45,30,17},{48,33,18},{14,9,4},{0,0,0},{0,0,0},{0,0,0},{4,3,1},{33,22,10},{43,26,10},{46,27,8},{41,24,7},{39,22,6},{40,23,6},{42,24,7},{41,24,7},{41,23,6},{40,23,7},{40,24,7},{41,24,7},{41,24,7},{43,24,7},{25,14,4},{18,10,2},{10,5,1},{0,0,0},{1,2,3},{5,5,7},{7,8,10},{9,10,13},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{9,9,12},{10,10,12},{12,12,14},{0,0,3},{0,0,0},{28,18,10},{45,29,15},{147,105,56},{188,136,76},{187,138,77},{190,140,80},{163,119,66},{149,108,60},{119,85,47},{107,75,41},{5,3,0},{0,0,0},{8,8,8},{5,5,6},{0,0,0},{3,1,0},{15,8,1},{16,9,2},{36,21,6},{45,26,7},{59,37,16},{58,37,17},{60,40,20},{61,42,21},{56,36,17},{54,34,15},{32,20,7},{16,8,2},{0,0,0},{12,8,4},{58,42,23},{61,44,24},{73,52,29},{46,33,18},{13,7,2},{28,19,9},{51,36,20},{26,18,9},{0,0,0},{4,4,5},{7,7,8},{9,9,12},{9,9,12},{8,9,11},{8,9,11},{11,11,11},{12,11,12},{10,12,13},{19,17,14},{93,52,16},{100,63,20},{136,108,33},{75,58,25},{0,0,7},{0,0,9},{12,13,13},{9,9,8},{7,6,5},{2,1,1},{72,108,56},{112,174,88},{96,158,82},{75,138,70},{58,128,63},{29,63,37},{26,43,34},{59,61,63},{40,41,47},{19,24,26},{29,56,35},{30,62,37},{30,61,35},{35,78,43},{38,91,50},{41,94,51},{51,118,61},{44,104,54},{35,79,41},{25,57,30},{11,31,17},{8,26,13},{6,24,13},{7,15,13},{10,8,13},{21,21,26},{18,17,22},{3,5,4},{7,27,14},{35,87,44},{52,119,61},{55,124,62},{62,139,69},{38,79,40},{4,14,10},{147,126,44},{242,199,70},{211,165,54},{217,172,52},{154,105,26},{82,49,10},{22,13,2},{3,1,0},{9,9,11},{9,10,12},{9,9,12},{9,9,11},{9,10,12},{10,11,13},{10,11,13},{12,13,13},{13,14,13},{1,3,10},{0,0,7},{0,3,10},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,9,12}},
  {{8,9,11},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,9,11},{9,10,12},{9,9,12},{2,1,1},{6,4,1},{60,42,23},{83,59,34},{149,107,59},{149,107,59},{136,97,54},{128,91,52},{93,65,37},{89,62,36},{53,36,20},{40,28,14},{38,27,14},{38,27,14},{39,27,14},{39,27,14},{38,26,14},{40,28,15},{40,28,15},{41,29,15},{36,25,12},{0,0,0},{0,1,4},{0,0,3},{3,4,6},{4,3,3},{5,3,1},{37,23,12},{44,29,14},{62,41,21},{60,39,19},{55,35,16},{50,31,12},{46,28,10},{33,19,6},{17,10,3},{16,9,1},{16,8,1},{16,9,1},{17,9,1},{17,9,2},{17,9,2},{17,9,2},{4,3,2},{1,3,6},{3,5,6},{5,5,7},{8,8,10},{9,9,12},{8,9,11},{8,8,11},{8,9,12},{8,9,11},{9,10,13},{9,10,12},{5,5,6},{0,0,2},{0,0,0},{56,40,22},{80,58,31},{129,93,50},{160,115,63},{176,129,71},{179,131,73},{157,114,63},{151,109,60},{128,91,50},{114,81,45},{47,32,17},{35,24,13},{11,9,8},{6,7,8},{8,9,12},{7,8,10},{4,4,6},{4,5,6},{3,5,7},{3,4,7},{14,8,3},{18,11,3},{47,28,11},{52,32,13},{60,39,19},{64,43,21},{65,43,23},{66,45,23},{64,42,19},{52,33,15},{6,4,1},{0,0,1},{0,0,2},{0,0,2},{0,0,1},{0,0,3},{3,4,6},{0,2,5},{0,0,3},{1,2,5},{7,6,7},{8,9,12},{9,10,13},{8,9,12},{8,9,11},{9,9,12},{8,9,12},{0,4,12},{0,1,11},{0,0,5},{0,0,5},{0,0,9},{0,3,11},{0,0,7},{0,1,8},{13,13,12},{10,11,12},{8,9,12},{4,5,6},{6,7,4},{80,117,61},{151,216,116},{87,155,80},{43,113,53},{47,110,56},{47,106,57},{16,34,23},{33,32,38},{101,104,102},{83,86,87},{71,74,76},{61,58,64},{59,57,62},{59,55,62},{45,49,50},{20,42,28},{25,48,31},{30,59,35},{31,69,38},{37,92,49},{45,106,55},{50,116,61},{48,112,58},{48,113,59},{26,65,35},{13,35,19},{12,38,19},{4,19,11},{14,38,22},{29,76,43},{47,108,55},{59,133,64},{52,116,58},{32,80,44},{49,56,24},{90,39,2},{165,117,33},{223,173,56},{226,179,58},{246,210,72},{103,81,26},{0,0,0},{4,5,5},{5,5,7},{8,8,11},{9,9,11},{8,9,12},{10,11,13},{10,10,13},{3,4,7},{2,3,6},{5,6,8},{9,10,13},{11,11,13},{13,13,12},{10,11,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12}},
  {{8,9,11},{8,9,12},{8,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,11},{9,10,12},{10,10,14},{8,7,8},{5,4,5},{0,0,0},{1,1,0},{131,93,52},{152,109,61},{158,114,63},{146,105,58},{95,67,38},{89,63,34},{44,30,16},{32,22,12},{1,0,1},{0,0,0},{0,0,3},{0,1,4},{0,0,4},{0,0,4},{0,0,4},{0,0,4},{0,0,4},{0,0,3},{0,1,4},{7,7,9},{11,11,13},{11,11,14},{10,11,14},{0,0,2},{1,0,0},{57,37,18},{65,43,22},{61,40,20},{61,41,21},{67,45,23},{47,30,14},{23,14,6},{11,6,2},{0,0,0},{2,2,5},{2,3,6},{1,3,6},{2,3,6},{2,3,6},{1,3,5},{1,3,6},{6,7,9},{10,10,13},{10,10,13},{9,10,13},{9,9,12},{8,9,11},{8,9,12},{8,9,12},{9,9,12},{8,9,11},{3,3,4},{4,4,4},{0,0,0},{46,33,16},{119,87,45},{165,120,65},{193,141,77},{184,137,75},{184,136,75},{184,136,75},{185,137,76},{139,100,55},{115,81,44},{58,41,22},{43,30,16},{0,0,0},{0,0,0},{7,9,12},{8,9,12},{8,9,11},{9,9,12},{9,10,13},{8,9,11},{4,4,6},{3,4,5},{0,0,0},{9,5,3},{55,36,17},{59,38,18},{64,42,21},{66,44,22},{68,45,23},{66,44,23},{39,26,14},{32,22,11},{4,2,0},{1,1,1},{11,11,13},{11,12,14},{12,11,13},{11,11,13},{10,10,13},{10,11,13},{11,11,13},{10,10,13},{9,10,13},{9,10,12},{8,9,11},{8,9,12},{9,10,12},{8,9,12},{11,11,12},{113,58,12},{137,77,18},{155,135,55},{170,153,63},{49,46,24},{5,4,8},{14,13,13},{10,11,12},{8,9,11},{8,9,12},{10,11,14},{0,0,1},{4,5,3},{139,195,107},{157,217,119},{69,134,69},{52,125,59},{40,86,47},{22,40,32},{49,56,53},{70,72,73},{75,79,81},{55,61,66},{54,60,66},{63,68,73},{62,68,72},{64,70,73},{59,63,67},{41,41,47},{47,47,53},{55,51,59},{38,40,43},{17,34,27},{28,51,36},{34,68,40},{32,64,38},{32,65,39},{45,101,53},{48,113,58},{48,113,59},{41,95,52},{43,99,53},{48,109,56},{51,117,58},{55,128,61},{37,85,44},{0,30,22},{77,84,39},{220,178,65},{219,170,55},{226,173,54},{206,149,42},{192,112,22},{72,42,8},{3,2,1},{10,9,10},{9,10,12},{8,9,12},{9,9,12},{10,11,13},{3,3,5},{3,3,5},{41,42,43},{47,49,49},{32,33,33},{4,4,5},{7,7,9},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12}},
  {{8,9,11},{9,10,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{6,7,8},{4,4,6},{0,0,0},{0,0,0},{75,53,28},{92,66,36},{158,115,65},{166,121,68},{137,97,54},{122,87,49},{92,64,34},{80,56,29},{3,2,0},{0,0,0},{8,8,10},{11,11,12},{11,11,13},{11,11,13},{11,11,13},{11,11,14},{11,11,14},{10,11,13},{10,11,13},{11,11,13},{11,11,14},{9,10,13},{9,9,12},{7,8,9},{5,5,6},{18,12,7},{24,16,7},{56,37,18},{62,41,21},{63,42,21},{60,40,20},{58,37,16},{28,17,6},{0,0,0},{2,2,4},{6,6,7},{9,10,12},{9,10,13},{9,10,13},{10,11,13},{9,10,13},{10,11,14},{10,11,13},{9,10,12},{8,9,11},{8,9,12},{8,9,12},{8,9,12},{9,10,12},{8,8,11},{7,7,9},{0,0,0},{0,0,0},{5,4,3},{8,7,6},{5,5,5},{59,44,25},{143,105,57},{167,123,68},{181,132,73},{183,135,74},{186,137,76},{167,122,67},{155,112,62},{137,97,54},{120,84,46},{11,7,2},{0,0,0},{6,6,7},{6,7,8},{8,8,11},{8,8,11},{8,9,12},{6,6,8},{3,3,5},{3,3,3},{6,3,1},{7,4,2},{36,23,11},{54,35,18},{71,48,25},{66,45,24},{68,46,24},{67,45,24},{57,37,19},{52,33,15},{4,2,0},{0,0,0},{4,4,6},{6,6,8},{9,9,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{8,9,12},{8,10,12},{8,9,12},{9,9,12},{8,9,12},{8,10,12},{10,10,12},{7,8,11},{12,13,13},{227,169,49},{255,212,59},{182,159,61},{136,121,49},{42,39,21},{3,4,9},{10,10,11},{8,9,11},{8,9,11},{7,7,9},{4,5,6},{19,26,16},{33,46,26},{100,154,84},{101,164,89},{65,132,67},{52,126,62},{29,60,35},{6,0,12},{79,81,81},{99,101,100},{50,56,62},{40,46,53},{60,64,69},{50,54,61},{42,47,55},{37,44,52},{42,48,56},{47,53,60},{51,57,63},{65,71,74},{66,71,74},{64,66,71},{56,56,63},{47,45,52},{33,31,37},{24,20,29},{32,52,38},{35,68,41},{32,68,36},{53,116,59},{55,123,62},{53,122,61},{51,115,59},{49,107,57},{19,58,34},{74,68,27},{159,119,37},{215,165,55},{219,173,57},{245,208,72},{193,152,43},{69,39,7},{25,15,3},{0,0,0},{7,7,9},{9,9,12},{9,9,12},{8,9,12},{4,4,5},{26,26,27},{70,71,69},{86,89,89},{78,83,86},{55,59,61},{0,0,0},{5,5,6},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12}},
  {{8,9,11},{9,9,11},{8,9,12},{8,10,11},{8,9,11},{8,9,12},{10,10,13},{4,4,5},{3,2,0},{72,49,26},{92,65,35},{170,123,69},{189,138,78},{183,135,77},{175,129,73},{109,77,44},{87,61,34},{41,28,14},{33,23,11},{6,5,4},{4,4,4},{8,9,11},{9,10,12},{9,9,12},{8,10,12},{9,10,11},{9,10,12},{9,9,12},{8,9,11},{8,9,12},{8,10,12},{8,9,12},{9,9,12},{10,11,14},{4,5,7},{0,0,0},{47,31,15},{66,44,22},{60,41,21},{60,40,21},{65,44,22},{47,31,15},{13,7,2},{7,4,2},{3,3,4},{8,8,10},{9,10,13},{8,9,11},{8,9,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{2,2,3},{0,0,0},{34,33,33},{46,45,45},{75,75,74},{81,80,79},{83,83,83},{68,65,61},{33,26,19},{155,115,65},{204,151,85},{166,121,67},{160,115,63},{140,100,55},{123,87,48},{133,94,53},{127,90,50},{18,12,6},{1,1,1},{9,9,11},{8,9,12},{9,9,12},{8,8,11},{5,4,5},{2,1,1},{10,6,2},{30,20,10},{67,45,25},{66,44,24},{68,45,23},{67,45,24},{64,43,23},{72,49,25},{47,31,16},{25,17,9},{7,4,1},{0,0,0},{5,6,7},{8,7,9},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{12,11,12},{12,11,12},{12,13,12},{11,12,13},{8,8,12},{9,10,12},{89,86,37},{109,102,39},{22,20,11},{0,0,2},{4,5,10},{9,10,12},{8,9,11},{8,9,11},{9,10,12},{7,7,8},{1,2,0},{102,151,80},{153,216,118},{72,137,72},{48,118,59},{46,106,54},{28,77,40},{54,74,60},{70,69,73},{79,81,81},{58,62,67},{37,43,51},{59,63,67},{85,87,88},{76,79,80},{51,57,62},{43,49,56},{42,48,55},{41,47,54},{40,46,54},{39,45,53},{43,49,57},{45,52,59},{46,53,60},{50,57,63},{56,62,67},{61,67,71},{28,28,36},{8,4,14},{0,0,2},{29,74,39},{69,137,69},{82,154,77},{48,101,54},{29,68,39},{23,33,14},{187,156,55},{251,209,74},{222,177,59},{218,167,55},{206,128,27},{111,68,11},{0,0,0},{3,3,5},{5,5,7},{8,8,11},{8,9,12},{9,10,12},{9,9,11},{0,0,0},{31,33,34},{76,80,83},{57,61,66},{27,30,34},{12,13,14},{1,1,1},{5,6,7},{9,10,13},{8,9,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,11},{8,9,12},{8,9,12},{8,9,11},{8,9,11},{9,9,12},{0,0,2},{0,0,0},{142,101,54},{186,135,74},{178,130,72},{178,131,74},{152,111,62},{141,102,57},{112,79,45},{92,64,36},{0,0,0},{0,0,0},{9,9,12},{9,10,13},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,13},{7,8,10},{3,3,4},{18,12,6},{39,24,10},{69,46,25},{83,57,31},{67,45,23},{61,41,20},{70,46,24},{41,27,14},{0,0,0},{4,4,6},{9,10,13},{8,9,12},{8,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{2,2,2},{3,2,2},{75,74,73},{91,90,89},{90,89,88},{90,89,88},{91,89,88},{88,86,84},{80,77,73},{90,72,50},{100,73,40},{124,89,48},{127,89,48},{122,87,48},{127,90,50},{70,50,27},{38,27,15},{5,3,1},{1,1,0},{8,8,11},{8,9,11},{7,7,9},{3,3,4},{0,0,0},{0,0,0},{54,36,19},{77,52,28},{71,48,26},{72,49,26},{69,47,25},{70,48,26},{69,46,24},{53,35,17},{6,4,1},{0,0,0},{4,5,6},{7,7,9},{8,9,12},{9,10,13},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{7,9,12},{0,3,11},{0,1,11},{0,0,8},{0,0,9},{9,10,12},{9,8,12},{0,0,7},{0,0,7},{6,7,11},{13,13,13},{9,10,12},{8,9,12},{8,9,11},{8,9,12},{7,9,10},{3,2,6},{0,0,0},{91,142,74},{103,178,89},{65,131,67},{60,132,67},{39,81,46},{10,13,17},{48,53,55},{68,71,74},{69,73,76},{61,66,71},{63,67,71},{59,65,70},{48,54,61},{44,49,56},{40,46,54},{41,46,54},{42,48,55},{42,48,56},{43,49,57},{44,50,58},{44,50,57},{43,49,56},{42,48,56},{42,48,56},{35,41,49},{32,38,46},{15,17,21},{6,10,7},{27,67,37},{32,82,45},{65,132,66},{77,147,75},{33,80,44},{14,43,25},{137,100,27},{214,164,50},{218,171,56},{219,169,55},{188,141,46},{150,91,20},{48,30,6},{2,1,0},{9,8,9},{10,11,14},{9,10,12},{9,10,12},{9,10,12},{8,9,11},{6,7,9},{5,6,8},{4,4,5},{11,11,13},{3,4,4},{0,0,0},{7,8,10},{8,9,11},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,11},{8,9,12},{9,9,12},{9,10,13},{7,7,8},{1,1,1},{35,24,12},{75,51,26},{156,113,62},{183,135,75},{179,132,74},{180,132,75},{126,90,49},{112,79,43},{48,34,18},{28,20,11},{3,1,0},{2,1,1},{7,8,10},{9,9,12},{9,10,11},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{5,5,7},{3,3,3},{0,0,0},{28,18,8},{73,50,26},{81,56,30},{88,61,34},{68,46,24},{63,42,21},{32,21,11},{15,9,4},{0,0,0},{5,5,6},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{10,10,13},{2,2,2},{2,2,1},{75,74,73},{90,89,88},{69,69,68},{66,66,65},{62,61,61},{62,62,61},{70,70,70},{39,39,41},{23,23,24},{35,30,25},{36,30,24},{24,18,13},{18,13,7},{0,0,0},{0,0,0},{5,6,7},{6,6,8},{7,7,9},{6,6,7},{0,0,0},{6,5,5},{14,13,13},{27,18,11},{65,43,23},{76,51,27},{73,49,26},{73,50,27},{76,52,29},{78,54,30},{29,20,10},{3,2,1},{5,5,7},{8,7,8},{9,9,11},{9,9,12},{8,9,11},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{7,8,12},{16,13,12},{85,47,13},{94,57,17},{126,105,37},{98,82,29},{8,8,11},{9,10,12},{12,12,13},{12,12,13},{10,10,12},{8,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,11},{0,1,0},{30,45,21},{103,146,73},{84,145,74},{58,132,64},{58,127,63},{61,135,67},{40,91,47},{10,25,17},{4,11,8},{0,0,0},{13,12,15},{19,18,22},{31,31,36},{37,39,45},{35,40,46},{59,64,69},{60,65,70},{45,51,58},{47,52,60},{45,50,58},{44,50,57},{43,49,56},{44,49,57},{43,49,57},{43,49,56},{44,50,58},{29,33,39},{21,24,29},{7,3,8},{9,27,13},{52,116,61},{56,122,63},{46,109,56},{37,92,50},{30,48,23},{27,25,7},{219,195,71},{255,232,83},{235,196,66},{234,193,64},{138,108,35},{11,5,0},{8,6,4},{4,5,6},{7,7,10},{9,10,12},{6,6,9},{6,6,9},{8,9,12},{9,10,12},{9,10,13},{7,8,10},{5,5,6},{4,4,5},{5,5,7},{8,8,11},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12}},
  {{8,9,11},{8,9,11},{9,10,12},{8,8,10},{4,5,6},{3,3,3},{0,0,0},{87,62,34},{184,132,73},{171,125,71},{179,131,73},{165,120,66},{147,106,59},{109,78,44},{101,71,39},{12,9,4},{0,0,0},{6,6,7},{6,6,8},{8,9,11},{9,9,12},{8,9,11},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{5,6,7},{5,5,6},{0,0,0},{11,6,2},{45,31,17},{58,39,21},{72,49,26},{73,50,27},{74,50,28},{69,47,25},{63,42,22},{5,3,1},{0,0,1},{7,7,9},{8,8,10},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,13},{2,2,2},{1,1,0},{60,60,59},{71,70,70},{59,58,58},{55,54,54},{42,43,43},{36,36,37},{16,16,16},{33,33,32},{41,41,41},{30,31,33},{17,18,20},{1,3,4},{0,0,0},{5,5,7},{8,8,10},{9,10,12},{6,7,9},{0,0,0},{2,1,1},{15,14,14},{22,22,22},{28,28,27},{30,23,15},{64,44,23},{78,53,29},{78,53,28},{78,54,29},{68,46,24},{67,45,22},{15,10,4},{0,0,0},{9,9,11},{9,10,13},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{10,10,12},{4,6,12},{31,22,10},{241,151,33},{255,166,40},{143,114,36},{90,75,26},{8,8,11},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,11},{0,0,0},{43,66,31},{155,225,116},{81,146,76},{50,117,60},{58,126,64},{58,128,65},{53,120,61},{48,114,57},{37,89,45},{26,67,35},{17,46,24},{10,32,17},{14,40,23},{9,22,16},{4,3,6},{17,16,19},{18,18,22},{23,25,29},{30,33,38},{33,38,46},{35,40,48},{45,52,59},{45,51,59},{46,52,60},{46,52,60},{48,54,62},{25,28,33},{11,10,14},{15,36,24},{28,72,39},{58,128,65},{62,136,69},{42,93,48},{6,36,25},{97,98,42},{198,174,64},{202,150,44},{209,145,38},{202,146,41},{212,158,48},{115,85,24},{0,0,0},{8,7,7},{10,11,14},{9,9,12},{8,8,11},{44,46,47},{52,55,56},{11,12,14},{8,8,11},{9,10,12},{9,10,13},{10,11,13},{10,11,13},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12}},
  {{8,9,11},{8,9,11},{9,9,12},{9,9,11},{0,0,0},{57,41,21},{160,116,64},{172,127,71},{192,142,80},{190,140,79},{188,138,78},{148,106,58},{134,95,53},{121,86,48},{113,80,44},{20,14,7},{1,1,1},{8,9,12},{9,10,13},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{1,1,2},{0,0,0},{42,28,15},{61,42,22},{73,49,27},{73,50,27},{71,48,26},{70,47,26},{70,48,25},{73,50,27},{66,45,24},{9,5,3},{1,1,3},{10,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{3,3,4},{1,1,1},{11,10,10},{16,15,15},{34,33,33},{32,32,31},{15,15,15},{14,14,14},{14,14,13},{23,23,22},{23,23,23},{11,10,10},{0,0,0},{4,5,5},{7,7,9},{8,9,12},{9,10,12},{8,9,12},{6,7,9},{0,0,0},{3,3,3},{26,25,25},{25,25,24},{24,23,23},{20,20,19},{33,29,25},{46,36,26},{52,34,17},{52,34,17},{20,13,6},{15,10,4},{9,8,7},{6,7,8},{8,9,11},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{7,8,12},{17,15,12},{82,59,21},{83,58,20},{0,0,8},{0,0,9},{10,10,12},{8,9,11},{8,9,12},{9,9,11},{9,9,12},{8,9,11},{9,9,12},{8,9,12},{9,11,12},{3,2,5},{20,41,19},{67,131,66},{74,139,73},{56,119,63},{33,77,42},{42,93,49},{54,119,60},{57,124,63},{62,131,66},{62,137,69},{60,131,68},{53,114,59},{51,112,58},{51,116,59},{35,84,43},{22,56,30},{17,48,26},{13,37,20},{3,5,4},{7,7,8},{7,8,11},{11,13,16},{21,22,28},{25,27,34},{35,41,49},{32,36,43},{28,31,37},{14,15,18},{2,2,2},{39,88,46},{53,119,61},{55,125,62},{53,126,63},{31,58,28},{10,6,1},{139,113,37},{249,207,73},{226,181,64},{234,192,68},{216,160,50},{108,55,7},{24,11,1},{2,1,0},{5,5,6},{9,10,13},{9,10,12},{9,10,12},{26,28,30},{28,30,32},{12,14,18},{12,13,17},{8,9,11},{8,9,11},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,11},{8,9,11},{9,9,12},{8,9,10},{0,0,0},{48,35,17},{132,96,51},{129,93,50},{137,100,56},{133,97,54},{128,93,51},{106,75,42},{104,74,40},{83,58,31},{68,47,26},{8,4,0},{0,0,0},{8,9,11},{8,9,12},{8,9,11},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,13},{2,2,3},{0,0,0},{16,11,6},{21,14,7},{14,9,5},{15,10,5},{15,10,5},{16,11,5},{17,12,6},{15,10,5},{14,9,5},{1,1,0},{2,2,3},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{8,9,11},{8,8,11},{3,3,4},{1,1,2},{0,1,2},{0,1,2},{2,2,3},{2,3,4},{4,4,6},{2,2,3},{1,2,3},{5,6,7},{9,9,11},{8,9,12},{9,9,12},{8,9,11},{8,9,11},{9,10,12},{7,7,9},{0,0,0},{3,2,2},{24,23,23},{26,26,25},{26,26,25},{26,26,26},{23,23,24},{12,12,12},{3,1,0},{2,0,0},{4,5,8},{4,6,9},{8,9,12},{9,11,13},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{7,9,12},{0,0,10},{0,0,10},{10,11,12},{11,12,12},{8,9,12},{8,9,11},{9,9,12},{8,9,11},{8,9,11},{9,10,13},{9,9,12},{7,8,10},{8,9,11},{3,3,6},{12,24,12},{32,66,33},{19,44,23},{27,62,31},{41,97,49},{45,107,55},{46,107,56},{52,114,60},{53,116,60},{41,91,46},{42,90,47},{60,129,65},{63,140,69},{60,132,65},{58,125,63},{55,122,63},{54,120,62},{48,108,56},{29,72,38},{27,69,36},{21,59,31},{17,46,26},{9,26,16},{8,19,13},{5,5,6},{7,8,10},{8,8,11},{13,34,21},{21,58,32},{51,118,59},{59,132,66},{39,92,50},{28,74,43},{52,51,22},{191,162,55},{217,174,58},{221,166,50},{218,170,53},{211,151,43},{145,101,26},{11,7,1},{0,2,4},{8,8,10},{7,8,10},{8,9,12},{9,9,12},{9,10,12},{3,3,6},{13,14,14},{112,106,90},{101,96,84},{38,44,51},{26,30,35},{8,8,10},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12}},
  {{8,9,12},{8,9,11},{9,9,12},{7,8,10},{0,0,0},{8,9,11},{14,18,23},{51,51,52},{76,73,71},{57,57,58},{56,56,57},{37,36,35},{28,27,27},{39,39,41},{40,41,43},{24,24,24},{15,15,15},{1,2,2},{2,2,3},{8,8,11},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{8,9,12},{8,8,10},{8,8,11},{0,0,1},{3,4,5},{20,20,21},{19,19,20},{18,19,20},{15,13,13},{10,8,6},{16,16,17},{21,20,21},{24,23,23},{15,15,15},{1,2,2},{6,6,8},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,11,13},{10,11,13},{10,11,13},{10,11,13},{9,11,13},{9,11,13},{9,10,13},{9,10,13},{10,11,13},{9,11,13},{9,10,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{8,8,11},{4,4,5},{4,4,5},{5,4,4},{14,14,13},{20,19,18},{8,7,7},{5,4,4},{2,1,2},{8,8,10},{7,8,10},{10,10,13},{10,10,13},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{8,10,12},{12,11,12},{12,11,12},{9,9,12},{8,10,12},{8,10,12},{8,10,12},{10,11,13},{5,5,8},{46,47,48},{77,78,79},{69,70,70},{71,72,72},{21,22,25},{6,7,10},{5,3,8},{1,0,3},{4,1,6},{3,0,3},{9,19,9},{11,29,14},{11,26,13},{28,62,33},{22,54,28},{0,0,0},{0,0,0},{12,26,14},{20,45,22},{56,122,63},{60,131,66},{60,131,66},{61,134,67},{60,131,66},{58,129,65},{56,124,63},{52,118,60},{50,115,58},{49,112,57},{43,101,51},{34,80,42},{26,63,35},{18,47,27},{33,82,44},{40,96,53},{53,117,60},{60,131,66},{27,69,38},{18,31,18},{67,47,13},{203,146,39},{214,162,49},{228,182,58},{239,202,70},{186,119,29},{106,62,13},{0,0,0},{7,6,5},{9,10,13},{10,10,13},{10,10,13},{10,10,13},{10,11,13},{51,53,56},{59,62,63},{42,41,37},{34,33,31},{19,21,25},{14,16,20},{8,9,11},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12}},
  {{8,9,11},{9,10,12},{9,10,13},{8,9,12},{0,0,0},{28,28,29},{61,62,63},{82,82,81},{101,100,98},{84,83,83},{76,76,75},{20,20,20},{10,10,10},{68,68,67},{72,72,71},{50,51,52},{34,35,36},{0,0,0},{1,1,1},{8,8,10},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,9,11},{8,10,12},{9,9,12},{8,9,12},{9,9,12},{3,2,2},{11,10,9},{29,28,28},{28,28,27},{31,31,30},{12,11,11},{0,0,0},{25,25,24},{29,28,28},{29,28,28},{17,17,17},{0,0,0},{5,5,7},{9,10,13},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{8,9,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{10,10,13},{10,10,13},{8,9,12},{2,2,3},{3,3,3},{3,3,3},{3,4,5},{6,7,9},{8,9,11},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,11,13},{6,6,9},{29,32,35},{49,54,59},{80,82,83},{89,91,91},{22,23,25},{6,7,10},{11,12,14},{10,12,13},{9,11,13},{9,10,11},{6,3,7},{4,1,5},{2,0,2},{1,0,2},{2,1,2},{8,8,10},{7,7,9},{0,0,1},{30,67,34},{60,131,67},{38,85,44},{14,31,15},{22,45,22},{22,47,24},{23,52,25},{44,96,48},{59,127,65},{58,126,64},{61,134,68},{60,132,69},{59,129,68},{58,128,66},{54,117,60},{54,118,62},{55,121,62},{50,117,60},{48,110,58},{29,31,12},{81,51,12},{222,193,71},{249,212,75},{221,169,51},{213,149,42},{188,132,35},{44,29,7},{20,13,4},{4,3,4},{7,7,9},{9,9,12},{22,24,29},{37,42,49},{57,61,65},{67,70,73},{48,53,60},{35,40,47},{4,5,9},{2,3,6},{7,7,10},{7,8,10},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{10,11,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{10,10,13},{9,10,12},{10,10,13},{9,10,13},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,9,11},{7,7,9},{6,6,8},{0,0,0},{23,23,24},{51,52,53},{62,62,62},{73,73,72},{68,67,67},{67,66,65},{13,13,11},{3,3,2},{62,62,61},{66,65,64},{43,43,45},{29,29,30},{0,0,0},{0,0,0},{1,1,1},{1,1,2},{1,1,2},{2,1,2},{2,1,2},{1,1,2},{1,1,2},{1,1,2},{1,1,2},{2,1,2},{1,1,2},{1,1,2},{0,0,0},{1,1,1},{6,6,5},{6,5,5},{5,4,4},{1,1,1},{0,0,0},{4,4,4},{5,5,5},{5,5,5},{2,2,2},{0,0,0},{1,1,1},{2,2,2},{2,1,2},{1,1,2},{1,1,2},{2,2,2},{2,2,2},{1,1,2},{1,1,2},{1,2,2},{1,2,2},{1,2,2},{2,1,2},{2,2,2},{2,1,2},{1,2,2},{2,2,2},{2,2,2},{2,2,2},{2,2,2},{1,2,2},{2,2,2},{1,2,2},{2,1,2},{2,1,2},{1,1,2},{2,2,2},{2,2,2},{1,1,2},{1,1,2},{1,2,2},{1,1,2},{1,1,2},{2,2,3},{7,8,11},{8,9,11},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,13},{10,10,13},{10,10,13},{9,10,12},{9,9,12},{8,9,11},{8,9,11},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{8,9,11},{7,8,10},{8,9,11},{9,10,12},{8,8,10},{7,8,10},{7,8,10},{8,8,11},{9,9,12},{9,9,12},{8,9,12},{8,8,11},{5,6,8},{6,6,9},{17,16,17},{22,21,21},{9,9,12},{24,25,28},{68,70,71},{54,57,59},{31,35,41},{29,33,40},{27,33,40},{22,26,31},{11,13,16},{11,12,15},{9,10,13},{9,10,13},{8,9,12},{2,4,4},{9,19,10},{12,25,13},{4,9,4},{0,0,0},{1,0,2},{0,0,0},{24,58,28},{49,111,57},{57,127,67},{42,98,50},{14,32,15},{18,40,20},{20,43,22},{33,73,37},{61,131,67},{58,127,63},{59,129,66},{34,84,45},{22,61,34},{32,37,14},{56,45,13},{112,97,33},{112,93,32},{178,133,39},{221,163,49},{161,105,25},{0,0,0},{0,1,4},{9,9,11},{20,24,28},{30,36,43},{50,54,59},{70,75,77},{48,53,58},{37,41,48},{18,20,25},{10,12,16},{10,11,13},{11,11,13},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,11},{8,8,11},{8,9,11},{9,10,13},{10,10,13},{9,10,13},{9,10,13},{10,10,13},{10,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{9,10,12},{8,9,11},{4,4,5},{4,4,5},{4,4,5},{3,3,3},{4,4,4},{4,4,4},{4,3,3},{4,4,4},{5,5,5},{3,3,2},{1,1,0},{4,4,4},{5,5,5},{3,3,3},{2,2,2},{1,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{1,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,2},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,2},{2,2,2},{2,2,2},{2,2,2},{2,2,2},{2,2,2},{11,12,15},{18,21,26},{11,13,16},{9,10,12},{24,29,35},{27,32,38},{28,33,40},{25,29,35},{9,10,13},{8,8,11},{9,10,12},{10,11,13},{10,11,13},{9,9,12},{20,24,30},{24,28,35},{25,30,37},{32,36,43},{40,46,52},{48,53,58},{62,66,69},{46,51,58},{32,38,46},{31,36,44},{28,33,40},{29,34,42},{29,34,42},{21,25,31},{17,20,25},{17,21,27},{14,15,23},{13,12,19},{12,12,17},{7,9,10},{10,12,14},{7,7,8},{17,39,20},{21,48,24},{17,40,21},{11,28,13},{3,1,5},{4,2,8},{0,0,0},{34,79,40},{59,130,68},{54,119,62},{54,119,62},{27,71,37},{1,15,8},{0,2,2},{0,0,0},{0,0,0},{17,43,22},{45,63,29},{39,29,8},{47,26,5},{6,4,2},{8,9,11},{23,27,34},{32,38,45},{40,46,55},{38,44,51},{38,43,50},{32,38,45},{28,33,41},{26,31,37},{27,32,39},{28,33,40},{25,29,36},{16,20,25},{13,16,20},{10,11,13},{10,11,13},{9,10,12},{9,10,12},{9,10,12},{24,28,34},{31,35,42},{28,32,38},{11,12,15},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12}},
  {{9,10,12},{9,10,13},{10,11,13},{10,11,13},{10,11,13},{9,9,11},{7,7,10},{6,7,10},{7,7,10},{6,7,10},{6,7,9},{7,8,10},{7,8,10},{7,7,10},{6,7,10},{6,8,10},{7,7,10},{7,8,10},{7,8,11},{7,8,11},{8,8,11},{8,8,11},{8,8,11},{7,8,11},{7,8,11},{7,8,11},{7,8,11},{7,8,11},{7,8,11},{7,8,11},{8,8,11},{7,8,10},{7,8,11},{8,8,11},{8,8,11},{7,8,11},{7,8,11},{8,8,11},{7,9,11},{8,8,11},{8,8,11},{8,8,11},{7,8,11},{8,8,11},{7,8,11},{7,8,11},{7,8,11},{7,8,10},{7,8,10},{7,8,10},{7,8,10},{8,8,11},{4,4,6},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,1,1},{1,0,0},{0,0,0},{0,0,0},{1,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{1,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{1,0,0},{1,0,0},{0,0,0},{1,1,1},{7,7,9},{9,9,11},{11,12,14},{13,14,18},{11,12,15},{9,10,12},{18,21,26},{21,24,30},{20,23,28},{19,22,26},{10,11,13},{9,10,12},{24,28,34},{27,33,40},{27,32,39},{27,32,39},{32,37,45},{31,37,44},{30,35,43},{29,35,42},{28,32,40},{29,35,42},{31,36,43},{30,35,42},{31,35,43},{31,36,43},{31,37,44},{31,37,44},{30,36,43},{30,36,43},{31,36,43},{29,34,42},{29,34,41},{29,35,42},{27,32,39},{26,32,39},{27,32,40},{24,29,35},{15,16,25},{13,11,20},{5,2,8},{7,5,10},{15,18,22},{11,13,16},{1,4,1},{25,59,30},{31,69,35},{24,55,30},{29,68,40},{39,94,51},{32,78,41},{25,55,29},{24,57,29},{27,62,33},{46,110,60},{30,83,45},{0,12,7},{0,0,2},{13,16,20},{19,23,28},{26,32,39},{25,30,36},{27,31,38},{27,33,40},{27,33,41},{28,34,41},{30,35,42},{31,37,44},{31,37,44},{31,36,44},{30,36,43},{29,34,41},{27,32,39},{27,32,39},{23,27,32},{9,10,12},{10,10,13},{9,9,12},{18,21,25},{22,25,31},{20,24,28},{10,11,14},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,9,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12}},
  {{8,10,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,13},{9,10,13},{10,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{8,10,12},{9,10,13},{10,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,9,13},{9,9,12},{9,9,12},{8,9,11},{8,9,11},{8,8,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,8,11},{8,9,11},{8,9,11},{8,9,11},{7,9,11},{8,8,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,8,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{7,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,8,11},{7,8,11},{8,9,11},{8,8,11},{8,9,11},{8,8,11},{7,9,11},{7,9,11},{8,8,11},{8,8,11},{8,9,11},{8,9,11},{9,10,13},{9,10,13},{9,9,12},{8,8,11},{9,9,12},{9,10,12},{7,8,10},{7,7,9},{7,7,9},{7,8,9},{8,9,12},{9,9,12},{11,12,16},{12,13,16},{11,12,16},{11,13,16},{11,12,15},{11,12,15},{11,12,15},{11,12,15},{11,13,15},{11,12,15},{10,11,15},{10,12,15},{11,12,15},{11,12,15},{11,12,15},{11,12,15},{10,12,15},{11,13,15},{11,12,15},{11,12,15},{11,12,15},{11,12,15},{11,12,15},{11,12,16},{12,13,16},{11,12,15},{11,14,16},{9,12,13},{5,6,7},{4,5,5},{3,3,4},{3,3,3},{2,2,2},{0,0,0},{0,0,0},{0,0,0},{9,22,11},{26,58,31},{28,62,33},{27,63,33},{28,64,34},{25,59,31},{23,54,28},{8,19,9},{0,0,0},{3,2,1},{2,2,2},{1,2,2},{1,1,1},{1,1,1},{1,1,1},{3,3,3},{11,13,16},{12,13,16},{11,12,15},{11,12,15},{11,12,15},{11,12,15},{11,13,15},{11,13,15},{11,13,16},{12,13,16},{11,12,15},{9,10,12},{9,10,12},{9,10,12},{7,8,10},{7,7,10},{7,7,9},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{10,10,12},{9,10,12}},
  {{8,9,12},{8,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,9,13},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{8,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{8,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,10,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,11},{8,9,12},{8,9,11},{8,9,11},{8,9,11},{8,8,11},{8,9,11},{8,9,11},{8,9,11},{8,8,11},{8,8,11},{8,9,11},{8,9,11},{8,9,11},{8,8,11},{8,8,11},{8,9,11},{8,9,11},{8,9,11},{8,9,12},{9,10,13},{9,11,13},{5,6,7},{2,0,2},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{0,0,0},{2,0,3},{4,4,4},{7,7,9},{7,8,10},{7,8,10},{7,8,10},{7,8,10},{7,8,10},{8,8,10},{8,9,11},{8,9,12},{8,9,12},{8,9,11},{9,9,11},{9,9,11},{8,9,12},{8,9,11},{8,9,12},{8,9,11},{8,9,11},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13}},
  {{8,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,13},{10,11,13},{10,12,14},{10,12,13},{10,12,14},{10,12,13},{10,12,14},{10,12,14},{10,11,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12}},
  {{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{10,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,13},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{8,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{8,10,12},{9,9,13},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{10,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,13},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{10,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{10,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{10,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{10,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,13},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{10,10,12},{9,10,12},{10,10,12},{10,10,12},{10,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,9,12},{9,9,12},{9,9,13},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{8,10,12},{8,9,13},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{10,10,12},{9,10,12},{10,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,9,13},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{8,9,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,13},{10,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,10,13},{9,9,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,9,13},{9,10,13},{9,9,12},{9,9,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,13},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{10,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12}},
  {{8,10,12},{9,9,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{10,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,13},{9,10,13},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{10,10,12},{9,10,12},{9,10,13},{9,10,12}},
  {{8,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{10,10,12},{10,10,13},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{10,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12}},
  {{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{10,10,13},{9,10,13},{9,10,13},{10,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12}},
  {{8,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{10,10,13},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12}},
  {{8,10,12},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,9,13},{9,10,13},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12}},
  {{8,9,12},{9,9,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12}},
  {{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,10,12},{9,10,12},{9,9,12},{9,9,12}},
  {{8,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12}},
  {{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{10,10,13},{9,10,13},{9,10,12},{9,10,12},{9,9,13},{9,9,12},{9,9,12}},
  {{8,9,12},{8,10,12},{9,9,12},{8,9,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12}},
  {{8,9,12},{8,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{9,9,12},{8,10,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,9,12},{8,10,12},{8,10,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{8,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,9,13},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,10,12},{9,10,12},{8,10,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12}},
  {{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{8,10,12},{9,9,12},{9,9,13},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13},{9,9,13},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,13},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,10,13},{9,10,12},{9,10,13}},
  {{8,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{8,9,11},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{8,9,11},{8,9,12},{8,10,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,13},{9,10,12},{9,10,13},{9,10,12},{9,10,13},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,13},{9,10,13},{9,10,12},{9,9,12},{9,10,12},{8,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,10,12},{8,9,11},{8,9,12},{8,10,12},{9,10,12},{9,10,12},{9,9,12},{9,10,13},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{8,9,12},{8,9,12},{8,9,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,9,12},{8,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{8,10,12},{9,9,12},{9,10,12},{9,9,12},{8,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,13},{9,10,12},{9,10,12},{8,9,12},{9,9,12},{8,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,10,12},{9,9,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{9,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,13},{9,10,13},{9,9,12},{9,10,12},{8,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,13},{9,10,13},{9,9,13},{9,10,12},{9,10,12},{9,10,13},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{9,10,12},{9,10,12},{9,9,12},{9,9,12},{8,10,12},{9,9,12},{9,9,12},{9,9,12},{9,10,12},{8,9,12},{9,10,13},{9,9,13},{9,10,13},{9,10,13},{9,10,12},{9,10,12},{9,10,13}},
};/* Quarter-block characters (Unicode Block Elements, U+2580-259F -- an
 * ancient standard, present in practically every monospace font, unlike
 * the newer octant/sextant characters). Each character can represent a
 * 2x2 pattern of "on"/"off" -- index = TL | TR<<1 | BL<<2 | BR<<3. */
static const char *LOGO_GLYPH[16] = {
    " ",         /* 0000 */
    "\u2598",    /* 0001 TL              ▘ */
    "\u259D",    /* 0010 TR              ▝ */
    "\u2580",    /* 0011 TL+TR           ▀ */
    "\u2596",    /* 0100 BL              ▖ */
    "\u258C",    /* 0101 TL+BL           ▌ */
    "\u259E",    /* 0110 TR+BL           ▞ */
    "\u259B",    /* 0111 TL+TR+BL        ▛ */
    "\u2597",    /* 1000 BR              ▗ */
    "\u259A",    /* 1001 TL+BR           ▚ */
    "\u2590",    /* 1010 TR+BR           ▐ */
    "\u259C",    /* 1011 TL+TR+BR        ▜ */
    "\u2584",    /* 1100 BL+BR           ▄ */
    "\u2599",    /* 1101 TL+BL+BR        ▙ */
    "\u259F",    /* 1110 TR+BL+BR        ▟ */
    "\u2588",    /* 1111 alle            █ */
};

/* Renders a single 2x2 pixel block as a quarter-block character into buf,
 * returns the number of bytes written. Classifies the 4 pixels by luminance
 * relative to the block average into "light" (foreground/glyph bits) and
 * "dark" (background) -- this way 4 independent source pixels can still be
 * roughly represented with only 2 ANSI colors (fg+bg) per character,
 * without real 4-color cells (which terminals do not have). */
static size_t format_quad_cell(char *buf, size_t cap,
                                const uint8_t *tl, const uint8_t *tr,
                                const uint8_t *bl, const uint8_t *br)
{
    const uint8_t *px[4] = { tl, tr, bl, br };
    int lum[4];
    for (int k = 0; k < 4; k++)
        lum[k] = px[k][0] * 299 + px[k][1] * 587 + px[k][2] * 114;
    int avg = (lum[0] + lum[1] + lum[2] + lum[3]) / 4;

    int pattern = 0;
    for (int k = 0; k < 4; k++)
        if (lum[k] > avg) pattern |= (1 << k);

    int fgr = 0, fgg = 0, fgb = 0, fgn = 0;
    int bgr = 0, bgg = 0, bgb = 0, bgn = 0;
    for (int k = 0; k < 4; k++) {
        if (pattern & (1 << k)) {
            fgr += px[k][0]; fgg += px[k][1]; fgb += px[k][2]; fgn++;
        } else {
            bgr += px[k][0]; bgg += px[k][1]; bgb += px[k][2]; bgn++;
        }
    }
    /* Edge cases (all 4 pixels equally bright -> one group empty): fall
     * back to the overall average instead of dividing by 0. */
    int fr, fg, fb, brr, bgc, bb;
    if (fgn > 0) { fr = fgr / fgn; fg = fgg / fgn; fb = fgb / fgn; }
    else         { fr = (px[0][0]+px[1][0]+px[2][0]+px[3][0]) / 4;
                   fg = (px[0][1]+px[1][1]+px[2][1]+px[3][1]) / 4;
                   fb = (px[0][2]+px[1][2]+px[2][2]+px[3][2]) / 4; }
    if (bgn > 0) { brr = bgr / bgn; bgc = bgg / bgn; bb = bgb / bgn; }
    else         { brr = fr; bgc = fg; bb = fb; }

    return (size_t)snprintf(buf, cap,
            "\033[38;2;%d;%d;%dm\033[48;2;%d;%d;%dm%s",
            fr, fg, fb, brr, bgc, bb, LOGO_GLYPH[pattern]);
}

static void print_logo(void)
{
    /* Assembles the complete logo in memory and writes it with ONE
     * fwrite() -- avoids a printf() per character (see 4.6). Quarter block
     * instead of half block: every character shows a 2x2 instead of a 1x2
     * pixel pattern, halving the character count (smaller screen
     * footprint) while carrying more image detail (200x100 instead of the
     * previous 120x120 source pixels). */
    size_t cap = (size_t)(LOGO_W / 2) * (size_t)(LOGO_H / 2) * 48
               + (size_t)(LOGO_H / 2) * 16 + 128;
    char *buf = malloc(cap);
    if (!buf) {
        /* Fallback if the allocation fails (~250 KB) -- direct printf() per
         * character, slower but functionally identical. */
        for (int y = 0; y < LOGO_H; y += 2) {
            for (int x = 0; x < LOGO_W; x += 2) {
                char cell[64];
                size_t n = format_quad_cell(cell, sizeof(cell),
                        LOGO_RGB[y][x], LOGO_RGB[y][x + 1],
                        LOGO_RGB[y + 1][x], LOGO_RGB[y + 1][x + 1]);
                fwrite(cell, 1, n, stdout);
            }
            printf(COL_RESET "\n");
        }
        return;
    }

    size_t pos = 0;
    for (int y = 0; y < LOGO_H; y += 2) {
        for (int x = 0; x < LOGO_W; x += 2) {
            pos += format_quad_cell(buf + pos, cap - pos,
                    LOGO_RGB[y][x], LOGO_RGB[y][x + 1],
                    LOGO_RGB[y + 1][x], LOGO_RGB[y + 1][x + 1]);
        }
        pos += (size_t)snprintf(buf + pos, cap - pos, COL_RESET "\n");
    }
    fwrite(buf, 1, pos, stdout);
    free(buf);
}

/* -------------------------------------------------------------------------
 * Data structures
 * ---------------------------------------------------------------------- */
typedef struct {
    uint64_t    address_offset;
    uint64_t    expected;
    uint64_t    actual;
    const char *test_name;
    int         thread_id;
    /* v0.8.15: 1 = `expected` was RECONSTRUCTED from the value read, not
     * captured before the write. ProdCons and CCDCross do that (see
     * pc_payload(); CCDCross is marked since v0.9.9): they decode the
     * sequence number out of the word just read and recompute the check
     * field from it. A flip in the low 32 bits therefore
     * avalanches the whole upper half, and expected^actual says nothing about
     * which bits really flipped. The DQ analysis in the results box skips
     * these entries, and the log marks them as `exp~=`. Since v0.12.1 only
     * the ones pc_recover() cannot pin down (flips across byte lanes); the
     * rest carry the exact expected value and 0 here. */
    int         exp_reconstructed;
    /* v0.10.6: result of the RR_READS flushed re-reads of the failing word
     * (see reread_word()). rr_n == 0 means "no re-read taken" (ProdCons/
     * CCDCross, or a log line of a version before 0.10.6). The reads that
     * returned neither the expected nor the first wrong value are
     * rr_n - rr_ok - rr_same. */
    uint8_t     rr_n;
    uint8_t     rr_ok;
    uint8_t     rr_same;
} Error;

typedef struct {
    uint8_t  *buf;
    size_t    size;
    int       thread_id;
    int       cpu_id;
    uint64_t  errors;
    uint64_t  seed;
    /* v0.8.15: pass number of the current run (1-based). The seed carries it
     * in bit 16 as well, but a test that wants the pass itself must not go
     * fishing for it there -- the seed is meant to be consumed through
     * mix64() (see the comment at mix64()), and that destroys the pass.
     * Used by RMWStorm to rotate its RMW phase, see test_rmwstorm(). */
    int       pass;
    struct timespec deadline;
    int       use_deadline;
    /* v0.10.0: full coverage mode (menu [10], see g_full_coverage). Bytes of
     * ctx->buf the test has verified in this invocation, set only by tests
     * that do not cover their whole chunk per iteration; cov_used marks them
     * so the driver can tell "not reported" from 0 %. Reset per test by the
     * driver. */
    uint64_t  cov_bytes;
    int       cov_used;
    /* v0.10.0: length of this invocation in seconds, test_run_secs() --
     * test_secs times the size scale for the tests that carry it. */
    int       run_secs;
} ThreadCtx;

/* v5.4: per-test summary for the final result table. Accumulated across all
 * passes (a test can run in several passes) -- total_bytes/total_duration
 * therefore yields the real average throughput over the whole runtime of
 * the test, not just the last pass. */
typedef struct {
    double   total_duration;  /* sum of test runtime over all passes (s)  */
    double   total_bytes;     /* sum of bytes read+written                */
    uint64_t errors;          /* sum of errors over all passes            */
    int      ran;             /* was this test executed at least once     */
    /* v0.8.1: the test was selected but is not executable on this machine
     * (see TestAvailFn). Tracked separately from 'ran' so that the final
     * table can show the difference between "not selected" (does not appear
     * at all) and "selected but skipped" -- otherwise the table would not
     * reveal that a test silently checked nothing. */
    int      skipped;
    const char *skip_reason;
    /* v0.10.0: lowest coverage of any pass in full coverage mode (percent),
     * cov_seen = at least one pass reported one. */
    double   cov_min;
    int      cov_seen;
} TestSummary;

/* Global state */
/* v5.4: g_stop is now deliberately TEST-local instead of run-global -- every
 * test function still checks `!g_stop` in its loop, but main() explicitly
 * resets g_stop to 0 before each new test (see the test loop further
 * below). An error therefore only stops the CURRENTLY RUNNING test, no
 * longer the entire rest of the run.
 * Background: it is precisely the leading, hardest tests (DependentChain,
 * PointerChase, ...) that occasionally trigger errors which have nothing to do
 * with the actually faulty timings/settings -- the test that would have
 * uncovered the real cause never got its turn, because the whole run had
 * already been aborted before it.
 * g_interrupted is NEW and stays reserved for a genuine user abort
 * (Ctrl+C/SIGTERM, see sig_handler) -- that still stops the ENTIRE run
 * including all pending tests/passes. */
static volatile int    g_stop        = 0;
static volatile int    g_interrupted = 0;
static uint64_t        g_errors     = 0;
static pthread_mutex_t g_mutex      = PTHREAD_MUTEX_INITIALIZER;
static Error           g_errlog[MAX_ERRORS];
static unsigned        g_errlog_idx = 0;
static int             g_passes     = DEFAULT_PASSES;
static int             g_test_secs  = DEFAULT_TEST_SECS;
/* v0.7.3: actual worker thread count of the run. FalseShare needs it to
 * split the threads into groups of 8 lanes each (see there) -- ncpus alone
 * is not enough for that, since nthreads may differ from it. */
static int             g_nthreads   = 0;
/* v0.7.3: main buffer + size as globals. ProdCons and CCDCross need a region
 * shared by ALL threads (not the disjoint thread chunk ctx->buf). They cut
 * it out of the main buffer that exists anyway instead of allocating their
 * own block -- next to a buffer that already holds ~90% of the free RAM,
 * every additional large allocation is exactly the pattern that triggered
 * the reclaim livelock freeze in DependentChain/PointerChase (see the comment at
 * feistel_permute()). The tests run strictly one after another, so the
 * region can safely be used by both. */
static uint8_t        *g_buf        = NULL;
static size_t          g_bufsize    = 0;
static FILE           *g_logfile    = NULL;
/* v5.6: the static file name was replaced by a timestamped one (see main(),
 * format "errorlog_DDMMYY_HHMM.log") - prevents a new run from silently
 * overwriting the log of a previous run, and makes the file placeable in
 * time without looking at file system metadata. "rampage_errors.log" as a
 * fallback in case strftime() fails for any reason.
 * v5.8: normally lives in the ERRORLOG_DIR subfolder (see main()); the
 * fallback default here deliberately stays without a folder path in case
 * that (extremely unlikely) fallback branch AND the creation of
 * ERRORLOG_DIR fail at the same time. Buffer enlarged from 64 to 128 so
 * that the folder name fits with room to spare. */
static char             g_logpath[128] = "rampage_errors.log";
/* Result CSV next to the .log: same timestamp/folder, only .csv instead of
 * .log (see main()). Separator ';' instead of ',' so that the file opens
 * directly in a German-localized Excel without a manual separator choice
 * (there ',' is already the decimal separator). For the same reason the
 * speed value is written with ',' instead of '.' as the decimal character
 * (see format_speed_de_csv()). Contains only the per-test summary
 * (Test;Errors;Speed), not the individual error lines - those stay
 * exclusively in the .log as before. */
static char             g_csvpath[128] = "rampage_results.csv";
static FILE            *g_csvfile      = NULL;

/* v0.12.1: fflush() only hands the log to the OS cache. Linux writes dirty
 * pages out after up to 30 s (dirty_expire_centisecs, Btrfs commit), so a
 * hard freeze lost the last half minute of the log -- exactly the part that
 * says where the run stood. Synced: the header, every START line, every
 * per-test block, the FAIL block (once per test, the ERROR lines after it
 * follow with the test's block) and the ABORTED line. Never per ERROR line:
 * a burst of errors would wait on the disk. */
static void log_sync(void)
{
    if (!g_logfile) return;
    fflush(g_logfile);
    ram_file_sync(g_logfile);
}
static volatile uint64_t g_iter_done  = 0;
static volatile uint64_t g_bytes_done = 0; /* for the GB/s display - real bytes read+written */
static volatile uint64_t g_iter_total = 0;

/* v5.13: Expert Mode - hidden menu code "1337" (analogous to the existing
 * presets 42/69), re-enables the raw hex values (offset/expected/got) in the
 * live [FAIL] output and the final error table. Off by default, since this
 * raw data is of no use to the average user (the cause/fix diagnosis stays
 * visible regardless). Does NOT affect the log file - that always stays
 * complete, since it is only opened on demand anyway (e.g. to pass it on to
 * testers) and, as a forensic artifact, should not lose data just
 * because expert mode was off during the run itself. Runtime-only, not
 * persisted between program starts. */
static int g_expert_mode = 0;

/* v0.9.7: sound alerts, toggled via [9] in the menu (see ram_sound_test_fail(),
 * ram_sound_run_fail(), ram_sound_run_ok()).
 * Played by the driver thread after the aborted test has been joined, never
 * from log_error() -- that runs in the workers under g_mutex, and a blocking
 * tone there would stall every thread reporting an error. Runtime-only, off
 * by default (nobody wants a beeping box overnight unasked). */
static int g_sound_alerts = 0;

/* v0.10.0: full coverage mode, toggled via [10] in the menu. The windowed
 * tests normally sit on ONE window per invocation (see STRESS_WINDOW_BYTES)
 * and reach the rest of their chunk only through further passes -- about
 * 10 % of a 3.4 GiB chunk after six passes. With the mode on, the window
 * walks through the whole chunk tile by tile within every single
 * invocation instead (see CoverWalk), so one pass is enough for every
 * windowed test to have seen 100 % of the buffer. The price is repetition:
 * each tile only gets test_secs / tiles of dwell time. Runtime-only, off by
 * default. */
static int g_full_coverage = 0;

/* v0.10.0: size scale. A windowed test sees window / chunk of its thread
 * chunk per invocation, so at 2x64 GiB a pass covers half of what it covers
 * at 2x32 GiB -- the presets were laid out for 2x32 GiB with 16 threads
 * (3.44 GiB per thread, see the case 2 comment). From 1.15 x the reference
 * chunk on, the windowed tests visit g_size_scale window positions per
 * invocation and run g_size_scale x test_secs for it: every position keeps
 * the full test_secs of dwell (hardness per row unchanged), the coverage per
 * pass stays that of the reference. AddrBitReverse and RdRdStress carry the scale
 * as well, their iteration time grows with the chunk (v0.8.4 note: 12-16 %
 * unverified time at 2x64 GiB). Everything else keeps test_secs. With
 * g_full_coverage on, the scale lengthens the walk instead, so the dwell
 * per tile does not shrink with the buffer.
 * Per thread, not per machine: 128 GiB over 32 threads is the same chunk as
 * 64 GiB over 16. Rounded UP (v0.11.3): the scale is chunk / ref, and
 * visiting fewer positions than that leaves the pass below the reference
 * coverage (192 GiB over 32 threads = 5.2 GiB per thread: round-to-nearest
 * gave 1, 66 % coverage; free-RAM jitter flipped such a machine between 1
 * and 2). A tolerance keeps a machine just above the reference from doubling
 * its runtime: k = ceil(chunk / ref - 15 %), so k = 1 up to 1.15 x ref
 * (>= 87 % of the reference coverage), k = 2 up to 2.15 x ref, and so on. */
#define SIZE_SCALE_REF_BYTES  ((size_t)3584 * 1024 * 1024)   /* 3.5 GiB */
#define SIZE_SCALE_TOL_BYTES  (SIZE_SCALE_REF_BYTES / 100 * 15)
static int g_size_scale = 1;

/* v0.11.4: size of a thread region, rounded DOWN to DRAM_ROW (4 KiB); the
 * last thread takes the remainder (main(): ctxs[t].buf = buf + t*chunk).
 * The buffer is a multiple of 2 MiB, so bufsize / nthreads was always
 * 64-KiB aligned at 8, 16 or 32 threads -- the rounding changes nothing
 * there. At 6, 12 or 24 threads it was 0, 341 or 682 mod 1024 (10/20: five
 * values, 14/28: seven), so the regions of T1+ started off any 8-byte
 * boundary: every logged offset is relative to ctx->buf, and pin, lane,
 * beat and burst word decoded from it (print_dq_analysis(), dq_analysis.py)
 * were wrong for those threads; lines and rows of PartialWrite,
 * FullRowConflict, RowHopping, RowActSweep and BusTurnaround straddled
 * the physical boundaries, and SSOFullSwing's lanes no longer switched in
 * the same beat. */
static size_t thread_chunk_bytes(size_t bufsize, int nthreads)
{
    if (nthreads <= 0) nthreads = 1;
    size_t chunk   = bufsize / (size_t)nthreads;
    size_t aligned = chunk & ~((size_t)DRAM_ROW - 1);
    return aligned ? aligned : chunk;   /* sub-4-KiB regions: leave as is */
}

static int size_scale_for(size_t bufsize, int nthreads)
{
    if (nthreads <= 0) nthreads = 1;
    size_t chunk = bufsize / (size_t)nthreads;
    if (chunk <= SIZE_SCALE_TOL_BYTES) return 1;
    /* ceil((chunk - tol) / ref), written so that it cannot wrap. */
    size_t over = chunk - SIZE_SCALE_TOL_BYTES;
    size_t k = over / SIZE_SCALE_REF_BYTES +
               (over % SIZE_SCALE_REF_BYTES != 0);
    if (k > (size_t)INT_MAX) return INT_MAX;
    return (k < 1) ? 1 : (int)k;
}

/* Hidden preset "Timing Sweep" (menu code 50, see run_interactive_menu()):
 * free-text note of which timing is under test on the current run, entered
 * once at preset selection. Goes as an extra "Timing:" line into the header
 * of "timing_<stamp>.log" -- the sole output file for this preset (see
 * main(): it replaces the normal errorlog_*.log/.csv pair instead of
 * sitting next to it, so it alone carries system info + timing under test +
 * full per-test results and needs no cross-referencing). The normal
 * errorlog_*.log/.csv stay completely unaffected for every other preset. */
static char g_timing_note[64] = "";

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

/* v0.8.1: remaining time until the deadline in seconds (negative if it has
 * already passed). SoakRetain couples its soak duration to it so that a
 * multi-second rest phase does not last longer than the test itself -- with
 * small sandbox parameters it therefore shrinks automatically. */
static double deadline_remaining(const struct timespec *dl)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(dl->tv_sec - now.tv_sec)
         + (double)(dl->tv_nsec - now.tv_nsec) / 1e9;
}

static void make_deadline(struct timespec *dl, int seconds)
{
    clock_gettime(CLOCK_MONOTONIC, dl);
    dl->tv_sec += seconds;
}

/* v0.8.5: remaining time of the ENTIRE run (all remaining tests x passes),
 * not to be confused with the "%ds left" of print_progress(), which refers
 * only to the currently running individual test. Rounds to whole minutes,
 * negative inputs (run already over plan) are clamped to 0. */
static void format_duration_hm(double secs, char *out, size_t outsz)
{
    if (secs < 0) secs = 0;
    int total_min = (int)(secs / 60.0 + 0.5);
    int h = total_min / 60;
    int m = total_min % 60;
    if (h > 0) snprintf(out, outsz, "%dh %02dm", h, m);
    else       snprintf(out, outsz, "%dm", m);
}

/* v0.8.5: wall clock time "now + secs_from_now" as HH:MM, via
 * ram_localtime() -- combines the monotonic remaining-time measurement
 * (now_secs()) with the actual wall clock, so that the display does not
 * jump on an NTP correction or the like. */
static void format_clock_eta(double secs_from_now, char *out, size_t outsz)
{
    if (secs_from_now < 0) secs_from_now = 0;
    time_t eta = time(NULL) + (time_t)(secs_from_now + 0.5);
    struct tm tmv;
    ram_localtime(&eta, &tmv);
    strftime(out, outsz, "%H:%M", &tmv);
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

/* Splitmix64 finalizer. Needed everywhere an ADDRESS is derived from
 * ctx->seed (window placement): the seed carries the pass number in bit 16
 * and the test index in the lowest bits (see main()), so two consecutive
 * passes differ by only about 196000. A direct `seed % span` carries that
 * proximity over unchanged -- measured, the windows of two passes were less
 * than 200 KiB apart and overlapped by over 99 % at a 64 MiB window size.
 * The mechanism "new seed -> new window" described in
 * compute_stress_window() was thus ineffective. After mixing, a change in a
 * single bit propagates across the full width.
 * Do NOT use for payload data -- xorshift64() stays responsible for that,
 * since the tests recompute its sequence to verify. */
static inline uint64_t mix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27; x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x;
}

/* -------------------------------------------------------------------------
 * Feistel-based bijection with cycle walking (v5.10)
 *
 * Replaces the malloc'ed Fisher-Yates perm[] array in DependentChain/PointerChase (up
 * to 256 MiB per thread, see the v2.7 comment at MAX_WINDOW further below).
 * Root cause of a complete system freeze during an overnight run (user
 * report): DependentChain/PointerChase are the only tests that need a separate heap
 * block on top of the main buffer that already holds ~90% of the RAM --
 * with many threads (e.g. 32 on a 9950X3D) the first write access to perm[]
 * suddenly commits several GiB of fresh physical pages at once, while
 * practically all remaining RAM consists of actively used, dirty anonymous
 * pages -- a classic trigger for a reclaim livelock (the system hangs in
 * memory reclaim long before the OOM killer ever steps in or anything gets
 * logged). A stronger deadline check (analogous to the Hammer fix in v2.8)
 * would only have mitigated the symptom, not removed the cause -- if the
 * kernel itself is stuck, no application code gets scheduled to check the
 * deadline either.
 *
 * Fix: the permutation is no longer materialized in an array but computed
 * on demand via a keyed, bijective function ("format-preserving encryption"
 * technique, cycle walking per Black/Rogaway) -- 0 bytes of extra memory,
 * independent of thread count or window size.
 *
 * IMPORTANT for test hardness (see the detailed discussion with the user):
 * this changes ONLY HOW the permutation values are generated, NOT the test
 * logic itself. In DependentChain the next visited address (`pos = actual`)
 * depends exclusively on the value READ FROM MEMORY, not on this function
 * -- the hardness of the test (the address sequence lives in DRAM and is
 * unknown without a real read access) is completely unaffected. In PointerChase
 * the index was a locally computable quantity anyway (perm[i], traversed
 * sequentially) -- its hardness always came purely from the scattering of
 * the addresses, not from a data dependency. What provably remains in
 * either case: bijectivity (every address is visited exactly once per pass,
 * no gaps/duplicates) -- that is the property error detection actually
 * depends on.
 *
 * FEISTEL_ROUNDS=4 is a conservative minimum common in the FPE literature
 * for a well-mixed pseudorandom permutation; for the purpose required here
 * (defeating simple hardware prefetcher/stride detection) considerably less
 * would already do, 4 rounds deliberately leave headroom. The round
 * function uses the same splitmix64 finalizer mixing as elsewhere in the
 * code (strong avalanche properties, no new dependency needed).
 * ---------------------------------------------------------------- */
#define FEISTEL_ROUNDS 4

static inline uint64_t feistel_round_func(uint64_t r, int round, uint64_t key,
                                           int half_bits)
{
    uint64_t x = r ^ key ^ ((uint64_t)round * 0x9E3779B97F4A7C15ULL);
    /* splitmix64 finalizer -- excellent avalanche properties at minimal
     * cost (3x XOR shift, 2x multiplication). */
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27; x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x & (((uint64_t)1 << half_bits) - 1);
}

/* Balanced Feistel network over a range 2*half_bits wide. For
 * x < 2^(2*half_bits) it returns a bijective, keyed pseudorandom value in
 * the same range (forward direction only, no inverse needed -- see the
 * comment above for why that suffices here). */
static inline uint64_t feistel_encrypt(uint64_t x, uint64_t key, int half_bits)
{
    uint64_t mask = ((uint64_t)1 << half_bits) - 1;
    uint64_t L = (x >> half_bits) & mask;
    uint64_t R = x & mask;
    for (int round = 0; round < FEISTEL_ROUNDS; round++) {
        uint64_t f    = feistel_round_func(R, round, key, half_bits);
        uint64_t newR = (L ^ f) & mask;
        L = R;
        R = newR;
    }
    return (L << half_bits) | R;
}

/* Cycle walking (Black/Rogaway, "Ciphers with Arbitrary Finite Domains"):
 * restricts the bijection above on [0, 2^(2*half_bits)) to an arbitrary,
 * smaller target domain [0, domain) and provably stays bijective while
 * doing so. Expected overhead: since domain typically covers more than half
 * of the rounded-up 2^(2*half_bits) range, only ~1-2 Feistel calls per
 * permutation value are needed on average -- pure ALU work, not a single
 * additional memory access. */
static inline uint64_t feistel_permute(uint64_t x, uint64_t key,
                                        int half_bits, uint64_t domain)
{
    uint64_t y = x;
    do {
        y = feistel_encrypt(y, key, half_bits);
    } while (y >= domain);
    return y;
}

/* Smallest even bit width (split into two equally sized halves) whose power
 * of two is >= domain. An even width avoids an unbalanced Feistel network
 * (differently sized left/right halves depending on the round count) and
 * thus needless pitfalls in the masking. */
static inline int feistel_half_bits_for(uint64_t domain)
{
    int bits = 0;
    while (((uint64_t)1 << bits) < domain) bits++;
    if (bits < 2) bits = 2;
    if (bits & 1) bits++;
    return bits / 2;
}

/* Computes a fixed [offset, offset+size) subwindow inside ctx->buf/
 * ctx->size, derived once from ctx->seed (see the STRESS_WINDOW_BYTES
 * comment above). Row-aligned so that the row-based tests (Hammer,
 * FullRowConflict, RowHopping) can compute cleanly in rows. Falls back to the
 * complete buffer if that is smaller than the desired window (e.g. small
 * sandbox parameters). */
static void compute_stress_window(const ThreadCtx *ctx, size_t window_bytes,
                                   size_t *out_offset, size_t *out_size)
{
    size_t win = window_bytes;
    if (win > ctx->size) win = ctx->size;

    size_t max_start = ctx->size - win;
    /* mix64() instead of ctx->seed directly: otherwise the windows of two
     * passes are only about 200 KiB apart (see the mix64() comment). */
    size_t offset = (max_start > 0)
                  ? (size_t)(mix64(ctx->seed) % (uint64_t)max_start) : 0;
    offset -= offset % DRAM_ROW;

    *out_offset = offset;
    *out_size   = win;
}

/* v0.10.0: full coverage mode (see g_full_coverage). The chunk is cut into
 * tiles of the window size; the last one is shifted back so that it keeps
 * the full size (tests derive row/page/region counts from win_size once and
 * must not see a smaller window). Every tile gets an equal share of
 * test_secs. At each iteration boundary cover_advance() moves on by at most
 * ONE tile once its share has run out -- a test slower than its share
 * therefore does not skip tiles, it ends before the last ones, and the
 * logged coverage says so instead of pretending 100 %.
 * A tile only counts once at least one iteration on it has COMPLETED
 * (booked when the walk leaves it, or in cover_end()); an iteration cut
 * off by the deadline verified only part of it.
 * The start tile comes from mix64(seed) (same rule as everywhere a seed
 * becomes an address), so an aborted invocation does not always leave the
 * same end of the chunk unchecked. */
typedef struct {
    size_t   win;     /* window size in bytes, <= ctx->size          */
    size_t   align;   /* offset granularity in bytes                 */
    size_t   ntiles;  /* 0 = mode off, window stays where it is      */
    size_t   nvisit;  /* tiles to visit in this invocation           */
    size_t   first;   /* tile the walk starts at                     */
    size_t   entered; /* tiles entered so far                        */
    size_t   cur;     /* tile the window is on                       */
    uint64_t iter0;   /* iteration that entered it                   */
} CoverWalk;

static size_t cover_tile_offset(const ThreadCtx *ctx, const CoverWalk *cw,
                                size_t tile)
{
    size_t off = tile * cw->win;
    if (off > ctx->size - cw->win) off = ctx->size - cw->win;
    off -= off % cw->align;
    return off;
}

/* Bytes of the chunk a tile adds. Tiles are counted as the disjoint
 * partition [tile*win, (tile+1)*win), the shifted last one up to its real
 * end -- the sum over all tiles is the chunk minus the < align bytes the
 * alignment of the last tile leaves out. */
static size_t cover_tile_share(const ThreadCtx *ctx, const CoverWalk *cw,
                               size_t tile)
{
    size_t start = tile * cw->win;
    size_t end   = (tile + 1 < cw->ntiles)
                 ? start + cw->win
                 : cover_tile_offset(ctx, cw, tile) + cw->win;
    return (end > start) ? end - start : 0;
}

/* Starts the walk and returns the offset of the first tile. nvisit = how
 * many tiles to visit, 0 = all of them (full coverage mode); the size scale
 * visits g_size_scale consecutive ones. */
static size_t cover_begin(ThreadCtx *ctx, CoverWalk *cw, size_t window_bytes,
                          size_t align, size_t nvisit)
{
    cw->win     = (window_bytes < ctx->size) ? window_bytes : ctx->size;
    cw->align   = align;
    cw->ntiles  = (ctx->size + cw->win - 1) / cw->win;
    cw->nvisit  = (nvisit == 0 || nvisit > cw->ntiles) ? cw->ntiles : nvisit;
    cw->first   = (size_t)(mix64(ctx->seed) % (uint64_t)cw->ntiles);
    cw->entered = 1;
    cw->cur     = cw->first;
    cw->iter0   = 0;
    ctx->cov_used  = 1;
    ctx->cov_bytes = 0;
    return cover_tile_offset(ctx, cw, cw->first);
}

/* Called at the start of iteration `iter`, i.e. after iteration iter-1 has
 * completed. Returns 1 and updates *offset if the window moved on. */
static int cover_advance(ThreadCtx *ctx, CoverWalk *cw, uint64_t iter,
                         size_t *offset)
{
    if (cw->ntiles == 0 || cw->entered >= cw->nvisit ||
        !ctx->use_deadline || ctx->run_secs <= 0)
        return 0;
    double elapsed = (double)ctx->run_secs - deadline_remaining(&ctx->deadline);
    size_t due = (size_t)(elapsed * (double)cw->nvisit / (double)ctx->run_secs) + 1;
    if (due <= cw->entered || iter <= cw->iter0) return 0;
    ctx->cov_bytes += cover_tile_share(ctx, cw, cw->cur);
    cw->cur   = (cw->first + cw->entered) % cw->ntiles;
    cw->iter0 = iter;
    cw->entered++;
    *offset = cover_tile_offset(ctx, cw, cw->cur);
    return 1;
}

/* At the end of the test: books the tile the window is on if an iteration
 * on it completed. `iter` = completed iterations (the exit labels sit
 * after the loop, an aborted iteration never reaches iter++). */
static void cover_end(ThreadCtx *ctx, const CoverWalk *cw, uint64_t iter)
{
    if (cw->ntiles && iter > cw->iter0)
        ctx->cov_bytes += cover_tile_share(ctx, cw, cw->cur);
}

/* compute_stress_window(), or the first tile of a walk: over the whole
 * chunk in full coverage mode, over g_size_scale positions with the size
 * scale (see there). The window size is the same in all cases. */
static void stress_window_begin(ThreadCtx *ctx, CoverWalk *cw,
                                size_t window_bytes, size_t *out_offset,
                                size_t *out_size)
{
    memset(cw, 0, sizeof(*cw));   /* ntiles = 0: no walk */
    if (!g_full_coverage && g_size_scale <= 1) {
        compute_stress_window(ctx, window_bytes, out_offset, out_size);
        return;
    }
    *out_offset = cover_begin(ctx, cw, window_bytes, DRAM_ROW,
                              g_full_coverage ? 0 : (size_t)g_size_scale);
    *out_size   = cw->win;
}

/* Likely cause + possible fix per test - a mirror of the table "What the
 * test name reveals on an error" in misc/Details.md, so that it no longer has to be
 * looked up manually. Exact string comparison (no prefix heuristic), since
 * e.g. "SSO" would otherwise wrongly match all four SSOToggle phases.
 * Sub-variants
 * (NTBurstFlushInv, SubChPairHi/Lo/SwHi/SwLo, ActBurstAgg) are therefore
 * listed explicitly
 * instead of derived via a prefix.
 *
 * The fix is split into 3 subcategories:
 *   timings    - which timing(s) may be at fault
 *   voltages   - which voltages can possibly be adjusted
 *   misc       - other things (FCLK, cooling, etc.)
 *
 * A fourth category "resistance" (RTT/ProcODT etc.) existed for a while but
 * was removed again (v0.10.3) -- too dependent on the individual board/IC to
 * make useful blanket suggestions for it. Since v0.12.1 misc names the
 * resistance a test reacted to where a colleague's resistance tests showed
 * one (RdRdStress, RMWStorm, SubChannelPair, RandomRowMix, WriteFlood,
 * BidirectFabric): which knob, not which value or direction. */
typedef struct {
    const char *name;
    const char *cause;
    const char *timings;
    const char *voltages;
    const char *misc;
} DiagEntry;

static const DiagEntry DIAGNOSIS[] = {
    { "DependentChain",     "Latency marginal",
                       "tCL +2 / tRCD +2",
                       "VDD(Q) +0.02V", "" },
    { "PointerChase",     "Latency marginal",
                       "tCL +2 / tRCD +2",
                       "VDD(Q) +0.02V / VDDP +0.02V", "" },
    /* v0.8.0: SSOToggle logs the name of the active pattern phase instead of
     * the test name -- the four patterns indicate different causes. Same
     * approach as with SubChPairHi/Lo and NTBurstFlushInv. SSOCheck used to
     * read "write-DBI decision threshold"; DDR5 has no DBI (see sso_word()).
     * SSOSolidInv is the phase SSOFullSwing replaced, kept for older logs. */
    { "SSOSolid",     "Signal integrity - every DQ line toggling each beat (ISI, opposing nibbles)",
                       "",
                       "VDDQ +0.02V / VDDIO +0.02V",
                       "" },
    { "SSOSolidInv",  "Signal integrity - every DQ line toggling each beat (ISI, opposing nibbles)",
                       "",
                       "VDDQ +0.02V / VDDIO +0.02V",
                       "" },
    { "SSOFullSwing", "Signal integrity - all DQ lines switching together (maximum current step, SSO)",
                       "",
                       "VDDQ +0.02V / VDDIO +0.02V",
                       "" },
    { "SSOVictim",    "Crosstalk between neighbouring DQ lines",
                       "",
                       "VDDQ +0.02V",
                       "" },
    { "SSOCheck",     "Crosstalk - every DQ line against both neighbours (checkerboard, also cell coupling)",
                       "",
                       "VDDQ +0.02V / VDDIO +0.02V",
                       "" },
    { "PMICLoadStep",     "Voltage droop under load transients - regulator cannot follow",
                       "",
                       "VDD/VDDQ +0.02V",
                       "Raise VDDIO slightly; note the PMIC voltage lock on some kits" },
    /* v0.9.3: cause and fix used to contradict each other -- the cause names
     * the address/command path, the fix named only the activate-rate brakes.
     * v0.12.0 (review 14.11.2026): the "address-bit / dual-channel
     * interleave" reading is not backed by measurement. Read in bit-reversed
     * order behaves like a random order at the bus (no bank signal, Zen 4/5
     * hash the bank bits), and the fastest-changing bits sit above the 2 MiB
     * page and only pick a physical frame. What is the test's own is the
     * bit-reversed write pass: every 8-byte store misses the cache, one DRAM
     * read plus one full write per store (16 threads: ~1.1 billion ACT/s in
     * that phase; averaged over the test 825-855 million/s, second behind
     * RandomRowMix). The timing line stays, it already targeted the
     * activate rate. */
    { "AddrBitReverse",  "Scattered reads + bit-reversed scattered writes (read + write per store, very high activate rate)",
                       "tCL +2 / tRCD +2; against the activate rate tRRD_L +2, last tRRD_S +2 / tFAW +8",
                       "VDDIO +0.02V, VDD(Q) +0.02V, VDDP +0.02V",
                       "" },
    /* v0.9.3: was "write-combining buffer error", which does not describe
     * this test -- it runs locked RMW on normal cacheable memory
     * (__atomic_fetch_*), not NT stores, so no write-combining buffer is
     * involved at all. What it does produce is a read and a write-back on
     * the same line over and over: read/write turnaround plus write
     * recovery. */
    { "RMWStorm",     "Read-modify-write on the same line - turnaround and write recovery",
                       "tWR +6, tWTR_S/tWTR_L +2, tRDWR/tWRRD +2",
                       "VDD(Q) +0.02V",
                       "Resistances: DRAM DQ drive strength (also RttNomRd)" },
    /* v0.9.3: the whole activate family (RowActSweep, FullRowConflict, RowHopping,
     * ActBurst, QueueOverflow, SameBankCycle) now carries the temperature hint.
     * Charge restore and sense-amp settling are temperature dependent on all
     * of them; previously only SameBankCycle said so.
     *
     * v0.11.0: tRRD_S and tFAW moved to the end (here and in RowActSweep,
     * RowHopping, AddrBitReverse). In the timing sweep (Preset 50, 9800X3D,
     * 6000 MT/s) tRRD_S -3 and tFAW down to 8 never produced an error, while
     * tRRD_L -2 broke every test within seconds. QueueOverflow was the only
     * test to fail at the edge of tRC (-17; -18 broke 22 tests), hence tRC
     * first. */
    { "QueueOverflow",  "IMC command-queue overflow",
                       "tRC +2, tRRD_L +2, last tRRD_S +2 / tFAW +8",
                       "", "Lower RAM temperature (airflow)" },
    { "LLCEvict",   "Data corruption on cache write-back + read-back under heavy bus load (no single timing isolated)",
                       "tWTR_S +2 / tWTR_L +2",
                       "VDD(Q) +0.02V / VDDP +0.02V", "" },
    { "WriteFlood",   "IMC write-queue overflow under sustained write pressure",
                       "tWR +6, tCCDL_WR2 +4",
                       "", "Resistances: ProcDqDs / RttWr" },
    { "FabricFlood",    "FCLK marginal - Fabric unstable/in error correction",
                       "",
                       "SoC Voltage +/-0.02V", "FCLK -33 MHz; reduce PBO/CO" },
    /* v0.12.1: DRAM timings added, FCLK stays. Air-cooled 9800X3D (FCLK
     * untouched), 21.12.2026: ProdCons failed 6 of 8 passes at tRP -9 and
     * 5 of 8 at tCL -2 (5800 MT/s, VDD/VDDQ +0.04 V), every flip a single
     * DQ lane (lane 1 resp. DQ3); 0 of 8 at tRAS -13 and tRP -8. */
    { "ProdCons",     "FCLK marginal - Fabric unstable/in error correction",
                       "tRP +2, tCL +2",
                       "SoC Voltage +/-0.02V", "FCLK -33 MHz; reduce PBO/CO" },
    { "SharedChain",     "FCLK marginal - retry capacity exceeded",
                       "",
                       "SoC Voltage +/-0.02V", "FCLK -33 MHz; reduce PBO/CO" },
    { "BidirectFabric",    "FCLK marginal - retry capacity exceeded",
                       "",
                       "SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V",
                       "FCLK -33 MHz; reduce PBO/CO; resistances: ProcODT against VDDIO (adjust in opposite directions)" },
    { "FalseShare",   "FCLK marginal - retry capacity exceeded",
                       "",
                       "SoC Voltage +/-0.02V", "FCLK -33 MHz; reduce PBO/CO" },
    /* v0.8.1: CCDCross only applies to multi-CCD CPUs and exercises the
     * longest coherency path there (CCD -> IOD -> CCD). An error here with
     * the remaining FCLK tests clean points at the IOD share rather than at
     * the fabric clock in general.
     * v0.9.3: the two VDDG rails added, they feed the CCD and IOD fabric
     * halves.
     * v0.12.4: DRAM timings added and VDDIO back in. It had been removed in
     * v0.9.3 because this path "never touches DRAM", which is wrong: the
     * producer flushes every slot right after the store, so each dirty line
     * is written back to DRAM (UMC counters with emulated L3 domains on a
     * 9800X3D: 459 million CAS reads/s and 448 million CAS writes/s, 61 %
     * bus). The timings are those of ProdCons, which has the same access
     * scheme; on a multi-CCD CPU they are not measured yet. */
    { "CCDCross",     "FCLK/IOD marginal - cross-CCD coherency path unstable",
                       "tRP +2, tCL +2",
                       "SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V, VDDIO +0.02V",
                       "FCLK -33 MHz; check UCLK=MCLK coupling; reduce PBO/CO" },
    /* v0.12.0: renamed from FourActWindow. 567 million ACT/s at 16 threads,
     * 38 % of the bound from tRRD_S and tFAW: the activate window is never
     * reached (review of tests 10-14). The cause names what the test does;
     * the timing line stays until the sweep says more. */
    { "RowActSweep",     "Row activate/precharge under a high activate rate (one line per row)",
                       "tRC +1, tRRD_L +2, last tRRD_S +2 / tFAW +8",
                       "VPP +0.02V", "Lower RAM temperature (airflow)" },
    /* v0.12.0: tCCDL_WR removed. The AM5 controller does not use the data
     * mask: UMC counters show one CAS read plus one full CAS write per
     * partial NT store, so no masked write and no on-die-ECC RMW reaches the
     * DRAM (see test_partialwrite()). AM4 (5800X3D, Data Fabric counters,
     * reads and writes counted together) shows the same: two transfers per
     * partial NT store, as many as a normal store. What remains is a
     * write-to-read switch per line in the same bank group; the timing
     * sweep fails it at tWTR_L -5 after 1 s. */
    { "PartialWrite",       "Write-to-read switch on every line (IMC merges the partial store: read + full write)",
                       "tWTR_L +2, tWTR_S +2, tWR +6",
                       "VDD(Q) +0.02V", "" },
    /* v0.9.3: tRFC added on both retention tests, and VDD on REFIBoundary
     * (today HotRetain)
     * (SoakRetain already had it). Too long a tREFI and too short a tRFC
     * produce the same signature -- in the first case the cell is refreshed
     * too late, in the second the refresh is cut off before the charge is
     * restored. Neither is distinguishable from the error data, so both
     * belong in the suggestion. VDD is the retention knob itself: the cell
     * is charged to VDD, so a higher VDD is a larger charge packet and a
     * longer time until the sense amp can no longer tell it apart from a
     * zero. */
    { "HotRetain",      "Retention at full heat - tREFI too long for the weakest cells",
                       "tREFI -5000, tRFC +15",
                       "VDD +0.02V", "Lower RAM temperature (airflow)" },
    /* The test up to v0.10.7 (busy waits on a 4 MiB window), kept for older
     * logs. */
    { "REFIBoundary",   "Retention (temperature-dependent)",
                       "tREFI -5000, tRFC +15",
                       "VDD +0.02V", "Lower RAM temperature (airflow)" },
    /* v0.8.1: SoakRetain hits the same axis as REFIBoundary, but on the second
     * scale -- hence a considerably larger tREFI step than there. v0.11.0:
     * HotRetain rests past tREFW as well, at full heat, while
     * SoakRetain rests longer at half the heat. The two steps are kept
     * until there are hits to compare. */
    { "SoakRetain",   "Retention over seconds - tREFI stretched too far for weak cells",
                       "tREFI -10000 (or back to 32768), tRFC +15",
                       "VDD +0.02V", "Lower RAM temperature (airflow)" },
    { "BusTurnaround",      "Bus collision on direction switch",
                       "tRDWR / tWRRD +2",
                       "", "" },
    /* v0.12.0: rewritten from the timing sweep. RdRdStress is an
     * activate-heavy random read test (1.45 reads per activate), not a
     * tRDRD test: at tRDRD_SCL -3 it passed while six others failed; at
     * tRCD -3 it fails after 2 s, at tRP -9 and tRAS -13 within a pass.
     * Dense back-to-back reads come from streaming, not from here. */
    { "RdRdStress",      "Row activate/precharge under dense random reads",
                       "tRCD +2, tRP +2, tRAS +2",
                       "", "Resistances: DRAM DQ drive strength (also RttNomRd)" },
    /* v0.12.0: renamed from WrWrStress. Not a write-write test: 72 % of the
     * time random reads, every 8-byte store costs a DRAM read plus a full
     * line write, 2.5 reads per write and the highest activate rate of the
     * measured tests (1.1 billion/s at 16 threads, review of tests 10-14).
     * In the timing sweep tWRWR_SCL went down to 1 without a hit, while the
     * test fails at most settings that break anything (tCL -2 at +0.06 V:
     * the only one). The cause names what the test does. Timing line
     * like RdRdStress: the load is random reads that open a new row
     * almost every time, so tRCD/tRP/tRAS instead of tWRWR/tCCDL_WR2
     * (tWRWR_SCL goes down to 1 without a hit on the Hynix kits measured,
     * so it does not belong here either way). */
    { "RandomRowMix",      "Row activate/precharge under random reads and partial-line stores (highest activate rate)",
                       "tRCD +2, tRP +2, tRAS +2",
                       "", "Resistances: ProcDqDs / RttWr" },
    /* v0.11.0: cause weakened. In the timing sweep tRP -9, tRAS -13 and
     * tRC -18 each broke ~20 tests, FullRowConflict not among them (Apollo
     * system at tRP -4: one hit after 119 s). As the only failing test it
     * still points at the row cycle, next to others it says little.
     * v0.12.0: cause text without "same-bank access". On the measured AM5
     * mapping no pair lands in the same bank in another row (0.0 %,
     * review of tests 15-19); the test writes paired 4 KiB pages with
     * inverse patterns and reads them back column-wise. The timing line
     * stays until the sweep says more.
     * v0.12.0, after the row offset rotation (0a76c45): on the air-cooled
     * 9800X3D it fails on its own at tRP -9 (3 of 4 passes) and tRAS -13
     * (4 of 4), where the old version passed all 8; every error was stored
     * wrong (re-read 0/8/0). A real same-bank partner (page ^ 0x84000)
     * added nothing (tRP -9 0 of 4), so the cause stays without bank
     * conflict and the timing line now has its evidence. */
    { "FullRowConflict",    "Data corruption in paired 4K pages with inverse patterns",
                       "tRP/tRAS +1 and tRC +1/2",
                       "VPP +0.02V", "Lower RAM temperature (airflow)" },
    { "TLBWalk",    "General data corruption (sequential write, sparse random read-back)",
                       "tCL +2, tRCD/tRP +2",
                       "VDD(Q) +0.02V", "" },
    /* v0.12.0: same load as WriteFlood (review of tests 25-29), so the same
     * diagnosis. The old "refresh cycle too short / tRFC +15" had no basis:
     * no flush, nothing refresh related, tRFC -15 stays clean. */
    { "NTBurstFlush",     "IMC write-queue overflow under sustained write pressure (same load as WriteFlood)",
                       "tWR +6, tCCDL_WR2 +4",
                       "", "" },
    { "NTBurstFlushInv",  "IMC write-queue overflow under sustained write pressure (same load as WriteFlood)",
                       "tWR +6, tCCDL_WR2 +4",
                       "", "" },
    { "RowHopping",     "Row activate/precharge under 4K page writes and column-wise reads",
                       "tRAS/tRC +1, tRRD_L +2, last tRRD_S +2 / tFAW +8",
                       "VPP +0.02V", "Lower RAM temperature (airflow)" },
    /* v0.9.3: the old suggestion "Align sub-channel timings" was not
     * actionable -- AM5 drives both sub-channels of a DIMM from one set of
     * timings, there is nothing to align, and the test cannot tell the two
     * apart either (a DDR5 cache line comes from ONE sub-channel, so which
     * one carried it is decided by the address, not by the byte lane). What
     * the test really does is run two independent streams over the two
     * buffer halves simultaneously.
     * v0.12.0 (review 14.11.2026): the cause text still said "sub-channel
     * synchronization" and the _SD/_DD hint claimed rank/DIMM interleaving.
     * Neither holds: both halves lie in the same contiguous chunk and each
     * spreads over all channels, sub-channels and ranks by its physical
     * address, like every multi-threaded test. With 16 threads the test is
     * indistinguishable from RandomData at the bus (CAS read/write 2.01 vs
     * 2.01, 71 vs 71 % utilisation). Cause and timing line now say that.
     * The DQ analysis resolves the rest: everything inside one byte lane
     * means one device or one pin and no timing will fix it, spread over all
     * four lanes means a genuine timing/voltage marginal. */
    { "SubChPairHi",    "General data corruption under two interleaved random-data streams",
                       "tCL +2 / tRCD +2",
                       "VDDQ/VDDIO +0.02V",
                       "Read the DQ analysis below; resistances: RttNomRd" },
    { "SubChPairLo",    "General data corruption under two interleaved random-data streams",
                       "tCL +2 / tRCD +2",
                       "VDDQ/VDDIO +0.02V",
                       "Read the DQ analysis below; resistances: RttNomRd" },
    { "SubChPairSwHi",  "General data corruption under two interleaved random-data streams",
                       "tCL +2 / tRCD +2",
                       "VDDQ/VDDIO +0.02V",
                       "Read the DQ analysis below; resistances: RttNomRd" },
    { "SubChPairSwLo",  "General data corruption under two interleaved random-data streams",
                       "tCL +2 / tRCD +2",
                       "VDDQ/VDDIO +0.02V",
                       "Read the DQ analysis below; resistances: RttNomRd" },
    { "ActBurst",     "Row cycle marginal in one bank - sense amp/charge restore under maximum activate rate",
                       "tRP +2, tRAS +2, tRC +2",
                       "Slightly raise VPP/VDD", "Lower RAM temperature (airflow)" },
    /* v0.12.1: the two hammered lines of ActBurst, logged apart from the
     * other lines of the bank set (review of tests 20-24, point 68). */
    { "ActBurstAgg",  "Row cycle marginal on the hammered rows themselves - restore/precharge cut short under maximum activate rate",
                       "tRP +2, tRAS +2, tRC +2",
                       "Slightly raise VPP/VDD", "Lower RAM temperature (airflow)" },
    { "RandomData",       "General data corruption, broad timing spectrum",
                       "Loosen primary timings and retest individual tests",
                       "Slightly raise VDD/VDDQ", "" },
    /* v0.11.0: tRFC first. Timing sweep (Preset 50, 9800X3D, 6000 MT/s):
     * tRFC -15 failed SameBankCycle alone, in both passes within 1-2 s --
     * every word of one cache line garbage on a single byte lane. The test
     * keeps one bank permanently busy, so the first activate after a refresh
     * lands in it right at the end of tRFC. NTBurstFlush and REFIBoundary,
     * which name tRFC as well, stayed clean. The row cycle stays second:
     * tRP -9, tRAS -13 and tRC -18 did not hit SameBankCycle at all. */
    { "SameBankCycle",     "Refresh cycle too short (activate into a bank still refreshing); less likely row cycle within one bank too short",
                       "tRFC +15; tRP +2, tRAS +2 (tRC follows), tRCD +2",
                       "VDD +0.02V, VPP +0.02V", "Lower RAM temperature (airflow)" },
};
#define NUM_DIAGNOSIS (sizeof(DIAGNOSIS) / sizeof(DIAGNOSIS[0]))

static const char *diagnose_cause(const char *name)
{
    for (size_t i = 0; i < NUM_DIAGNOSIS; i++)
        if (strcmp(name, DIAGNOSIS[i].name) == 0)
            return DIAGNOSIS[i].cause;
    return "Unknown test - see README for details";
}

/* Returns the diagnosis entry for name, or NULL if not found. Empty fields
 * ("") mean "not filled in yet" - the caller displays "-" for those instead
 * of an empty line. */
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

/* Formats a GB/s value with ',' instead of '.' as the decimal separator for
 * the result CSV (German number format, matching the ';' separator).
 * snprintf() itself stays locale-independent (always uses '.'), hence a
 * simple post-processing step here instead of setlocale(). */
static void format_speed_de_csv(double gbps, char *out, size_t outsz)
{
    snprintf(out, outsz, "%.1f", gbps);
    for (char *p = out; *p; p++)
        if (*p == '.') *p = ',';
}

/* v0.8.15: `recon` marks an expected value that was reconstructed from the
 * word read instead of being known before the write (ProdCons, see the
 * comment on Error.exp_reconstructed). Everything else is unchanged --
 * log_error() below keeps the old five-argument signature that all other
 * ~40 call sites use. */
/* Re-read of the failing word. v0.10.6, from the reread-experiment test
 * build of 07.10.2026.
 *
 * A failing compare only says that the word read differs from the word
 * written -- not whether it went wrong on the way into the DRAM or on the way
 * out. reread_word() answers that for the one word at hand: it throws the
 * line out of the cache (clflush + mfence) and fetches it from the DRAM
 * again, RR_READS times, and counts what comes back.
 *   all reads correct  -> the DRAM holds the right value, the first read was
 *                         wrong: read path.
 *   mixed              -> the read path is marginal for exactly this data.
 *   all the same wrong -> the wrong value is stored. That is a write-path
 *                         error or a cell -- OR a read error that got baked
 *                         in: a test that stores into only part of a line
 *                         first fetches the line (RFO), and a flip in the
 *                         part it does not overwrite is written back later.
 *                         So only the first two outcomes are unambiguous.
 * The re-read does not repeat the test's access pattern (the other threads
 * keep up their load, see below); that does not matter for the question
 * asked, since a stored error stays stored whatever the bus does.
 *
 * Partial-line writes known so far: PartialWrite, RMWStorm, FalseShare, and
 * RandomRowMix (8-byte cacheable stores). On a tester's 8700F the same fault came
 * out of RandomRowMix once as 8/0/0 and once as 0/8/0 -- the RFO bake-in seen on
 * real hardware. LLCEvict writes whole lines, its "same wrong" is a stored
 * error. The other tests are not audited for this, so the result stays a
 * count and carries no verdict.
 *
 * It runs in the worker before g_mutex is taken and before g_stop is set, so
 * the other threads keep up their load meanwhile. The test stops at its first
 * error anyway, hence nothing before that error behaves differently from a
 * build without the re-read. Callers pass the address only where no other thread can
 * write the word (FalseShare: every thread owns its lane; SharedChain: the
 * shared pattern is fixed for the process lifetime). ProdCons and CCDCross
 * pass none -- their expected value is reconstructed and another thread
 * keeps producing into the slot. */
#define RR_READS 8

typedef struct {
    uint8_t n, ok, same;
} Reread;

static void reread_word(const volatile uint64_t *addr, uint64_t exp,
                        uint64_t got, Reread *rr)
{
    rr->n = rr->ok = rr->same = 0;
    for (int k = 0; k < RR_READS; k++) {
        _mm_clflush((const void *)addr);
        _mm_mfence();
        uint64_t v = *addr;
        rr->n++;
        if (v == exp)      rr->ok++;
        else if (v == got) rr->same++;
    }
}

/* "  rr=<correct>/<same wrong>/<other wrong>", empty without a re-read. The
 * field is appended at the END of the ERROR line: the log recovery and
 * misc/dq_analysis.py only match the start of the line. */
static const char *rr_field(const Reread *rr, char *buf, size_t sz)
{
    if (!rr || !rr->n)
        buf[0] = '\0';
    else
        snprintf(buf, sz, "  rr=%u/%u/%u", (unsigned)rr->ok,
                 (unsigned)rr->same, (unsigned)(rr->n - rr->ok - rr->same));
    return buf;
}

static void log_error_core(int tid, const char *name, uint64_t off,
                           uint64_t exp, uint64_t got, int recon,
                           const Reread *rr)
{
    char rrbuf[32];

    rr_field(rr, rrbuf, sizeof(rrbuf));
    pthread_mutex_lock(&g_mutex);
    g_errors++;

    if (g_errlog_idx < MAX_ERRORS) {
        g_errlog[g_errlog_idx].address_offset    = off;
        g_errlog[g_errlog_idx].expected          = exp;
        g_errlog[g_errlog_idx].actual            = got;
        g_errlog[g_errlog_idx].test_name         = name;
        g_errlog[g_errlog_idx].thread_id         = tid;
        g_errlog[g_errlog_idx].exp_reconstructed = recon;
        g_errlog[g_errlog_idx].rr_n              = rr ? rr->n    : 0;
        g_errlog[g_errlog_idx].rr_ok             = rr ? rr->ok   : 0;
        g_errlog[g_errlog_idx].rr_same           = rr ? rr->same : 0;
        g_errlog_idx++;
    }

    if (g_logfile) {
        fprintf(g_logfile,
                "ERROR  T%-2d  %-15s  offset=0x%016" PRIx64
                "  exp%s=0x%016" PRIx64 "  got=0x%016" PRIx64 "%s\n",
                tid, name, off, recon ? "~" : "", exp, got, rrbuf);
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

        /* v5.5: flush stdout explicitly BEFORE we write to stderr --
         * makes sure that any remainder of the last progress line still
         * pending under the mutex but not yet passed through to the console
         * (print_progress() holds the same g_mutex) is guaranteed to be
         * written completely before the [FAIL] block follows. */
        fflush(stdout);
        /* v5.13: offset/expect/got are raw data for troubleshooting and
         * hidden by default (see g_expert_mode above) - cause/fix stay
         * visible regardless, since that is the actually helpful, directly
         * actionable information. */
        fprintf(stderr,
                "\n\033[1;31m"
                "[FAIL] First error detected! Stopping all threads.\n"
                "       Time    : %s\n"
                "       Test    : %s\n"
                "       Thread  : %d\n",
                ts, name, tid);
        if (g_expert_mode) {
            fprintf(stderr,
                    "       Offset  : 0x%016" PRIx64 "\n"
                    "       Expect  : 0x%016" PRIx64 "%s\n"
                    "       Got     : 0x%016" PRIx64 "\n",
                    off, exp, recon ? "  (reconstructed)" : "", got);
            if (rr && rr->n)
                fprintf(stderr,
                        "       Re-read : %u correct, %u same wrong, %u other"
                        "  (of %u flushed reads)\n",
                        (unsigned)rr->ok, (unsigned)rr->same,
                        (unsigned)(rr->n - rr->ok - rr->same),
                        (unsigned)rr->n);
        }
        fprintf(stderr,
                "       Cause   : %s\n"
                "       Fix:\n"
                "         Timings   : %s\n"
                "         Voltages  : %s\n"
                "         Misc      : %s\n"
                "       Log     : %s\n"
                "\033[0m",
                cause, timings, voltages, misc, g_logpath);
        fflush(stderr);

        if (g_logfile) {
            fprintf(g_logfile, "FAIL   T%-2d  %-15s  offset=0x%016" PRIx64
                    "  exp%s=0x%016" PRIx64 "  got=0x%016" PRIx64
                    "%s  time=%s\n"
                    "       Suspected cause: %s\n"
                    "       Possible fix:\n"
                    "         Timings   : %s\n"
                    "         Voltages  : %s\n"
                    "         Misc      : %s\n",
                    tid, name, off, recon ? "~" : "", exp, got, rrbuf, ts,
                    cause, timings, voltages, misc);
            log_sync();
        }
        g_stop = 1;
    }

    pthread_mutex_unlock(&g_mutex);
}

static void log_error_ex(int tid, const char *name, uint64_t off,
                         uint64_t exp, uint64_t got, int recon)
{
    log_error_core(tid, name, off, exp, got, recon, NULL);
}

/* `addr` is the word the caller just read as `got`; it is re-read here (see
 * reread_word()). */
static void log_error(int tid, const char *name, uint64_t off,
                      uint64_t exp, uint64_t got,
                      const volatile uint64_t *addr)
{
    Reread rr;

    reread_word(addr, exp, got, &rr);
    log_error_core(tid, name, off, exp, got, 0, &rr);
}

/* -------------------------------------------------------------------------
 * DQ analysis of the collected errors
 * ---------------------------------------------------------------------- */
/* v0.8.15. Where a bit flipped is more diagnostic than what it flipped to,
 * and the information was already sitting unused in g_errlog[].
 *
 * On a DDR5 subchannel the data bus is 32 bits wide, so a 64-bit word is
 * transferred in two beats: byte i and byte i+4 of the word ride the SAME DQ
 * byte lane, bit b and bit b+32 the same DQ pin. Folding the difference
 * expected^actual modulo 32 therefore maps every flip back onto the physical
 * pin that carried it.
 *
 * That separates the two failure classes that look identical in a plain
 * error list:
 *   - everything in one byte lane, mostly on one bit -> one pin or one
 *     device is marginal; timings will not fix it.
 *   - spread over all four lanes -> a genuine timing/voltage marginal.
 * Evaluated over 53 tester logs: 96% of all errors (ProdCons excluded)
 * stayed inside a single byte lane, and one machine put 37 of 37 errors on
 * bit 28/60 -- i.e. on one pin, across four runs, three days and ten
 * different tests.
 *
 * ProdCons and CCDCross entries are excluded: their expected value is
 * reconstructed from the word read, so expected^actual is the avalanche of
 * the check field and not the flip (see Error.exp_reconstructed).
 *
 * v0.9.9: the beat. The fold above throws away WHICH beat carried a flip, and
 * that is known too. A 64-byte line is one BL16 burst of 16 beats x 4 bytes;
 * word w of the line (offset bits 3-5) rides beats 2w and 2w+1, its low half
 * on the even beat, its high half on the odd one. Every logged offset is
 * relative to a 64-byte aligned base (ctx->buf, a DRAM_ROW aligned window, a
 * line-aligned shared region), so bits 3-5 are the word in the line. Over the
 * corpus that separated three things the pin alone does not:
 *   - beat parity: on a tester's 8700F DQ1 failed 0 times on an even and
 *     47 times on an odd beat, across 21 tests -- one edge of one pin.
 *   - level on the beat before: for an odd beat that is the same pin in the
 *     low half of the same word, so it is in the expected value. Same
 *     machine: DQ1 failed after the pin changed level (42/47), DQ31 while it
 *     held it (33/35, data toggles it 44%) -- slow edge vs crosstalk/Vref.
 *   - burst position: one tester's v0.8.7 logs put 59 of 106 errors on
 *     word 0, the start of the burst.
 * The parity holds for any burst that starts on an even beat; the word
 * position assumes the line is fetched in address order, and which DQS edge
 * "odd" is has not been verified. With data scrambling enabled in the IMC the
 * level statistic would lose its link to the written data (the 8700F numbers
 * suggest it was off there). "DQn" is the controller-side bit of the 32-bit
 * subchannel; board routing swizzles bits within a byte lane, so it is not
 * the DRAM package pin. */

/* Both destinations get byte-identical text -- no color codes here, for the
 * same reason as in the RESULTS block above. `log` may be NULL. */
static void dq_print(FILE *log, const char *fmt, ...)
{
    char    line[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    fputs(line, stdout);
    if (log) fputs(line, log);
}

/* An entry the analysis can read: expected value known before the write, and
 * an actual difference to fold. */
static int dq_usable(const Error *e)
{
    return !e->exp_reconstructed && (e->expected ^ e->actual) != 0;
}

/* Tests that log under a phase or variant name count as ONE test when the
 * analysis asks how many different tests hit a pin. Explicit list for the
 * same reason as in DIAGNOSIS[]: no prefix heuristic over TESTS[]. */
static const char *dq_test_family(const char *name)
{
    if (!name)                             return "?";
    if (strncmp(name, "SSO", 3) == 0)      return "SSOToggle";
    if (strncmp(name, "SubChPair", 9) == 0) return "SubChannelPair";
    if (strncmp(name, "TwoLane", 7) == 0)   return "SubChannelPair";  /* pre-v0.10.7 logs */
    if (strncmp(name, "NTBurstFlush", 12) == 0) return "NTBurstFlush";
    if (strncmp(name, "SeqStorm", 8) == 0)  return "NTBurstFlush";   /* pre-v0.10.7 logs */
    if (strcmp(name, "ActBurstAgg") == 0)   return "ActBurst";
    return name;
}

/* P(X >= k) for X ~ Bin(n, p). The beat and burst verdicts below only speak
 * up below DQ_SIGNIFICANCE -- with 11 flips that takes 11:0 on one beat
 * parity, so a handful of errors never produces a verdict by chance. */
#define DQ_SIGNIFICANCE 0.001
static double dq_binom_tail(unsigned n, unsigned k, double p)
{
    double s = 0.0;

    if (k == 0)   return 1.0;
    if (k > n)    return 0.0;
    if (p >= 1.0) return 1.0;
    if (p <= 0.0) return 0.0;
    for (unsigned i = k; i <= n; i++)
        s += exp(lgamma(n + 1.0) - lgamma(i + 1.0) - lgamma(n - i + 1.0)
                 + (double)i * log(p) + (double)(n - i) * log1p(-p));
    return s;
}

/* Up to this many usable errors the analysis also lists every error on its
 * own line (test, pin, beat, direction). Below the verdict threshold that is
 * all a run can say -- but collected over several logs, a pin that keeps
 * coming back is the same finding the verdict would make from one log. */
#define DQ_LIST_MAX 8

/* v0.9.4: takes the error list and the log as parameters instead of reading
 * g_errlog/g_logfile, so recover_dq_analysis() can feed it a list parsed
 * from an unfinished log. */
static void print_dq_analysis(const Error *errs, unsigned n, FILE *log)
{
    uint64_t lane[4]      = { 0, 0, 0, 0 };  /* errors touching that lane    */
    uint64_t bithist[64]  = { 0 };           /* flips per bit, beat kept     */
    uint64_t pinhist[32];                    /* bithist folded onto the pin  */
    unsigned toggled[32]  = { 0 };           /* odd-beat flips after the pin */
    unsigned held[32]     = { 0 };           /* toggled / held its level     */
    unsigned base_tog[32] = { 0 };           /* usable errors whose expected
                                              * word toggles the pin between
                                              * its two beats                */
    uint64_t tog_all = 0;                    /* the same, summed over pins   */
    unsigned word[8]      = { 0 };           /* errors per word of the line  */
    unsigned wused = 0;                      /* errors counted in word[]     */
    unsigned used = 0, skipped = 0;
    unsigned single_bit = 0, multi_bit = 0;
    unsigned one_lane = 0, to_zero = 0, to_one = 0;
    unsigned beat_slip = 0;                  /* lane carries its other beat  */
    uint64_t total_flips = 0;
    int      order[32];                      /* hit pins, strongest first    */
    unsigned npins = 0;

    for (unsigned i = 0; i < n; i++) {
        const Error *e = &errs[i];
        uint64_t x = e->expected ^ e->actual;
        unsigned lanes_hit = 0, nbits = 0;
        unsigned slip_bytes = 0;
        int      seen_lane[4] = { 0, 0, 0, 0 };

        if (!dq_usable(e)) { skipped++; continue; }
        used++;
        /* ProdCons and CCDCross check word 0 of a slot only (their usable
         * errors exist since v0.12.1, pc_recover()): kept out of the burst
         * word count, else they fake a burst-start finding. */
        if (strcmp(e->test_name, "ProdCons") != 0 &&
            strcmp(e->test_name, "CCDCross") != 0) {
            wused++;
            word[(e->address_offset >> 3) & 7]++;
        }

        for (unsigned b = 0; b < 8; b++) {
            unsigned xb = (unsigned)(x >> (8 * b)) & 0xFF;
            unsigned other = (unsigned)(e->expected >> (8 * (b ^ 4)))
                           ^ (unsigned)(e->expected >> (8 * b));
            if (xb == 0) continue;
            if (xb == (other & 0xFF) && __builtin_popcount(xb) >= 2)
                slip_bytes++;
            if (!seen_lane[b % 4]) { seen_lane[b % 4] = 1; lane[b % 4]++; }
        }
        if (slip_bytes) beat_slip++;
        for (unsigned b = 0; b < 4; b++)
            if (seen_lane[b]) lanes_hit++;
        if (lanes_hit == 1) one_lane++;

        for (unsigned p = 0; p < 32; p++)
            if (((e->expected >> p) ^ (e->expected >> (p + 32))) & 1ULL) {
                base_tog[p]++;
                tog_all++;
            }

        for (unsigned b = 0; b < 64; b++) {
            if (!((x >> b) & 1ULL)) continue;
            bithist[b]++;
            nbits++;
            /* Odd beat: the beat before is the same pin in the low half of
             * the same word, so its level is in the expected value. */
            if (b >= 32) {
                if (((e->expected >> b) ^ (e->expected >> (b - 32))) & 1ULL)
                    toggled[b - 32]++;
                else
                    held[b - 32]++;
            }
        }
        if (nbits == 1) {
            unsigned b = 0;
            while (!((x >> b) & 1ULL)) b++;
            single_bit++;
            /* A direction only means anything for a lone flip. */
            if ((e->expected >> b) & 1ULL) to_zero++;
            else                           to_one++;
        } else {
            multi_bit++;
        }
    }

    if (used == 0) return;

    for (unsigned p = 0; p < 32; p++) {
        pinhist[p]   = bithist[p] + bithist[p + 32];
        total_flips += pinhist[p];
        if (!pinhist[p]) continue;
        /* Insertion by count, ties keep the lower pin first. */
        unsigned k = npins++;
        while (k > 0 && pinhist[order[k - 1]] < pinhist[p]) {
            order[k] = order[k - 1];
            k--;
        }
        order[k] = (int)p;
    }

    dq_print(log, "\n  DQ analysis (%u error(s) usable, %u skipped):\n",
                  used, skipped);
    dq_print(log, "    Byte lanes  :  L0 %-6" PRIu64 " L1 %-6" PRIu64
                  " L2 %-6" PRIu64 " L3 %-6" PRIu64 "\n",
                  lane[0], lane[1], lane[2], lane[3]);

    /* Every hit pin, not just the strongest: across several logs the full
     * set is what gets compared. Four per line, capped for the bus-level
     * corruption case where all 32 light up. */
    {
        char     row[256];
        size_t   pos = 0;
        unsigned shown = npins < 12 ? npins : 12;

        for (unsigned k = 0; k < shown; k++) {
            int  p = order[k];
            char cell[48];

            snprintf(cell, sizeof(cell), "DQ%d %" PRIu64 " (%" PRIu64 "/%" PRIu64 ")",
                     p, pinhist[p], bithist[p], bithist[p + 32]);
            pos += (size_t)snprintf(row + pos, sizeof(row) - pos, "%-20s", cell);
            if (k % 4 == 3 || k + 1 == shown) {
                dq_print(log, "    %s  %s\n",
                              k < 4 ? "DQ pins     :" : "             ", row);
                pos = 0;
            }
        }
        if (npins > shown)
            dq_print(log, "                   +%u more pin(s)\n", npins - shown);
        dq_print(log, "                   flips (even/odd beat), strongest first\n");
    }

    dq_print(log, "    Burst words :  W0 %u  W1 %u  W2 %u  W3 %u  W4 %u  W5 %u"
                  "  W6 %u  W7 %u   (Wn = beats 2n/2n+1)\n",
                  word[0], word[1], word[2], word[3],
                  word[4], word[5], word[6], word[7]);

    /* Level of the pin on the beat before an odd-beat flip, for the three
     * strongest pins, against how often the tests' data toggles a pin
     * between two beats anyway. That base rate comes from the OTHER 31 pins
     * of all usable errors: the failing pin's own words are selected by the
     * effect (a pin that only fails while holding shows "held" in every one
     * of them), while the test data is pin-symmetric -- 0.49-0.51 on every
     * machine of the corpus, also on those with one bad pin. */
    for (unsigned k = 0, lines = 0; k < npins && k < 3; k++) {
        int      p   = order[k];
        unsigned odd = toggled[p] + held[p];

        if (!odd) continue;
        dq_print(log, "    %s  DQ%-2d %u after a toggle, %u after a hold"
                      "   (data toggles a pin %.0f%%)\n",
                      lines++ ? "             " : "Prior beat  :",
                      p, toggled[p], held[p],
                      100.0 * (double)(tog_all - base_tog[p]) / (31.0 * used));
    }

    dq_print(log, "    Flip width  :  %u x single-bit, %u x multi-bit"
                  "   (1->0: %u, 0->1: %u)\n",
                  single_bit, multi_bit, to_zero, to_one);
    dq_print(log, "    Confinement :  %u/%u error(s) inside a single byte lane\n",
                  one_lane, used);
    /* Beat slip: a byte that holds exactly what its lane should carry in
     * the OTHER beat of the word (byte b and b^4 are one lane, two beats).
     * That is a lane latching one UI early or late, i.e. DQS-to-DQ
     * alignment of one device. Replaces v0.9.2's "DBI inverts" (XOR 0xFF),
     * which read the same thing as a misdecoded DBI flag - DDR5 has no DBI.
     * With the beat-complementary SSO patterns both are identical (the
     * 8700F error of 07.09.2026: bytes 0 and 4 swapped); on other data the
     * slip test is the sharper one. At least two flipped bits, otherwise a
     * single-bit error between two beats that differ in one bit would
     * count. Only reported when it occurs. */
    if (beat_slip)
        dq_print(log, "    Beat slip   :  %u/%u error(s) carry the other beat's byte"
                      " in a lane\n", beat_slip, used);

    /* How many different tests found the strongest pin. On the measuring
     * machine ten tests all found DQ28, on a tester's machine 21 tests found the
     * same x8 device -- the list of failed tests reads like ten problems
     * and is one. */
    unsigned fam_all = 0, fam_top = 0, err_top = 0;
    {
        const char *seen[MAX_ERRORS];
        const char *seen_top[MAX_ERRORS];
        uint64_t    mask = npins ? ((1ULL << order[0]) | (1ULL << (order[0] + 32)))
                                 : 0;

        for (unsigned i = 0; i < n; i++) {
            const Error *e = &errs[i];
            const char  *f;
            unsigned     j;

            if (!dq_usable(e)) continue;
            f = dq_test_family(e->test_name);
            for (j = 0; j < fam_all && strcmp(seen[j], f) != 0; j++) ;
            if (j == fam_all) seen[fam_all++] = f;
            if (!((e->expected ^ e->actual) & mask)) continue;
            err_top++;
            for (j = 0; j < fam_top && strcmp(seen_top[j], f) != 0; j++) ;
            if (j == fam_top) seen_top[fam_top++] = f;
        }
        if (fam_all > 1)
            dq_print(log, "    Tests       :  %u different test(s), %u of them"
                          " hit DQ%d\n", fam_all, fam_top, order[0]);
    }

    /* v0.10.6: plain counts, deliberately no verdict -- "same wrong" is
     * ambiguous for tests with partial-line writes (see reread_word()). */
    {
        unsigned rr_all = 0, rr_clean = 0, rr_stored = 0;

        for (unsigned i = 0; i < n; i++) {
            const Error *e = &errs[i];

            if (!dq_usable(e) || !e->rr_n) continue;
            rr_all++;
            if (e->rr_ok == e->rr_n)        rr_clean++;
            else if (e->rr_same == e->rr_n) rr_stored++;
        }
        if (rr_all)
            dq_print(log, "    Re-read     :  %u correct on every re-read, %u"
                          " mixed, %u same wrong value every time (of %u)\n",
                          rr_clean, rr_all - rr_clean - rr_stored, rr_stored,
                          rr_all);
    }

    /* Few errors: no verdict, but each one on its own line. */
    if (used <= DQ_LIST_MAX) {
        unsigned listed = 0;

        for (unsigned i = 0; i < n; i++) {
            const Error *e = &errs[i];
            uint64_t     x = e->expected ^ e->actual;
            unsigned     w = (unsigned)((e->address_offset >> 3) & 7);
            unsigned     flips = 0;
            char         row[192];
            char         rrtxt[40] = "";
            size_t       pos = 0;

            if (!dq_usable(e)) continue;
            if (e->rr_n)
                snprintf(rrtxt, sizeof(rrtxt), "  [re-read %u/%u/%u]",
                         (unsigned)e->rr_ok, (unsigned)e->rr_same,
                         (unsigned)(e->rr_n - e->rr_ok - e->rr_same));
            for (unsigned b = 0; b < 64; b++) {
                if (!((x >> b) & 1ULL)) continue;
                if (++flips > 3) continue;
                pos += (size_t)snprintf(row + pos, sizeof(row) - pos,
                        "%sDQ%d beat %u %s%s", flips > 1 ? ", " : "",
                        b % 32, 2 * w + (b >= 32),
                        ((e->expected >> b) & 1ULL) ? "1->0" : "0->1",
                        b < 32 ? "" :
                        (((e->expected >> b) ^ (e->expected >> (b - 32))) & 1ULL)
                            ? " after toggle" : " after hold");
            }
            if (flips > 3)
                snprintf(row + pos, sizeof(row) - pos, ", +%u more", flips - 3);
            dq_print(log, "    %s  %-15s  %s%s\n",
                          listed++ ? "             " : "Per error   :",
                          e->test_name ? e->test_name : "?", row, rrtxt);
        }
    }

    /* Verdicts. Deliberately only from a sample size where a lane
     * distribution can be told apart from chance -- with four lanes,
     * eight errors landing in one is already p < 1e-4. */
    if (used < 8) {
        dq_print(log, "    => too few errors for a pattern verdict\n");
        return;
    }
    {
        unsigned lanes_used = 0;
        int      only = -1;
        int      top  = npins ? order[0] : -1;

        for (unsigned b = 0; b < 4; b++)
            if (lane[b]) { lanes_used++; only = (int)b; }

        if (lanes_used == 1 && top >= 0 && pinhist[top] * 10 >= total_flips * 8) {
            dq_print(log, "    => all errors on byte lane %d, %.0f%% of them on "
                          "DQ%d (bits %d/%d):\n"
                          "       one DQ pin - points at a defective device or "
                          "pin, not at a timing marginal\n",
                          only,
                          100.0 * (double)pinhist[top] / (double)total_flips,
                          top, top, top + 32);
        } else if (lanes_used == 1) {
            dq_print(log, "    => all errors on byte lane %d (bits %d-%d and "
                          "%d-%d): one byte lane,\n"
                          "       i.e. one device rather than a global timing "
                          "marginal\n",
                          only, only * 8, only * 8 + 7,
                          only * 8 + 32, only * 8 + 39);
        } else if (lanes_used == 4) {
            dq_print(log, "    => spread over all four byte lanes: consistent "
                          "with a timing or\n"
                          "       voltage marginal, not with a single defective "
                          "device\n");
        } else {
            dq_print(log, "    => %u of 4 byte lanes affected - no clear "
                          "single-device pattern\n", lanes_used);
        }
    }

    /* One weak spot found by many tests. */
    if (fam_top >= 3 && err_top * 10 >= used * 8)
        dq_print(log, "    => %u different tests all found DQ%d: one weak spot "
                      "found over and over,\n"
                      "       not %u separate problems - which tests failed "
                      "says little about the timing\n",
                      fam_top, order[0], fam_top);

    /* Beat parity and prior level, per strongest pin. */
    for (unsigned k = 0; k < npins && k < 3; k++) {
        int      p   = order[k];
        uint64_t ev  = bithist[p], od = bithist[p + 32];
        unsigned odd = toggled[p] + held[p];
        double   bt  = (double)(tog_all - base_tog[p]) / (31.0 * used);

        if (2.0 * dq_binom_tail((unsigned)pinhist[p],
                                (unsigned)(ev > od ? ev : od), 0.5) < DQ_SIGNIFICANCE)
            dq_print(log, "    => DQ%d: %" PRIu64 " of %" PRIu64 " flips on %s "
                          "beats - one half of every beat pair,\n"
                          "       i.e. one DQS edge of that pin: consistent "
                          "with duty cycle / edge skew\n",
                          p, ev > od ? ev : od, pinhist[p],
                          ev > od ? "even" : "odd");
        if (dq_binom_tail(odd, toggled[p], bt) < DQ_SIGNIFICANCE)
            dq_print(log, "    => DQ%d fails right after changing level (%u/%u; "
                          "the data toggles a pin %.0f%%):\n"
                          "       slow edge / inter-symbol interference on "
                          "that pin\n",
                          p, toggled[p], odd, 100.0 * bt);
        else if (dq_binom_tail(odd, held[p], 1.0 - bt) < DQ_SIGNIFICANCE)
            dq_print(log, "    => DQ%d fails while holding its level (%u/%u; "
                          "the data holds a pin %.0f%%):\n"
                          "       crosstalk from switching neighbours or a "
                          "Vref offset\n",
                          p, held[p], odd, 100.0 * (1.0 - bt));
    }

    /* Burst start and end, over the tests that check all eight words of a
     * line (all but ProdCons and CCDCross, see above). */
    if (dq_binom_tail(wused, word[0], 1.0 / 8.0) < DQ_SIGNIFICANCE)
        dq_print(log, "    => %u/%u errors in the first word of the burst "
                      "(beats 0-1, 12%% expected):\n"
                      "       burst start - preamble / DQS gating rather than "
                      "the data eye\n", word[0], wused);
    if (dq_binom_tail(wused, word[7], 1.0 / 8.0) < DQ_SIGNIFICANCE)
        dq_print(log, "    => %u/%u errors in the last word of the burst "
                      "(beats 14-15, 12%% expected):\n"
                      "       burst end - postamble / write-to-read turnaround\n",
                      word[7], wused);
}

/* -------------------------------------------------------------------------
 * DQ analysis recovered from an unfinished log
 * ---------------------------------------------------------------------- */
/* v0.9.4. print_dq_analysis() runs at the very end of main(), so a freeze,
 * reboot, BSOD or a closed console window leaves a log full of ERROR lines
 * and no analysis -- 17 of the corpus logs end like that. Ctrl+C is not
 * affected: sig_handler() lets the run fall through to the RESULTS block.
 * v0.10.1: a closed window leaves an ABORTED line (log_abort_line()), which
 * only changes the wording below -- a crash has none.
 * The ERROR lines carry everything the analysis reads (exp, got and the
 * `exp~=` marker), so on the next start the analysis is rebuilt from the
 * file, shown in the menu and appended to that log -- the log is what gets
 * passed on, so the analysis has to end up in it.
 *
 * Only the newest log in ERRORLOG_DIR is considered, and "newest" comes from
 * the timestamp in the file name, not from the mtime: a copied or touched old
 * log must not jump the queue. Tester logs in subfolders are not listed at
 * all. A log is left alone when it contains RESULT: (the run finished and
 * printed its own analysis) or one of the marker lines below (already
 * recovered).
 * v0.12.1: an unfinished log is reported even without an ERROR line (a
 * freeze without errors used to leave no trace in the menu), together with
 * the test that was running (RunTrace). Without usable errors the appended
 * block carries UNFINISHED_MARK instead of DQ_RECOVERED_MARK.
 * Known gap: a second instance started while a first one is still running
 * takes the live log for a crashed one. */
#define DQ_RECOVERED_MARK "DQ analysis recovered from this log"
#define UNFINISHED_MARK   "Unfinished run noted in this log"

/* errorlog_DDMMYY_HHMM.log -> YYMMDDHHMM as a sortable key, 0 = no match.
 * v0.10.5: also errorlog_DDMMYY_HHMM_N.log (N = 2..99, a further run in the
 * same minute, see run_tests()); N is the last two digits of the key. */
static uint64_t errorlog_name_key(const char *name)
{
    unsigned      dd, mo, yy, hh, mi;
    unsigned long n   = 1;
    int           end = 0;

    if (sscanf(name, "errorlog_%2u%2u%2u_%2u%2u%n",
               &dd, &mo, &yy, &hh, &mi, &end) != 5 || end == 0)
        return 0;
    const char *p = name + end;
    if (*p == '_') {
        char *q;
        n = strtoul(p + 1, &q, 10);
        if (q == p + 1 || n < 2 || n > 99) return 0;
        p = q;
    }
    if (strcmp(p, ".log") != 0) return 0;
    return (((((uint64_t)yy * 100 + mo) * 100 + dd) * 100 + hh) * 100 + mi)
           * 100 + n;
}

/* Newest errorlog_*.log directly in ERRORLOG_DIR, as a path for fopen().
 * `best` holds a full d_name/cFileName (256/260 bytes) -- a matching name is
 * only 24 characters, but the compiler cannot know that. */
#define ERRORLOG_NAME_MAX 260
static int find_newest_errorlog(char *out, size_t outsz)
{
    char     best[ERRORLOG_NAME_MAX] = "";
    uint64_t best_key = 0;

#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    HANDLE           h = FindFirstFileA(ERRORLOG_DIR "/errorlog_*.log", &fd);

    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        uint64_t k = errorlog_name_key(fd.cFileName);
        if (k > best_key && !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            best_key = k;
            snprintf(best, sizeof(best), "%s", fd.cFileName);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR           *d = opendir(ERRORLOG_DIR);
    struct dirent *e;

    if (!d) return 0;
    while ((e = readdir(d)) != NULL) {
        uint64_t k = errorlog_name_key(e->d_name);
        if (k > best_key) {
            best_key = k;
            snprintf(best, sizeof(best), "%s", e->d_name);
        }
    }
    closedir(d);
#endif

    if (best_key == 0) return 0;
    snprintf(out, outsz, ERRORLOG_DIR "/%s", best);
    return 1;
}

/* Parses one ERROR line of a log into *e. `name` (16 bytes) receives the test
 * name, e->test_name points to it. `legacy` = the log predates v0.9.9 or has
 * no version line (see errorlog_legacy_recon()). Returns 0 for a line that
 * does not carry everything the analysis reads. */
static int parse_error_line(const char *line, Error *e, char *name, int legacy)
{
    const char *pe, *pg;
    int         recon, tid;
    uint64_t    off;

    /* Test name and offset feed the per-test count and the burst
     * position (v0.9.9). */
    if (sscanf(line, "ERROR T%d %15s offset=0x%" SCNx64,
               &tid, name, &off) != 3)
        return 0;
    pe = strstr(line, "  exp");
    pg = strstr(line, "  got=0x");
    if (!pe || !pg) return 0;
    pe += 5;
    recon = (*pe == '~');
    if (recon) pe++;
    if (strncmp(pe, "=0x", 3) != 0) return 0;
    /* The `~` only exists since v0.8.15 (for CCDCross since v0.9.9).
     * These two are the tests with a reconstructed expected value, so
     * older logs are caught by name. Since v0.12.1 they also log exact
     * values without the `~` (pc_recover()), so newer logs go by the mark. */
    if (legacy && (strstr(line, " ProdCons ") || strstr(line, " CCDCross ")))
        recon = 1;

    e->address_offset    = off;
    e->test_name         = name;
    e->thread_id         = tid;
    e->expected          = strtoull(pe + 3, NULL, 16);
    e->actual            = strtoull(pg + 8, NULL, 16);
    e->exp_reconstructed = recon;
    /* v0.10.6: the field is optional, logs before 0.10.6 and
     * ProdCons/CCDCross lines do not carry it. */
    e->rr_n = e->rr_ok = e->rr_same = 0;
    {
        const char *pr = strstr(pg, "  rr=");
        unsigned    a, b, c;

        if (pr && sscanf(pr, "  rr=%u/%u/%u", &a, &b, &c) == 3 &&
            a + b + c <= 255) {
            e->rr_n    = (uint8_t)(a + b + c);
            e->rr_ok   = (uint8_t)a;
            e->rr_same = (uint8_t)b;
        }
    }
    return 1;
}

/* v0.12.1: where an unfinished run stood, read from the synced START lines
 * ("START  --    <test>  pass p/n, YYYY-MM-DD HH:MM:SS") and the per-test
 * blocks ("Test       : <test>"). Logs before v0.12.1 have no START line;
 * run_trace_text() then says nothing rather than guess. */
#define START_LINE_FMT "START  --    %-15s  pass %d/%d, %s\n"   /* main() */

typedef struct {
    char name[16];      /* test of the last START line, "" = none   */
    char started[24];   /* its date and time                        */
    int  pass, passes;
    int  finished;      /* that test's block followed its START line */
} RunTrace;

static void run_trace_line(RunTrace *rt, const char *line)
{
    char name[16], day[12], clock[12];
    int  pass, passes;

    if (sscanf(line, "START  --    %15s  pass %d/%d, %11s %11s",
               name, &pass, &passes, day, clock) == 5) {
        snprintf(rt->name, sizeof(rt->name), "%s", name);
        snprintf(rt->started, sizeof(rt->started), "%s %s", day, clock);
        rt->pass     = pass;
        rt->passes   = passes;
        rt->finished = 0;
    } else if (rt->name[0] != '\0' &&
               sscanf(line, "Test       : %15s", name) == 1 &&
               strcmp(name, rt->name) == 0) {
        rt->finished = 1;
    }
}

/* One line for the menu and the log, "" when the log cannot tell. */
static void run_trace_text(const RunTrace *rt, char *buf, size_t sz)
{
    if (rt->name[0] == '\0')
        buf[0] = '\0';
    else
        snprintf(buf, sz, "Last test: %s, pass %d/%d, started %s - %s",
                 rt->name, rt->pass, rt->passes, rt->started,
                 rt->finished ? "it finished, the next one never started."
                              : "it did not finish.");
}

/* Updates *legacy from the "RAMpage: v..." header line of a log: 1 while the
 * version is unknown or older than v0.9.9, the first version in which both
 * ProdCons and CCDCross mark every reconstructed value with `~`. */
static void errorlog_legacy_recon(const char *line, int *legacy)
{
    int a, b, c;
    if (sscanf(line, "RAMpage: v%d.%d.%d", &a, &b, &c) == 3)
        *legacy = (a == 0 && (b < 9 || (b == 9 && c < 9)));
}

/* Called once from the menu, as its own section above the prompt. */
static void recover_dq_analysis(void)
{
    static Error errs[MAX_ERRORS];
    static char  names[MAX_ERRORS][16];  /* test_name storage for errs[] */
    char         path[sizeof(ERRORLOG_DIR) + ERRORLOG_NAME_MAX];
    char         line[512], cap[64] = "", where[160];
    unsigned     n = 0, usable = 0;
    uint64_t     logged = 0;
    int          aborted = 0;   /* v0.10.1: log carries an ABORTED line */
    int          legacy  = 1;   /* see errorlog_legacy_recon() */
    RunTrace     rt = { "", "", 0, 0, 0 };
    FILE        *f, *log;

    if (!find_newest_errorlog(path, sizeof(path))) return;
    if ((f = fopen(path, "r")) == NULL) return;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "RESULT:", 7) == 0 || strstr(line, DQ_RECOVERED_MARK) ||
            strstr(line, UNFINISHED_MARK)) {
            fclose(f);
            return;
        }
        if (strncmp(line, "ABORTED:", 8) == 0) aborted = 1;
        run_trace_line(&rt, line);
        errorlog_legacy_recon(line, &legacy);
        /* FAIL lines repeat the first ERROR line of a test -- skip them. */
        if (strncmp(line, "ERROR ", 6) != 0) continue;
        logged++;
        if (n == MAX_ERRORS) continue;   /* same cap as the live g_errlog */

        if (!parse_error_line(line, &errs[n], names[n], legacy)) continue;
        usable += (unsigned)dq_usable(&errs[n]);
        n++;
    }
    fclose(f);

    /* Without usable errors there is nothing to analyse. Still worth a
     * notice: a crashed run that says where it stood (v0.12.1 START lines).
     * A manual stop without errors is not -- the user knows. Older logs
     * without START lines stay silent as before. */
    run_trace_text(&rt, where, sizeof(where));
    if (usable == 0 && (aborted || where[0] == '\0')) return;
    if (logged > n)
        snprintf(cap, sizeof(cap), ", analysis uses the first %u", n);

    printf(COL_BOLD "Previous run\n" COL_RESET
           "────────────────────────────────────────────────────────────────────────────────────────────────────\n\n");
    if (aborted)
        printf(COL_YELLOW "  %s has no RESULT line - the run was stopped\n"
               "  manually (see its ABORTED line). %" PRIu64 " error(s) logged%s.\n"
               COL_RESET, path, logged, cap);
    else
        printf(COL_YELLOW "  %s has no RESULT line - the run did not finish\n"
               "  (crash, freeze or reboot). %" PRIu64 " error(s) logged%s.\n"
               COL_RESET, path, logged, cap);
    if (where[0] != '\0')
        printf(COL_YELLOW "  %s\n" COL_RESET, where);

    log = fopen(path, "a");
    if (log) {
        time_t    now = time(NULL);
        struct tm tm_info;
        char      ts[32];

        ram_localtime(&now, &tm_info);
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M", &tm_info);
        fprintf(log, "\n═════════ %s ═════════\n"
                "  %s Recovered on %s by\n"
                "  RAMpage v%s from %" PRIu64 " ERROR line(s)%s.\n",
                usable ? DQ_RECOVERED_MARK : UNFINISHED_MARK,
                aborted ? "The run was stopped manually (no RESULT line)."
                        : "The run did not finish (no RESULT line).",
                ts, RAMPAGE_VERSION, logged, cap);
        if (where[0] != '\0')
            fprintf(log, "  %s\n", where);
    }
    if (usable)
        print_dq_analysis(errs, n, log);
    if (log) {
        fclose(log);
        printf("\n  Appended to the log.\n");
    }
    printf("\n────────────────────────────────────────────────────────────────────────────────────────────────────\n\n");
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
/* v5.5: `aborted` distinguishes the perfectly normal live progress (updated
 * in place via \r) from the closing message when a test was stopped by an
 * error BEFORE test_secs elapsed. Without that distinction the last line of
 * an aborted test looked like an almost identical duplicate of the last
 * live line (e.g. 37% -> 38%) - confusing per user feedback, since it
 * looked like a glitch instead of a deliberate abort.
 *
 * g_mutex additionally protects the actual console output here: log_error()
 * holds the same mutex while writing the [FAIL] block (to stderr).
 * Previously a worker thread could print in the middle of log_error() while
 * the main thread overwrote the progress line (on stdout) via \r in
 * parallel - both writes ran unsynchronized onto the same console window,
 * the result was confusingly interleaved text (observed on Windows, see
 * user report). With a shared mutex only one of the two writers can ever be
 * active at a time. */
/* v5.9: `test_errors` is the error count of ONLY the currently running test
 * (g_errors - errors_before_test in the caller), no longer the global
 * g_errors accumulated over the whole run. Previously the live display kept
 * showing "Errors: 1" for EVERY subsequent test after the first error of
 * any test, even though that test itself was still running error-free -
 * confusing, because it looked like an error already occurring in the
 * current test instead of a past one. The total error count over the whole
 * run is still correct in the RESULTS box at the end of the program (it
 * uses g_errors directly there, see main()). */
static void print_progress(int pass, int total_passes, const char *test,
                            double elapsed, double total_secs, double gbps,
                            int aborted, uint64_t test_errors)
{
    int pct = (total_secs > 0) ? (int)(elapsed / total_secs * 100.0) : 0;
    if (pct > 100) pct = 100;
    /* pct/5 divided evenly at 20 characters; at 12 characters (100/12 = 8.33)
     * plain pct/N rounds too unevenly, hence via pct*WIDTH/100. */
    int bar = pct * PROGRESS_BAR_WIDTH / 100;
    int remaining = (int)(total_secs - elapsed);
    if (remaining < 0) remaining = 0;

    pthread_mutex_lock(&g_mutex);

    printf("\r  Pass %d/%d  [", pass, total_passes);
    for (int i = 0; i < PROGRESS_BAR_WIDTH; i++) putchar(i < bar ? '#' : '.');
    if (aborted) {
        printf("] %s%3d%%%s  %-15s  %-8s  Errors: %s%"PRIu64"%s   Throughput: %6.1f GB/s" COL_CLEAR_EOL "\n",
               COL_RED, pct, COL_RESET, test, "ABORTED",
               COL_RED, test_errors, COL_RESET, gbps);
    } else {
        printf("] %3d%%  %-15s  %3ds left  Errors: %s%"PRIu64"%s   Throughput: %6.1f GB/s" COL_CLEAR_EOL,
               pct, test, remaining,
               test_errors ? COL_RED : COL_GREEN, test_errors, COL_RESET, gbps);
    }
    fflush(stdout);

    pthread_mutex_unlock(&g_mutex);
}

/* --- Bank set detection via a latency side channel -------------------------
 * All previous row/bank tests guess which addresses hit the same bank: they
 * assume a fixed multiple of DRAM_ROW as the distance. That assumption does
 * not hold on a real AM5 system, for three independent reasons:
 *   - Without huge pages (on Windows they do not exist at all without
 *     SeLockMemoryPrivilege, see ram_alloc_buffer()) physical adjacency is
 *     only guaranteed within a 4 KiB page. Every distance >= 4 KiB lands in
 *     an arbitrary physical frame.
 *   - Zen 4/5 XOR-hashes the CS/bank bits across many address bits. A fixed
 *     power-of-two distance therefore does not reliably hit the same bank
 *     even WITH huge pages -- that is exactly what the hashing is for.
 *   - DRAM_ROW (4096) is the row size of ONE subchannel. With two
 *     interleaved subchannels a row spans 8 KiB of physical address space,
 *     with four (two populated channels) 16 KiB.
 * Consequence: the accesses spread practically uniformly over all bank
 * instances. At 1x32 GiB dual rank (2 subchannels x 2 ranks x 32 banks =
 * 128 instances) two consecutive accesses hit the same bank with a chance of
 * ~1/128. But tRP, tRAS and tRC are without exception same-bank timings --
 * they are never stressed this way.
 *
 * These functions instead determine at runtime WHICH addresses actually hit
 * the same bank, via the row conflict latency channel (the standard method
 * from the rowhammer literature, among others Drammer/TRRespass): two cache
 * lines are evicted and read immediately one after the other. If they lie in
 * different banks, both activates overlap and the total latency is roughly
 * that of a single access. If they lie in the SAME bank at different rows,
 * the controller has to serialize: ACT/RD/PRE/ACT/RD. The difference is
 * measurable via rdtsc, without any knowledge of the address mapping and
 * without huge pages.
 *
 * Three deliberate decisions against measurement noise (all threads measure
 * at the same time, and the contention on the same channel is considerable):
 *   - Per candidate the MEDIAN over several samples counts, not the mean and
 *     (v0.9.2) no longer the minimum. Up to v0.9.1 the minimum was used, with
 *     the argument that foreign load only ever lengthens a measurement. It
 *     does -- but the minimum is precisely the case in which the controller
 *     reordered the conflict away, so it hides the very signal being looked
 *     for. Measured in a row-span probe: minimum 329 against 329
 *     ticks (no separation at all), median 376 against 564.
 *   - Two stages: a cheap median over few samples ranks all candidates, and
 *     only the shortlist is measured again with many samples. That keeps the
 *     cost in the order of the old search while the ranking rests on the
 *     discriminating statistic.
 *   - The surviving candidates must clear a level that is MEASURED in the
 *     same run (median of all candidates = the bulk, i.e. "different bank"),
 *     not an absolute tick count -- that depends on clock, speed grade and
 *     foreign load, the relative distance does not. Rank alone is not enough:
 *     taking the 32 slowest out of 768 noisy measurements yields
 *     above-average values even without any real signal (selection bias).
 *     Measured on the 9800X3D before this change: of the 32 lines chosen by
 *     rank, about a third were real bank partners and two thirds noise.
 *   - If fewer than two candidates clear the level, the old rank-based
 *     selection is returned unchanged. Never worse than before, and callers
 *     that need at least two entries (SameBankCycle) keep running.
 * If the measurement finds nothing usable (emulation, VM, extreme foreign
 * load), the selection at worst yields a random set of addresses -- which is
 * exactly what the guessed stride already yielded before. A regression is
 * therefore impossible, and so is a false positive: error detection depends
 * solely on the data comparison, never on the latency. */

/* OS page granularity. Deliberately NOT DRAM_ROW: that is the (assumed)
 * DRAM row size, whereas this is the only size within which physical
 * contiguity is guaranteed at all without huge pages. That both currently
 * are 4096 is a coincidence. */
#define PAGE_BYTES              4096

/* v0.9.2: the searches of the framework threads are serialised. Measured
 * with 16 threads, the verification succeeded in only 5-7 of 16 threads in
 * two of three runs -- all threads measure at the same time, and whoever
 * finishes first is already hammering while the rest still measure, which
 * pushes the bulk from 423 to 517 ticks and buries the signal. The search
 * runs once per test invocation, so serialising it costs 16 * ~10 ms against
 * 150 s of test time.
 * Deliberately a mutex, not a barrier: a barrier waits for a participant
 * count, and exactly that has already gone wrong once (see the comment at
 * test_falseshare()). A mutex cannot deadlock on a miscounted thread. */
static pthread_mutex_t g_bankset_lock = PTHREAD_MUTEX_INITIALIZER;

/* Second half of the same problem: serialising alone was not enough
 * (measured 13/10/9 of 16 threads verified, against 15/7/5 without). Whoever
 * finishes first starts hammering immediately and spoils the measurement for
 * everyone behind. This counter therefore holds the aggressors back until
 * the last thread has measured. Reset once per test invocation in the driver,
 * right next to g_bytes_done.
 * The wait has a timeout and is NOT a pthread_barrier: a barrier blocks
 * forever on a wrong participant count, and that has already happened once
 * (see the comment at test_falseshare()). Here a miscount costs at most
 * BANKSET_GATE_MS, after which everyone simply carries on. */
static volatile int g_bankset_gate = 0;
#define BANKSET_GATE_MS  2000

#define BANKSET_PROBE_PAGES     768   /* candidates per search run           */
#define BANKSET_COARSE          9     /* samples per candidate, stage 1      */
#define BANKSET_FINE            65    /* samples per shortlist entry, stage 2 */
#define BANKSET_MAX             32    /* addresses per bank set              */
#define BANKSET_SHORTLIST       128   /* candidates that reach stage 2       */

/* Measures the latency of an evicted access pair a/b. Returns TSC ticks, the
 * median over `samples` samples (at most BANKSET_FINE). */
static uint64_t bankset_probe(const volatile uint64_t *a,
                              const volatile uint64_t *b, int samples)
{
    uint64_t v[BANKSET_FINE];
    if (samples > BANKSET_FINE) samples = BANKSET_FINE;
    for (int i = 0; i < samples; i++) {
        _mm_clflush((const void *)a);
        _mm_clflush((const void *)b);
        _mm_mfence();
        /* lfence before and after rdtsc: rdtsc is not serializing on x86,
         * without the fences it drifts out of the measurement window. */
        _mm_lfence();
        uint64_t t0 = __rdtsc();
        _mm_lfence();
        /* volatile: neither load may be optimized away or reordered. They
         * are deliberately NOT separated by a fence -- in different banks
         * the two activates should be allowed to overlap, which is exactly
         * the measurement signal. */
        (void)*a;
        (void)*b;
        _mm_lfence();
        uint64_t t1 = __rdtsc();
        _mm_lfence();
        v[i] = t1 - t0;
    }
    /* Insertion sort: at most 65 elements, and the loop below runs a few
     * hundred times per search -- not worth a qsort() call. */
    for (int i = 1; i < samples; i++) {
        uint64_t x = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; j--; }
        v[j + 1] = x;
    }
    return v[samples / 2];
}

/* Searches for up to out_max cache lines that hit the same bank as base and
 * a different row. Candidates always lie at the SAME position within a
 * different 4 KiB page: the page-internal offset determines part of the bank
 * bits, and we hold that fixed so that only the frame number (arbitrary on
 * Windows) varies.
 * Returns: the number of pointers stored in out[]. */
static int bankset_discover(uint8_t *win, size_t win_size, uint8_t *base,
                            uint8_t **out, int out_max, uint64_t seed,
                            ThreadCtx *ctx, uint64_t *bytes_iter)
{
    size_t pages = win_size / PAGE_BYTES;
    if (pages < 8 || out_max < 1) return 0;

    size_t   page_off = (size_t)(base - win) % PAGE_BYTES;
    size_t   base_page = (size_t)(base - win) / PAGE_BYTES;
    int      ncand = BANKSET_PROBE_PAGES;
    if ((size_t)ncand > pages - 1) ncand = (int)(pages - 1);

    /* Fixed size instead of a VLA: `static const int` is not an integer
     * constant in C, so an array derived from it would be a VLA. */
    uint64_t lat[BANKSET_PROBE_PAGES];
    uint32_t pg [BANKSET_PROBE_PAGES];
    int      n = 0;

    /* Choose candidate pages scattered over the window (not the first ncand),
     * but GUARANTEED FREE OF DUPLICATES, via the same Feistel bijection as
     * DependentChain/PointerChase.
     *
     * A simple scattering via mix64() % pages was a real bug here and not a
     * blemish: with 768 draws from a few thousand pages, duplicates are
     * practically certain by the birthday problem. If two of them land in
     * the same set, the setup loop writes THE SAME address once with the
     * pattern and once with its inverse -- the second write wins, and the
     * verification reports the first one as an error. Seen exactly like
     * that: exp=0xFF..FF, got=0x00..00 on 65 addresses in the first
     * regression run, without exception exact inverses. A bijection rules
     * that out structurally. */
    int      half_bits = feistel_half_bits_for((uint64_t)pages);
    uint64_t permkey   = mix64(seed ^ 0xB4E5E7C0DEULL);
    for (int i = 0; i < ncand; i++) {
        if ((i & 0x3F) == 0 && ctx->use_deadline &&
            deadline_passed(&ctx->deadline))
            break;
        size_t p = (size_t)feistel_permute((uint64_t)i, permkey, half_bits,
                                           (uint64_t)pages);
        if (p == base_page) continue;
        uint8_t *cand = win + p * PAGE_BYTES + page_off;
        lat[n] = bankset_probe((const volatile uint64_t *)base,
                               (const volatile uint64_t *)cand,
                               BANKSET_COARSE);
        pg [n] = (uint32_t)p;
        n++;
        /* 2 cache lines per sample */
        *bytes_iter += (uint64_t)BANKSET_COARSE * 2 * CACHE_LINE;
    }
    if (n < 2) return 0;

    /* The bulk level: the median over all candidates is by construction
     * "different bank" -- at 128 bank instances only about one candidate in
     * a hundred can be a real partner. Free of charge, the numbers are
     * already there. */
    uint64_t bulk, tail;
    {
        uint64_t tmp[BANKSET_PROBE_PAGES];
        memcpy(tmp, lat, (size_t)n * sizeof(tmp[0]));
        for (int i = 1; i < n; i++) {
            uint64_t x = tmp[i];
            int j = i - 1;
            while (j >= 0 && tmp[j] > x) { tmp[j + 1] = tmp[j]; j--; }
            tmp[j + 1] = x;
        }
        bulk = tmp[n / 2];
        /* p99: with about one real partner in a hundred candidates this is
         * the level of a row conflict, if there is one at all. */
        tail = tmp[(n * 99) / 100];
    }
    /* The threshold is halfway between bulk and tail, but at least +12.5 %.
     *   - The floor: the measured distribution is discrete, in steps of
     *     about 47 ticks on the 9800X3D (bulk 423-470, conflict tail 517-564
     *     -- the same level a row-span probe measures for a verified
     *     row conflict). One step is about 10 % of the bulk, so +12.5 % means
     *     "at least two steps above the bulk" and separates the tail from the
     *     bulk's own jitter. Deliberately not +25 %: measured, that cuts away
     *     exactly the real hits (564 against a threshold of 587).
     *   - The adaptive part covers the case where foreign load pushes the
     *     whole distribution upwards. Then the bulk moves too, and a fixed
     *     percentage would let noise through; halfway to the actually
     *     observed tail moves with it. */
    uint64_t thr = bulk + bulk / 8;
    if (tail > bulk && bulk + (tail - bulk) / 2 > thr)
        thr = bulk + (tail - bulk) / 2;

    /* Partial selection sort: the slowest candidates to the front. A full
     * sort would be unnecessary, the shortlist is small compared to n. */
    int shortn = (n < BANKSET_SHORTLIST) ? n : BANKSET_SHORTLIST;
    for (int i = 0; i < shortn; i++) {
        int bestj = i;
        for (int j = i + 1; j < n; j++)
            if (lat[j] > lat[bestj]) bestj = j;
        uint64_t tl = lat[i]; lat[i] = lat[bestj]; lat[bestj] = tl;
        uint32_t tp = pg [i]; pg [i] = pg [bestj]; pg [bestj] = tp;
    }

    /* Stage 2: measure the shortlist again with many samples and keep only
     * what really lies above the bulk. */
    int keep = 0;
    for (int i = 0; i < shortn && keep < out_max; i++) {
        if ((i & 0x0F) == 0 && ctx->use_deadline &&
            deadline_passed(&ctx->deadline))
            break;
        uint8_t *cand = win + (size_t)pg[i] * PAGE_BYTES + page_off;
        uint64_t m = bankset_probe((const volatile uint64_t *)base,
                                   (const volatile uint64_t *)cand,
                                   BANKSET_FINE);
        *bytes_iter += (uint64_t)BANKSET_FINE * 2 * CACHE_LINE;
        if (m > thr) out[keep++] = cand;
    }
    if (keep >= 2) return keep;

    /* Nothing verified (emulation, VM, extreme foreign load): the rank-based
     * selection as before v0.9.2. At worst a random set of addresses, which
     * is exactly what the guessed stride yielded before -- a regression is
     * impossible, and so is a false positive: error detection depends solely
     * on the data comparison, never on the latency. */
    int take = (shortn < out_max) ? shortn : out_max;
    for (int i = 0; i < take; i++)
        out[i] = win + (size_t)pg[i] * PAGE_BYTES + page_off;
    return take;
}



/* =========================================================================
 * TEST FUNCTIONS
 * ========================================================================= */

/* --- 1. RandomData ------------------------------------------------------------ */
static uint64_t test_randomdata(ThreadCtx *ctx)
{
    uint64_t *p = (uint64_t *)ctx->buf;
    size_t    n = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x9E3779B97F4A7C15ULL)
                                  ^ ((uint64_t)ctx->thread_id << 48);
        uint64_t s = seed;
        uint64_t bytes_iter = 0;
        size_t i;
        for (i = 0; i < n; i++) {
            /* C-11: mid-loop deadline check (pattern as in test_rowhammer).
             * Masked instead of every word, since a single step here covers
             * only one 8-byte word - unmasked, the clock_gettime() call in
             * deadline_passed() would dominate the test. 0xFFFF = one check
             * every 512 KiB, far below any relevant overshoot tolerance. */
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto random_done;
            }
            p[i] = xorshift64(&s);
            bytes_iter += sizeof(uint64_t);
        }
        flush_buffer(ctx->buf, ctx->size);
        s = seed;
        for (i = 0; i < n && !g_stop; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto random_done;
            }
            uint64_t exp = xorshift64(&s);
            if (p[i] != exp) {
                log_error(ctx->thread_id, "RandomData", i*8, exp, p[i], &p[i]);
                err++;
            }
            bytes_iter += sizeof(uint64_t);
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
random_done:;

    ctx->errors += err;
    return err;
}

/* --- 6. ActBurst (up to v0.9.2: "Hammer") ---------------------------------
 * Maximum activate/precharge load on ONE measured bank, plus verification of
 * the cells sitting in exactly that bank.
 *
 * Why the test was rebuilt: until v0.9.2 this was a row hammer -- aggressors
 * at r and r+2, victim at r+1, all derived from DRAM_ROW. That geometry was
 * measured on 03.09.2026 (row-span probe) and does not hold: ~95 % of
 * the victim area sits in a DIFFERENT bank than the aggressors, and the
 * remaining 3.3-4.4 % match the base rate of arbitrary offsets exactly -- no
 * enrichment at all. The aggressors could not physically act on the victim
 * cells, and the corpus agrees: 0 errors in 42 full-suite passes across five
 * machines, while even marginal tests found something there.
 *
 * A real double-sided hammer would need the victim in the row BETWEEN the two
 * aggressors. The latency channel cannot deliver that -- it separates "other
 * bank" from "same bank, other row", but says nothing about the ORDER of
 * rows. Measured on 07.09.2026 (row-neighbour probe): reconstructing
 * row adjacency from addresses inside a huge page gives inconsistent results
 * (one base shows the expected distance profile, others show none at all).
 * On top of that, DDR5 has on-die ECC and TRR/RFM, so even a perfect hammer
 * would rarely produce a visible flip -- and RAM overclocking fails through
 * timing marginality, not through disturbance. The whole corpus agrees:
 * practically every error hangs on a DQ line or a timing.
 *
 * So the test drops the disturbance claim and keeps what is real and
 * measurable: it hammers two lines of a MEASURED bank set, so every pulse
 * forces precharge + activate on the same bank, and it verifies the other
 * lines of that set -- cells that are guaranteed to sit in the bank being
 * pounded. Stresses tRC/tRP/tRAS at the highest repetition rate the suite
 * reaches on one bank. Since v0.12.1 the two hammered lines are verified
 * too: every pulse compares the word it reads, all eight words after the
 * last pulse. Their errors log as ActBurstAgg.
 *
 * Distinction from SameBankCycle (11), which uses the same search: SameBankCycle
 * rotates through its whole set and verifies on every round -- timing focus,
 * many rows, few pulses each. ActBurst stays on ONE row pair and drives the
 * activation rate there to the maximum, then checks the neighbours in the
 * bank. Sense-amp and charge-restore focus, one row pair, many pulses.
 *
 * Measured on the 9800X3D (07.09.2026, median of 256 against a bulk level
 * from the same run): 95-100 % of the victim lines sit in the aggressors'
 * bank, in four of four runs. The old r+1 geometry measured 0 of 32 in the
 * same runs. That is the exact reversal of the 03.09. finding and the point
 * of the whole rebuild.
 *
 * Bandwidth is low by construction (1.8 GB/s against 5.2 GB/s of the old
 * Hammer): the verification area is deliberately small and targeted instead
 * of large and ineffective. As with RowActSweep and SameBankCycle the
 * figure of merit is the activation rate, not GB/s.
 * ---------------------------------------------------------------------- */

/* Aggressor pairs worked through per search. The search costs about 30000
 * DRAM accesses, one pulse round HAMMER_REPS/10 * 2 = 100000 -- so a single
 * pair per search would already keep the measurement below a tenth of the
 * time. Several pairs push it further down and, more importantly, give every
 * line of the set its turn as an aggressor and as a victim. */
#define ACTBURST_PAIRS   6

/* Verifies one hammered line after its pulses: all eight words, plus the
 * word 0 reads of the pulses (`bad` = OR of their differences to `pat`). A
 * difference seen by the pulses while word 0 now reads correctly was a
 * transient read error; it is logged with `pat ^ bad` (exact for a single
 * wrong read), and the re-read of log_error() shows it as gone. */
static uint64_t actburst_check_line(ThreadCtx *ctx, const char *name,
                                    volatile uint64_t *line, uint64_t pat,
                                    uint64_t bad)
{
    static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);
    uint64_t err = 0;
    uint64_t off = (uint64_t)((const uint8_t *)line - ctx->buf);
    int      w0_wrong = 0;

    for (size_t w = 0; w < CL_WORDS; w++) {
        uint64_t got = line[w];
        if (got != pat) {
            log_error(ctx->thread_id, name, off + w * 8, pat, got, &line[w]);
            err++;
            if (w == 0) w0_wrong = 1;
        }
    }
    if (bad && !w0_wrong) {
        log_error(ctx->thread_id, name, off, pat, pat ^ bad, &line[0]);
        err++;
    }
    return err;
}

/* The hammered lines log as ActBurstAgg, the other set lines as ActBurst.
 * Both kinds sit in the same bank and see both polarities over a run, so
 * the log line could not tell them apart -- and only the hammered rows have
 * their own restore/precharge cut short (point 68: whether that adds
 * anything at tRP/tRAS edges is open until the two are counted apart). */
static uint64_t actburst_check_aggressors(ThreadCtx *ctx,
                                          volatile uint64_t *agg1,
                                          volatile uint64_t *agg2,
                                          uint64_t pat,
                                          uint64_t bad1, uint64_t bad2)
{
    return actburst_check_line(ctx, "ActBurstAgg", agg1, pat, bad1)
         + actburst_check_line(ctx, "ActBurstAgg", agg2, pat, bad2);
}

static uint64_t test_actburst(ThreadCtx *ctx)
{
    /* Window kept from the old Hammer (v5.0): the search runs inside it, and
     * a smaller window means the bank sets of successive iterations lie
     * closer together -- repetition on the same cells is what makes marginal
     * timings visible. Coverage across the whole buffer comes from new
     * windows per pass, as everywhere else. */
    size_t win_off, win_size;
    CoverWalk cw;
    stress_window_begin(ctx, &cw, STRESS_WINDOW_BYTES, &win_off, &win_size);
    const size_t win_full = win_size;
    uint8_t *wbuf = ctx->buf + win_off;
    uint64_t err  = 0, iter = 0;
    uint8_t *set[BANKSET_MAX];

    /* Align to a cache line: a line spread over two cache lines would hit two
     * banks instead of one, and the whole point here is that it does not. */
    {
        size_t adj = (size_t)(-(uintptr_t)wbuf) & (CACHE_LINE - 1);
        if (adj >= win_size) { ctx->errors += err; return err; }
        wbuf     += adj;
        win_size -= adj;
    }

    static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);
    size_t pages = win_size / PAGE_BYTES;
    if (pages < 8) { ctx->errors += err; return err; }
    uint64_t retry = 0;

    do {
        /* Full coverage mode: next tile, same alignment as above. The
         * adjustment is below one cache line, pages stays >= 8. */
        if (iter > 0 && cover_advance(ctx, &cw, iter, &win_off)) {
            wbuf = ctx->buf + win_off;
            size_t adj = (size_t)(-(uintptr_t)wbuf) & (CACHE_LINE - 1);
            wbuf    += adj;
            win_size = win_full - adj;
            pages    = win_size / PAGE_BYTES;
        }
        uint64_t seed = ctx->seed ^ (iter * 0x9E3779B97F4A7C15ULL)
                                  ^ ((uint64_t)ctx->thread_id << 40)
                                  ^ (retry * 0xD1B54A32D192ED03ULL);
        uint64_t bytes_iter = 0;
        /* Solid patterns and their inverse: all cells of a row are restored
         * in the same direction at the same time, which maximizes the ACT
         * current drawn from VPP. Alternating per iteration, so every address
         * sees both polarities. */
        uint64_t vict_pat = (iter & 1) ? 0x0000000000000000ULL
                                       : 0xFFFFFFFFFFFFFFFFULL;
        uint64_t agg_pat  = ~vict_pat;

        size_t   base_page = (size_t)(mix64(seed) % (uint64_t)pages);
        size_t   page_off  = (size_t)(mix64(seed ^ 0x5A5AULL)
                                      % (uint64_t)(PAGE_BYTES / CACHE_LINE))
                             * CACHE_LINE;
        uint8_t *base = wbuf + base_page * PAGE_BYTES + page_off;

        int nset = bankset_discover(wbuf, win_size, base, set, BANKSET_MAX,
                                    seed, ctx, &bytes_iter);
        /* Two aggressors plus at least one victim. Below that, book the
         * probe traffic and search again with another seed. v0.11.0: up to
         * v0.10.7 this left the whole test, and the thread sat idle for the
         * rest of test_secs (measured: 8 -> 5 working threads within 30 s).
         * A search cut off by the deadline ends in the loop condition. */
        if (nset < 3) {
            __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
            retry++;
            continue;
        }

        for (int pair = 0; pair < ACTBURST_PAIRS && !g_stop; pair++) {
            int a1 = (int)((iter * ACTBURST_PAIRS + (uint64_t)pair) % (uint64_t)nset);
            int a2 = (a1 + 1) % nset;
            volatile uint64_t *agg1 = (volatile uint64_t *)set[a1];
            volatile uint64_t *agg2 = (volatile uint64_t *)set[a2];

            /* Victims: every line of the set that is not an aggressor. They
             * share the aggressors' bank by measurement -- that is the whole
             * difference to the old geometry, where ~95 % of the victim area
             * sat in some other bank. */
            for (int k = 0; k < nset; k++) {
                if (k == a1 || k == a2) continue;
                uint64_t *line = (uint64_t *)set[k];
                for (size_t w = 0; w < CL_WORDS; w++) line[w] = vict_pat;
                bytes_iter += CACHE_LINE;
            }
            for (int k = 0; k < nset; k++) {
                if (k == a1 || k == a2) continue;
                _mm_clflush(set[k]);
            }
            /* Aggressors get the inverse pattern: the bitlines then have to
             * swing the other way on every activate. */
            for (size_t w = 0; w < CL_WORDS; w++) {
                agg1[w] = agg_pat;
                agg2[w] = agg_pat;
            }
            bytes_iter += 2 * CACHE_LINE;
            _mm_mfence();

            /* v0.12.1 (review of tests 20-24, point 68): the hammered lines
             * are verified as well. tRAS/tRP hit exactly these two rows, and
             * up to 0.12.0 nothing ever compared them. Every pulse compares
             * the word it reads anyway (OR of the differences, no branch in
             * the loop), the last pulse brought both full lines in, so all
             * eight words are compared afterwards. Pulse rate unchanged
             * (prototype, 16 threads). */
            uint64_t bad1 = 0, bad2 = 0;
            for (int h = 0; h < HAMMER_REPS / 10; h++) {
                /* Mid-loop deadline check, masked: a single pulse is far too
                 * short for a clock_gettime() call of its own. 0x3FF = every
                 * 1024 pulses. The bytes counted so far are booked before
                 * every exit -- see the Hammer bandwidth bug (v0.5.15). */
                if ((h & 0x3FF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    bytes_iter += 2ULL * CACHE_LINE * (uint64_t)h;
                    __atomic_fetch_add(&g_bytes_done, bytes_iter,
                                       __ATOMIC_RELAXED);
                    err += actburst_check_aggressors(ctx, agg1, agg2,
                                                     agg_pat, bad1, bad2);
                    goto actburst_done;
                }
                _mm_clflush((void *)agg1);
                _mm_clflush((void *)agg2);
                _mm_mfence();
                bad1 |= *agg1 ^ agg_pat;
                bad2 |= *agg2 ^ agg_pat;
                _mm_mfence();
            }
            /* D-19: every pulse fetches a full 64-byte line from DRAM, not
             * just the 8 bytes read. */
            bytes_iter += 2ULL * CACHE_LINE * (HAMMER_REPS / 10);
            err += actburst_check_aggressors(ctx, agg1, agg2, agg_pat,
                                             bad1, bad2);

            for (int k = 0; k < nset && !g_stop; k++) {
                if (k == a1 || k == a2) continue;
                volatile uint64_t *line = (volatile uint64_t *)set[k];
                for (size_t w = 0; w < CL_WORDS; w++) {
                    uint64_t got = line[w];
                    if (got != vict_pat) {
                        log_error(ctx->thread_id, "ActBurst",
                                  (uint64_t)(set[k] - ctx->buf) + w * 8,
                                  vict_pat, got,
                                  &line[w]);
                        err++;
                    }
                }
                bytes_iter += CACHE_LINE;
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
actburst_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}

/* --- RowHopping (Row Cross until v0.10.7) --------------------------------
 * Writes every second 4 KiB row of the window, flushes each one right after
 * its write and then verifies them all column-wise. The activates (tRP,
 * tRAS, tRCD, tRRD_L) come from the row writes, the write-backs and that
 * verification, with all threads competing for the same banks.
 *
 * A "row" here is DRAM_ROW = 4 KiB of addresses, not a DRAM row: on the
 * measured AM5 mapping its 64 lines are spread over eight banks, eight
 * lines each.
 *
 * Patterns rotate between solid pairs with row-wise inversion (worst case
 * for tRP: after too short a precharge the bitlines are still biased
 * towards the row activated last) and an address pattern, which covers pure
 * addressing errors.
 *
 * v0.12.4: the read probe is gone. After each row write the first line of
 * the row 2/4/6/8 rows further up was meant to be read, to force a
 * precharge. The pointer was not volatile, so the compiler dropped the load
 * (checked in the binaries of v0.12.0 to v0.12.3). Do not bring it back:
 *   - With a real load nothing changes on the bus (300 vs 289 million
 *     ACT/s, 16 threads). On the measured AM5 mapping the four distances
 *     practically always land in another bank.
 *   - The probed line would stay in the cache and the verification would
 *     check it there instead of in DRAM, line 0 of nearly every row. Since
 *     v0.12.1 no flush of the whole window evicts it any more.
 * ---------------------------------------------------------------------- */

/* phase 0-2: solid patterns, inverted depending on row parity -> adjacent
 * written rows carry the inverse of each other. phase 3: the earlier
 * address pattern. */
static inline uint64_t rowhopping_word(uint64_t seed, size_t r, size_t i,
                                     int phase)
{
    uint64_t v;
    switch (phase & 3) {
    case 0:  v = 0x0000000000000000ULL; break;
    case 1:  v = 0xAAAAAAAAAAAAAAAAULL; break;
    case 2:  v = 0xCCCCCCCCCCCCCCCCULL; break;
    default: return (seed ^ ((uint64_t)r * 0x1234567890ABCDEFULL))
                    ^ (uint64_t)i;
    }
    return ((r >> 1) & 1) ? ~v : v;
}

/* Which rows an iteration writes: 0 = even, 1 = odd. v0.12.1 (review of
 * tests 20-24, point 72): up to 0.12.0 only even rows were ever written and
 * verified, half of every window went unchecked. The parity holds for 16
 * iterations (all four patterns, four iterations each) and starts the other
 * way round in every second pass. */
static inline size_t rowhopping_parity(uint64_t iter, int pass)
{
    return (size_t)(((iter >> 4) + (uint64_t)pass) & 1);
}

static uint64_t test_rowhopping(ThreadCtx *ctx)
{
    /* v5.0: fixed window instead of a sweep through ctx->size, see the
     * STRESS_WINDOW_BYTES comment. */
    size_t win_off, win_size;
    CoverWalk cw;
    stress_window_begin(ctx, &cw, STRESS_WINDOW_BYTES, &win_off, &win_size);
    uint8_t  *wbuf = ctx->buf + win_off;
    size_t    rows = win_size / DRAM_ROW;
    uint64_t  err  = 0, iter = 0;

    if (rows < 4) { ctx->errors += err; return err; }

    uint64_t *p = (uint64_t *)wbuf;
    size_t    words_per_row = DRAM_ROW / sizeof(uint64_t);

    do {
        if (iter > 0 && cover_advance(ctx, &cw, iter, &win_off)) {
            wbuf = ctx->buf + win_off;
            p    = (uint64_t *)wbuf;
        }
        size_t par = rowhopping_parity(iter, ctx->pass);

        uint64_t seed = ctx->seed ^ (iter * 0xFEDCBA9876543210ULL);
        uint64_t bytes_iter = 0;
        int      phase = (int)((iter / 4) & 3);

        /* Rows are counted from row `par` of the window on, so r stays even
         * and the pattern functions are unchanged. Largest even start index
         * with par + r < rows (rows >= 4). Up to v0.12.3 the distance of the
         * read probe was subtracted as well, which left the last rows of
         * every window unwritten and unchecked. */
        uint64_t *pp = p + par * words_per_row;
        size_t r_max = rows - par - 1;
        r_max -= (r_max & 1);

        /* Phase 1: write every second row and flush it right away.
         * Descending (rr counts up, r counts down) -- size_t-safe, without
         * an underflow at the lower end. */
        for (size_t rr = 0; rr <= r_max && !g_stop; rr += 2) {
            size_t r = r_max - rr;
            /* C-11: mid-loop deadline check (pattern as in test_rowhammer) -
             * already substantial work per row (full row write + flush),
             * hence unmasked as in the model. */
            if (ctx->use_deadline && deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto rowhopping_done;
            }
            uint64_t *wr = pp + r * words_per_row;

            /* Write row r */
            for (size_t i = 0; i < words_per_row; i++)
                wr[i] = rowhopping_word(seed, r, i, phase);
            _mm_mfence();
            /* Write the row back to DRAM right away: without this the 4 KiB
             * stay in the cache and the verification below reads them
             * there. Ends with an mfence. */
            flush_buffer((const uint8_t *)wr, DRAM_ROW);

            bytes_iter += DRAM_ROW; /* row write */
        }
        /* v0.12.1 (review of tests 20-24, point 71): no flush of the whole
         * window here any more. Every row checked below was flushed right
         * after its write and not read since, so the verification reads
         * DRAM without it; the second pass over 64 MiB of clflush
         * took 16 % of the time (prototype: +21 % iterations, bus 48 ->
         * 60 %). */
        _mm_mfence();

        /* Phase 2: verify what was written -- COLUMN-WISE.
         *
         * Same rationale as in FullRowConflict: reading row-wise sequentially,
         * only 1 out of 64 cache lines read followed an activate, the rest
         * were prefetch-covered row hits. A transient tRCD read error thus
         * had only 1/64 of the opportunities. In column order far more
         * reads follow an activate, at an unchanged read volume. */
        {
            static const size_t LINES_PER_ROW = DRAM_ROW / CACHE_LINE;
            static const size_t CL_WORDS      = CACHE_LINE / sizeof(uint64_t);
            size_t chk = 0;

            for (size_t ln = 0; ln < LINES_PER_ROW && !g_stop; ln++) {
                for (size_t rr = 0; rr <= r_max && !g_stop; rr += 2) {
                    size_t r = r_max - rr;
                    if ((chk++ & 0x3F) == 0 && ctx->use_deadline &&
                        deadline_passed(&ctx->deadline)) {
                        __atomic_fetch_add(&g_bytes_done, bytes_iter,
                                           __ATOMIC_RELAXED);
                        goto rowhopping_done;
                    }
                    uint64_t *wr = pp + r * words_per_row + ln * CL_WORDS;
                    for (size_t w = 0; w < CL_WORDS; w++) {
                        size_t   i   = ln * CL_WORDS + w;
                        uint64_t exp = rowhopping_word(seed, r, i, phase);
                        if (wr[w] != exp) {
                            log_error(ctx->thread_id, "RowHopping",
                                      (uint64_t)((uint8_t*)(wr + w) - ctx->buf),
                                      exp, wr[w],
                                      &wr[w]);
                            err++;
                        }
                    }
                    bytes_iter += CACHE_LINE; /* Verify-Read */
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
rowhopping_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}

/* --- NTBurstFlush (Sequential Storm until v0.10.7) ------------------------
 * Non-temporal stores of random data over the whole chunk, then a
 * sequential read-back; the same again with inverted data
 * (log name NTBurstFlushInv).
 * v0.12.0 (review of tests 25-29, point 81): functionally this is
 * WriteFlood -- same loops, same phase times, same bus counters (65 vs 68 %
 * bus, ~490 million CAS reads and writes/s each), fails in the same sweep
 * runs. The flush of the name went away with the clflush fix below, and
 * nothing here touches refresh: tRFC -15 (the boot limit of the kit) stays
 * clean. Kept as a second runtime of the WriteFlood load (point 92, option
 * a); its texts and diagnosis now say so instead of tRFC/tREFI.
 * ---------------------------------------------------------------------- */
static uint64_t test_ntburstflush(ThreadCtx *ctx)
{
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t *p   = (uint64_t *)ctx->buf;
    uint64_t  err = 0, iter = 0;

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x0F1E2D3C4B5A6978ULL);
        uint64_t s    = seed;
        uint64_t bytes_iter = 0;
        size_t i;

        /* Non-temporal sequential write — bypasses cache entirely */
        for (i = 0; i < n; i++) {
            /* C-11: mid-loop deadline check, masked (0xFFFF) as in
             * test_randomdata - a single step is only one 8-byte word. */
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto ntburstflush_done;
            }
            uint64_t val = xorshift64(&s);
            _mm_stream_si64((long long*)(p + i), (long long)val);
            bytes_iter += sizeof(uint64_t);
        }
        _mm_sfence();

        /* Normal sequential read - the IMC must drain the write buffer
         * first. The data was written via _mm_stream_si64 and has already
         * bypassed the cache, so a flush is not needed here - the inverted
         * second pass further below consequently does without one as well.
         * The loop that used to be here also ran in 8-byte steps instead of
         * cache line steps and thus issued 8x as many clflush instructions
         * as needed (measured: 3274 ms instead of 415 ms over 256 MiB, a
         * factor of 7.9). */
        _mm_mfence();

        s = seed;
        for (i = 0; i < n && !g_stop; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto ntburstflush_done;
            }
            uint64_t exp = xorshift64(&s);
            if (p[i] != exp) {
                log_error(ctx->thread_id, "NTBurstFlush", i*8, exp, p[i], &p[i]);
                err++;
            }
            bytes_iter += sizeof(uint64_t);
        }

        /* Inverted NT pass */
        if (!g_stop) {
            s = seed;
            for (i = 0; i < n; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto ntburstflush_done;
                }
                uint64_t val = ~xorshift64(&s);
                _mm_stream_si64((long long*)(p + i), (long long)val);
                bytes_iter += sizeof(uint64_t);
            }
            _mm_sfence();
            _mm_mfence();

            s = seed;
            for (i = 0; i < n && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto ntburstflush_done;
                }
                uint64_t exp = ~xorshift64(&s);
                if (p[i] != exp) {
                    log_error(ctx->thread_id, "NTBurstFlushInv", i*8, exp, p[i], &p[i]);
                    err++;
                }
                bytes_iter += sizeof(uint64_t);
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
ntburstflush_done:;

    ctx->errors += err;
    return err;
}

/* --- SubChannelPair --------------------------------------------------------
 * Two halves of the thread's chunk are written with two independent random
 * streams, interleaved word by word, flushed and verified; then the halves
 * swap their streams (SubChPairSw*).
 *
 * Despite the name there is no sub-channel or channel targeting (corrected
 * in v0.12.0): which channel and sub-channel a line lands on is decided by
 * its physical address, and both halves spread over all of them. Load on all
 * paths at once comes from every multi-threaded test. At the bus this is
 * RandomData with two streams per thread (16 threads: identical CAS mix,
 * activates and utilisation); with fewer threads than the bus can take, the
 * two streams compute in parallel and the test runs ahead of RandomData.
 * Verification is complete, every iteration checks all it writes. The name
 * stays (logs, corpus, profiles).
 * ---------------------------------------------------------------------- */
static uint64_t test_subchannelpair(ThreadCtx *ctx)
{
    size_t    half = ctx->size / 2;
    uint64_t *lo   = (uint64_t *)ctx->buf;
    uint64_t *hi   = (uint64_t *)(ctx->buf + half);
    size_t    n    = half / sizeof(uint64_t);
    uint64_t  err  = 0, iter = 0;

    do {
        uint64_t seed_lo = ctx->seed ^ (iter * 0xAABBCCDD11223344ULL);
        uint64_t seed_hi = ~seed_lo ^ (iter * 0x5566778899AABBCCULL);
        uint64_t bytes_iter = 0;
        size_t i;

        /* Write both halves, each with its own independent xorshift stream */
        uint64_t sl = seed_lo, sh = seed_hi;
        for (i = 0; i < n; i++) {
            /* C-11: mid-loop deadline check, masked (0xFFFF) - a single step
             * processes only one 8-byte word per half. */
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto subchannelpair_done;
            }
            lo[i] = xorshift64(&sl);
            hi[i] = xorshift64(&sh);
            bytes_iter += 2 * sizeof(uint64_t);
        }
        flush_buffer(ctx->buf, ctx->size);

        /* Verify both halves simultaneously (interleaved read) */
        sl = seed_lo; sh = seed_hi;
        for (i = 0; i < n && !g_stop; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto subchannelpair_done;
            }
            uint64_t exp_lo = xorshift64(&sl);
            uint64_t exp_hi = xorshift64(&sh);
            if (lo[i] != exp_lo) {
                log_error(ctx->thread_id, "SubChPairLo",
                          (uint64_t)i*8, exp_lo, lo[i],
                          &lo[i]);
                err++;
            }
            if (hi[i] != exp_hi) {
                log_error(ctx->thread_id, "SubChPairHi",
                          (uint64_t)(half + i*8), exp_hi, hi[i],
                          &hi[i]);
                err++;
            }
            bytes_iter += 2 * sizeof(uint64_t);
        }

        /* Swap patterns: lo gets hi's pattern and vice versa */
        if (!g_stop) {
            sl = seed_hi; sh = seed_lo;
            for (i = 0; i < n; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto subchannelpair_done;
                }
                lo[i] = xorshift64(&sl);
                hi[i] = xorshift64(&sh);
                bytes_iter += 2 * sizeof(uint64_t);
            }
            flush_buffer(ctx->buf, ctx->size);

            sl = seed_hi; sh = seed_lo;
            for (i = 0; i < n && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto subchannelpair_done;
                }
                uint64_t exp_lo = xorshift64(&sl);
                uint64_t exp_hi = xorshift64(&sh);
                if (lo[i] != exp_lo) {
                    log_error(ctx->thread_id, "SubChPairSwLo",
                              (uint64_t)i*8, exp_lo, lo[i],
                              &lo[i]);
                    err++;
                }
                if (hi[i] != exp_hi) {
                    log_error(ctx->thread_id, "SubChPairSwHi",
                              (uint64_t)(half + i*8), exp_hi, hi[i],
                              &hi[i]);
                    err++;
                }
                bytes_iter += 2 * sizeof(uint64_t);
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
subchannelpair_done:;

    ctx->errors += err;
    return err;
}


/* --- 12. QueueOverflow ------------------------------------------------------
 * Combines row hammer with simultaneous random writes on the same buffer.
 * One subthread hammers aggressor rows, the other writes random data into
 * the rest of the buffer at the same time and verifies afterwards.
 * The IMC has to schedule read-for-ownership, row activations and regular
 * writes in parallel - that is the hardest IMC command queue stress.
 * Not a disturbance/bit flip test (see D-06): the aggressor works in one
 * quarter of the buffer, the victim zone is the other three quarters.
 * Hammer (test 23) covers disturbance with directly adjacent
 * aggressor/victim rows.
 *
 * v0.11.0: the aggressor quarter moves with the pass (pass 1 the top
 * quarter as before, pass 2 the bottom one, then the second and third).
 * Until v0.10.7 the top quarter was the aggressor zone in every pass and
 * was never verified by this test; now two passes verify every address.
 *
 * v0.9.2: the aggressor pair is MEASURED (bankset_discover()) instead of
 * taken from the guessed distance r / r+2. Reason: on 03.09.2026 the
 * DRAM_ROW assumption was measured through the row conflict latency channel
 * (row-span probe). Result: a distance
 * of one or two DRAM_ROW carries no information at all about bank
 * neighbourhood -- about 95 % of the addresses reached that way sit in a
 * DIFFERENT bank, which is exactly the base rate of arbitrary offsets.
 * The old aggressor pair therefore produced two independent bank accesses
 * that the controller could overlap, i.e. it did NOT deliver the stream of
 * precharge/activate commands this test exists for.
 * The two lines are now drawn from one measured set: same bank, different
 * rows, so every single pulse forces PRE + ACT. Nothing about the victim
 * side changes -- the aggressor produces the command traffic the IMC has to
 * schedule against the victim zone. Since v0.12.1 it also verifies the
 * lines it hammers (a known pattern per line, see the aggressor).
 * Fallback: if the measurement is unusable (too few candidates, or the
 * deadline hits during the search) the old geometry runs, which is no worse
 * than before.
 *
 * Measured on the 9800X3D at 6000 MT/s (v0.9.2, 15 s per run):
 *   - single thread: 13 of 13 hammered pairs are verified row conflicts
 *     (median 508-564 ticks against a bulk of 423), the old geometry 0 of 32
 *     (about 400 ticks, i.e. exactly the bulk). Pulse rate 33.3-34.3 M
 *     against 40.1-40.7 M, so -17 %: every pulse now costs the precharge it
 *     is supposed to cost.
 *   - 8 threads: -6.2 % pulse rate in 3 of 3 runs. Smaller, because with
 *     eight aggressors the queue hides part of the precharge -- but
 *     consistent and in the same direction.
 * ---------------------------------------------------------------------- */

typedef struct {
    uint8_t  *buf;
    size_t    size;
    uint8_t  *set[BANKSET_MAX];  /* measured lines: same bank, other rows  */
    int       nset;              /* < 2 -> fall back to the buf/size rows  */
    int       stop;          /* local stop flag for subthread              */
    /* v0.12.1: verification of the measured lines (point 89) */
    int       tid;               /* parent's thread id, for log_error()    */
    uint8_t  *base;              /* parent's ctx->buf, for the offsets     */
    uint64_t  seed;              /* pattern seed (parent's ctx->seed)      */
    uint64_t  err;               /* errors found, added after the join     */
} HammerSubCtx;

/* Pattern of a measured aggressor line: one value per line, depending on
 * its address and the pass. */
static inline uint64_t queueoverflow_agg_word(const HammerSubCtx *h,
                                              const uint8_t *line)
{
    return mix64((uint64_t)(uintptr_t)line ^ h->seed ^ 0x51AFD7ED558CCDULL);
}

static uint64_t queueoverflow_check_line(HammerSubCtx *h,
                                         volatile uint64_t *line,
                                         uint64_t pat)
{
    static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);
    uint64_t err = 0;

    for (size_t w = 0; w < CL_WORDS; w++) {
        uint64_t got = line[w];
        if (got != pat) {
            log_error(h->tid, "QueueOverflow",
                      (uint64_t)((const uint8_t *)&line[w] - h->base),
                      pat, got, &line[w]);
            err++;
        }
    }
    return err;
}

static void *queueoverflow_aggressor(void *arg)
{
    HammerSubCtx *h    = (HammerSubCtx *)arg;
    size_t        rows = h->size / DRAM_ROW;
    uint64_t      iter = 0;

    /* v5.14 (bugfix): this subthread is created from a framework thread that
     * has already been pinned to EXACTLY ONE logical CPU in thread_worker()
     * via ram_set_thread_affinity(). On Linux a thread created via
     * pthread_create() inherits the affinity mask of the creating thread --
     * the aggressor therefore inevitably ended up on the same logical CPU as
     * its parent. The two then did not run in parallel but were swapped
     * against each other by the scheduler every few milliseconds, which
     * roughly halved the hammer rate and removed the intended "hammering AND
     * victim writes at the same time" character of the test. The mask is
     * therefore reset to all CPUs here so that the scheduler can place
     * parent and aggressor on different logical CPUs.
     * Do NOT pin to a fixed CPU: at nthreads == ncpus all logical CPUs are
     * already occupied by framework threads, a fixed choice would only force
     * a different collision. */
    ram_clear_thread_affinity();

    if (h->nset < 2 && rows < 3) return NULL;

    /* v0.12.1 (review of tests 25-29, point 89, built together with
     * ActBurst point 68): the measured lines carry a known pattern, every
     * pulse compares the word it reads, all eight words of both lines are
     * compared after every round. Up to 0.12.0 the hammered lines were never
     * verified. Pulse rate and bus load unchanged (prototype). The fallback
     * rows stay unverified: they are a guess, not a measured conflict pair. */
    const int check = (h->nset >= 2);
    if (check) {
        static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);
        for (int k = 0; k < h->nset; k++) {
            uint64_t  pat  = queueoverflow_agg_word(h, h->set[k]);
            uint64_t *line = (uint64_t *)h->set[k];
            for (size_t w = 0; w < CL_WORDS; w++) line[w] = pat;
            _mm_clflush(h->set[k]);
        }
        _mm_mfence();
    }

    while (!h->stop && !g_stop) {
        volatile uint64_t *agg1, *agg2;
        uint64_t pat1 = 0, pat2 = 0;

        if (check) {
            /* Neighbouring entries of the measured set. They all hit the
             * same bank in different rows, so every pair is a real row
             * conflict; rotating gives every set member its turn instead of
             * hammering the same two lines for the whole test. */
            int i = (int)(iter % (uint64_t)h->nset);
            int j = (i + 1) % h->nset;
            agg1 = (volatile uint64_t *)h->set[i];
            agg2 = (volatile uint64_t *)h->set[j];
            pat1 = queueoverflow_agg_word(h, h->set[i]);
            pat2 = queueoverflow_agg_word(h, h->set[j]);
        } else {
            size_t r = (iter * 7) % (rows - 2);
            agg1 = (volatile uint64_t *)(h->buf + r     * DRAM_ROW);
            agg2 = (volatile uint64_t *)(h->buf + (r+2) * DRAM_ROW);
        }

        /* Hammer the pair; the victim zone is the parent's business */
        for (int rep = 0; rep < HAMMER_REPS / 10 && !h->stop && !g_stop; rep++) {
            _mm_clflush((void*)agg1);
            _mm_clflush((void*)agg2);
            _mm_mfence();
            uint64_t v1 = *agg1, v2 = *agg2;
            if (check && ((v1 ^ pat1) | (v2 ^ pat2))) {
                h->err += queueoverflow_check_line(h, agg1, pat1)
                        + queueoverflow_check_line(h, agg2, pat2);
                /* Word 0 reads correctly again: a transient read error */
                if (v1 != pat1 && *agg1 == pat1) {
                    log_error(h->tid, "QueueOverflow",
                              (uint64_t)((const uint8_t *)agg1 - h->base),
                              pat1, v1, agg1);
                    h->err++;
                }
                if (v2 != pat2 && *agg2 == pat2) {
                    log_error(h->tid, "QueueOverflow",
                              (uint64_t)((const uint8_t *)agg2 - h->base),
                              pat2, v2, agg2);
                    h->err++;
                }
            }
            _mm_mfence();
        }
        /* The last pulse brought both full lines in */
        if (check && !g_stop)
            h->err += queueoverflow_check_line(h, agg1, pat1)
                    + queueoverflow_check_line(h, agg2, pat2);
        iter++;
    }
    return NULL;
}

static uint64_t test_queueoverflow(ThreadCtx *ctx)
{
    uint64_t *p    = (uint64_t *)ctx->buf;
    size_t    n    = ctx->size / sizeof(uint64_t);
    uint64_t  err  = 0, iter = 0;

    /* Aggressor subthread operates on one quarter of our buffer (v0.11.0:
     * which one depends on the pass, see the header comment).
     * v5.0: additionally capped to STRESS_WINDOW_BYTES within that
     * quarter (fixed offset for the whole call, derived from ctx->seed) -
     * same reasoning as test_rowhammer: without the cap, QueueOverflow's
     * aggressor rotates through millions of rows once each instead of
     * hammering the same rows repeatedly. NOT for disturbance/bitflip
     * purposes (see header comment above, D-06) - a tight, repeated window
     * maximizes the rate of Activate/Precharge commands the IMC has to
     * schedule alongside the victim-zone traffic, which is what this test
     * actually stresses. */
    /* v0.11.0: aggressor quarter rotates with the pass, see the header
     * comment. Bounds in words; the last quarter takes the remainder. */
    size_t q_words       = n / 4;
    size_t agg_q         = (size_t)((ctx->pass + 2) & 3);
    size_t agg_lo        = agg_q * q_words;
    size_t agg_hi        = (agg_q == 3) ? n : agg_lo + q_words;
    size_t agg_offset    = agg_lo * sizeof(uint64_t);
    size_t agg_zone_size = (agg_hi - agg_lo) * sizeof(uint64_t);
    size_t agg_win       = STRESS_WINDOW_BYTES;
    if (agg_win > agg_zone_size) agg_win = agg_zone_size;
    size_t agg_max_start = agg_zone_size - agg_win;
    /* v0.9.2: window position through mix64() instead of ctx->seed directly.
     * ctx->seed carries the pass number in bit 16 and the test index in the
     * lowest bits (see main()); a plain modulus passes that closeness on
     * unchanged, so the windows of two passes ended up next to each other
     * instead of covering different memory. Same fix as in
     * compute_stress_window(). */
    size_t agg_win_off   = (agg_max_start > 0)
        ? (size_t)(mix64(ctx->seed ^ 0x48414D53544F524DULL) % agg_max_start)
        : 0;
    agg_win_off -= agg_win_off % DRAM_ROW;

    HammerSubCtx hctx = {
        .buf  = ctx->buf + agg_offset + agg_win_off,
        .size = agg_win,
        .nset = 0,
        .stop = 0,
        .tid  = ctx->thread_id,
        .base = ctx->buf,
        .seed = ctx->seed,
        .err  = 0,
    };

    /* Align the aggressor window to a cache line: ctx->size / 4 * 3 is not
     * necessarily 64-byte aligned, and a "line" spread over two cache lines
     * would hit two banks instead of one -- which is exactly what the
     * measurement below is supposed to rule out. */
    {
        size_t adj = (size_t)(-(uintptr_t)hctx.buf) & (CACHE_LINE - 1);
        if (adj < hctx.size) { hctx.buf += adj; hctx.size -= adj; }
    }

    /* Measure the aggressor pair (see the header comment). Once per test
     * invocation in the PARENT, not in the subthread: the search needs the
     * deadline and the byte accounting from ctx, and its cost (about 37000
     * DRAM accesses) only pays off against 50000 hammer pulses per round if
     * it does not run per round. A new seed per pass means a new base line
     * and therefore a different bank set. */
    {
        size_t agg_pages = hctx.size / PAGE_BYTES;
        /* Do not queue up on the lock if the test is over anyway -- the
         * search would only abort inside itself, and the wait would eat the
         * time of the threads behind us. */
        if (agg_pages >= 8 &&
            !(ctx->use_deadline && deadline_passed(&ctx->deadline))) {
            pthread_mutex_lock(&g_bankset_lock);
            uint64_t bs_seed = mix64(ctx->seed ^ 0x9F3B17C5E20A4D61ULL);
            size_t   bp = (size_t)(mix64(bs_seed) % (uint64_t)agg_pages);
            size_t   po = (size_t)(mix64(bs_seed ^ 0x5A5AULL)
                                   % (uint64_t)(PAGE_BYTES / CACHE_LINE))
                          * CACHE_LINE;
            uint8_t *base = hctx.buf + bp * PAGE_BYTES + po;
            uint64_t bs_bytes = 0;
            int n = bankset_discover(hctx.buf, hctx.size, base,
                                     &hctx.set[1], BANKSET_MAX - 1, bs_seed,
                                     ctx, &bs_bytes);
            /* base belongs to the set by construction (everything was
             * measured against it), so it goes in front as entry 0. That way
             * a single verified partner already forms a usable pair. */
            hctx.set[0] = base;
            hctx.nset   = n + 1;
            __atomic_fetch_add(&g_bytes_done, bs_bytes, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_bankset_lock);
        }
    }

    /* Wait until every thread has measured -- see g_bankset_gate. Counted up
     * on EVERY path, including the ones that skipped the search, otherwise
     * the others would sit here until the timeout. */
    {
        __atomic_fetch_add(&g_bankset_gate, 1, __ATOMIC_RELAXED);
        int    target = (g_nthreads > 0) ? g_nthreads : 1;
        double t_gate = now_secs();
        while (__atomic_load_n(&g_bankset_gate, __ATOMIC_RELAXED) < target) {
            if (g_stop || (ctx->use_deadline && deadline_passed(&ctx->deadline)))
                break;
            if ((now_secs() - t_gate) * 1000.0 >= BANKSET_GATE_MS)
                break;
            usleep(1000);   /* sleep, do not spin: the measuring threads
                             * need the CPU more than we do */
        }
    }

    pthread_t agg_tid;
    pthread_create(&agg_tid, NULL, queueoverflow_aggressor, &hctx);

    /* Main thread: write + verify the other three quarters while the
     * aggressor hammers -- at most two segments, below and above it. */
    size_t seg_lo[2] = { 0, agg_hi };
    size_t seg_hi[2] = { agg_lo, n };
    size_t n_victim  = agg_lo + (n - agg_hi);
    /* Full coverage mode does not move the zones within a pass (the
     * aggressor runs in a subthread on a bank set measured once per
     * invocation); it reports the 75 % of this pass. */
    if (g_full_coverage) {
        ctx->cov_used  = 1;
        ctx->cov_bytes = n_victim * sizeof(uint64_t);
    }

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xFACEB00CDEADULL)
                                  ^ ((uint64_t)ctx->thread_id << 40);
        uint64_t s = seed;
        uint64_t bytes_iter = 0;
        size_t i;

        /* Write victim zone */
        for (int sg = 0; sg < 2; sg++) {
            for (i = seg_lo[sg]; i < seg_hi[sg]; i++) {
                /* C-11: mid-loop deadline check, masked (0xFFFF). The label
                 * sits deliberately BEFORE the pthread_join() below, not
                 * directly before "ctx->errors += err" - the aggressor
                 * subthread has to be stopped and collected cleanly on every
                 * exit, otherwise it keeps running orphaned. */
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto queueoverflow_done;
                }
                p[i] = xorshift64(&s);
                bytes_iter += sizeof(uint64_t);
            }
        }
        _mm_mfence();
        for (int sg = 0; sg < 2; sg++)
            flush_buffer((const uint8_t *)(p + seg_lo[sg]),
                         (seg_hi[sg] - seg_lo[sg]) * sizeof(uint64_t));

        /* Verify victim zone — aggressor is hammering concurrently */
        s = seed;
        for (int sg = 0; sg < 2; sg++) {
            for (i = seg_lo[sg]; i < seg_hi[sg] && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto queueoverflow_done;
                }
                uint64_t exp = xorshift64(&s);
                if (p[i] != exp) {
                    log_error(ctx->thread_id, "QueueOverflow",
                              (uint64_t)i * 8, exp, p[i],
                              &p[i]);
                    err++;
                }
                bytes_iter += sizeof(uint64_t);
            }
        }
        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* Victim write + victim verify (aggressor subthread pulses run
         * asynchronously in the background and are deliberately not counted
         * here, since they cannot be quantified deterministically per
         * iteration). */
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
queueoverflow_done:

    hctx.stop = 1;
    pthread_join(agg_tid, NULL);
    err += hctx.err;

    ctx->errors += err;
    return err;
}

/* --- LLCEvict ------------------------------------------------------------
 * Writes more data than the LLC can hold, without an explicit clflush: the
 * cache evicts itself by exceeding its capacity, so write-backs reach the
 * IMC at points in time the test does not control.
 * Cross eviction (v0.12.0, review of tests 0-4, points 5 and 9): the buffer
 * is split into halves A and B. Each iteration verifies A block by block
 * (4 KiB) while it rewrites B block by block, then verifies B while it
 * rewrites A with the next pattern. Verify reads, RFOs of the new stores
 * and write-backs of evicted lines reach the controller at the same time,
 * and every half is read back one half later than it was written. No pass
 * is left unverified (before: A was written twice per iteration and the
 * second pattern never checked, and each read-back ran as its own pass).
 * 16 threads: 72 GB/s at the DRAM, two reads per write (UMC, 03.12.2026).
 * PRECONDITION, not checked at runtime (D-09): each half must be larger
 * than the LLC, otherwise the verify reads hit the cache instead of DRAM -
 * errors would still be real (no false positives), but the test loses its
 * effect. Critical with a small RAM% share or many threads.
 * ---------------------------------------------------------------------- */
#define LLCEVICT_BLOCK 512   /* words per block = 4 KiB */

static inline uint64_t llcevict_seed_a(const ThreadCtx *ctx, uint64_t it)
{
    return ctx->seed ^ (it * 0x123456789ABCULL);
}
static inline uint64_t llcevict_seed_b(const ThreadCtx *ctx, uint64_t it)
{
    return ~llcevict_seed_a(ctx, it) ^ (it * 0xFEDCBA987654ULL);
}

/* One cross pass: verify `ver` (stream sv) block by block and rewrite `wr`
 * (stream sw) block by block in between. Returns 1 on deadline. */
static int llcevict_cross(ThreadCtx *ctx, uint64_t *ver, size_t ver_off,
                      uint64_t sv, uint64_t *wr, uint64_t sw, size_t half,
                      uint64_t *err, uint64_t *bytes_iter)
{
    for (size_t b = 0; b < half && !g_stop; b += LLCEVICT_BLOCK) {
        if ((b & 0xFFFF) == 0 && ctx->use_deadline &&
            deadline_passed(&ctx->deadline))
            return 1;
        size_t e = (half - b < LLCEVICT_BLOCK) ? half : b + LLCEVICT_BLOCK;
        for (size_t i = b; i < e; i++) {
            uint64_t exp = xorshift64(&sv);
            if (ver[i] != exp) {
                log_error(ctx->thread_id, "LLCEvict",
                          (uint64_t)(ver_off + i) * 8, exp, ver[i], &ver[i]);
                (*err)++;
            }
        }
        for (size_t i = b; i < e; i++)
            wr[i] = xorshift64(&sw);
        *bytes_iter += 2 * (e - b) * sizeof(uint64_t);
    }
    return 0;
}

static uint64_t test_llcevict(ThreadCtx *ctx)
{
    uint64_t *p    = (uint64_t *)ctx->buf;
    size_t    n    = ctx->size / sizeof(uint64_t);
    uint64_t  err  = 0, iter = 0;
    size_t    half = n / 2;
    uint64_t *winA = p;
    uint64_t *winB = p + half;
    uint64_t  bytes_iter = 0;

    /* A holds SA(0) before the first iteration. */
    uint64_t s = llcevict_seed_a(ctx, 0);
    for (size_t i = 0; i < half; i++) {
        if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
            deadline_passed(&ctx->deadline))
            goto llcevict_done;
        winA[i] = xorshift64(&s);
        bytes_iter += sizeof(uint64_t);
    }

    do {
        /* verify A (SA(iter)) while writing B (SB(iter)) */
        if (llcevict_cross(ctx, winA, 0, llcevict_seed_a(ctx, iter), winB,
                       llcevict_seed_b(ctx, iter), half, &err, &bytes_iter))
            goto llcevict_done;
        if (g_stop) break;
        /* verify B (SB(iter)) while writing A (SA(iter + 1)) */
        if (llcevict_cross(ctx, winB, half, llcevict_seed_b(ctx, iter), winA,
                       llcevict_seed_a(ctx, iter + 1), half, &err, &bytes_iter))
            goto llcevict_done;

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
        bytes_iter = 0;
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
llcevict_done:
    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);

    ctx->errors += err;
    return err;
}

/* --- SoakRetain (v0.8.1) ---------------------------------------------------
 * Real retention over seconds instead of microseconds.
 *
 * Distinction from REFIBoundary (up to v0.10.7): it waited at real tREFI
 * thresholds, so consistently below 30 us.
 * It therefore measured the refresh WINDOW alignment. A cell that only loses
 * its charge after several hundred milliseconds was never caught by it -- but
 * that is
 * exactly the failure mode that appears with an aggressively raised tREFI
 * (65535 nCK is common on AM5): the refresh still arrives, just too rarely
 * for the weakest cells.
 * v0.11.0: its successor HotRetain rests past tREFW as well, at full heat;
 * SoakRetain keeps the longer rest at half the heat (see test_hotretain()).
 *
 * Sequence per iteration: write the pattern, flush (the data MUST be in
 * DRAM, otherwise the verification checks the cache), leave it untouched
 * for several seconds, verify.
 *
 * ROLE SPLIT, do not optimize away: during the rest phase, a test in which
 * all threads soak at the same time would idle the entire memory -- the
 * modules cool down while doing so, and retention is strongly temperature
 * dependent. The test would take away its own error condition. Therefore
 * only the threads with an even (thread_id + iter) sum soak per iteration,
 * while the others flood their own buffer and keep the ranks warm. The roles
 * swap every iteration so that every buffer is alternately checked and
 * heated.
 *
 * Deliberately WITHOUT a barrier between the threads (same rationale as in
 * PMICLoadStep, see there and at test_falseshare()): the threads start an
 * iteration approximately at the same time anyway, and the soak duration is
 * a fixed wall clock value. An offset of a few milliseconds at most
 * shortens the thermal overlap -- it cannot produce a false positive, since
 * every thread works exclusively in its own ctx->buf.
 *
 * The patterns alternate between both polarities (0xFF/0x00) and both
 * checkerboard phases, one step per soak of a thread (soakretain_phase()). Which logic level means "discharged"
 * depends on whether the cell is wired as a true or anti cell -- that
 * cannot be told from the outside, so both directions have to run.
 * ---------------------------------------------------------------------- */
#define SOAK_MAX_SECS  4.0    /* upper bound of a single rest phase         */
#define SOAK_MIN_SECS  0.20   /* below this the pass is not worth it        */
#define SOAK_PHASES    4

static inline uint64_t soak_word(int phase)
{
    switch (phase) {
    case 0:  return 0xFFFFFFFFFFFFFFFFULL;
    case 1:  return 0x0000000000000000ULL;
    case 2:  return 0xAAAAAAAAAAAAAAAAULL;
    default: return 0x5555555555555555ULL;
    }
}

/* Pattern index of an iteration. v0.12.1 (review of tests 20-24, point 69):
 * (iter / 2), not iter -- a thread soaks only every second iteration (role
 * (thread_id + iter) & 1), so with iter % 4 even threads rested only with
 * 0xFF/0xAA and odd threads only with 0x00/0x55. Now every thread rests with
 * all four patterns. */
static inline int soakretain_phase(uint64_t iter)
{
    return (int)((iter / 2) % SOAK_PHASES);
}

static uint64_t test_soakretain(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    if (n == 0) return 0;

    do {
        uint64_t bytes_iter = 0;
        size_t   i;
        int      phase   = soakretain_phase(iter);
        uint64_t val     = soak_word(phase);
        /* The role swaps per iteration so that every buffer is alternately
         * checked and used as a heater. */
        int      is_soaker = (((ctx->thread_id + (int)iter) & 1) == 0);

        if (is_soaker) {
            /* Phase 1: write the pattern and force it into DRAM. */
            for (i = 0; i < n; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto soakretain_done;
                }
                p[i] = val;
                bytes_iter += sizeof(uint64_t);
            }
            flush_buffer(ctx->buf, ctx->size);
            _mm_mfence();

            /* Phase 2: rest. NO access to ctx->buf -- that is the test.
             * Duration coupled to the remaining runtime: a 4 s soak in a
             * 10 s sandbox run would never reach the verification. */
            double remain = ctx->use_deadline
                          ? deadline_remaining(&ctx->deadline) : SOAK_MAX_SECS;
            double soak   = remain / 4.0;
            if (soak > SOAK_MAX_SECS) soak = SOAK_MAX_SECS;
            if (soak >= SOAK_MIN_SECS) {
                double until = now_secs() + soak;
                while (!g_stop && now_secs() < until)
                    usleep(20000);   /* sleep, do not spin: the buffer should
                                      * rest, not heat up the CPU */
            }

            /* Phase 3: verify. The buffer has not been touched since the
             * flush, so every read access goes to DRAM. */
            for (i = 0; i < n && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto soakretain_done;
                }
                if (p[i] != val) {
                    log_error(ctx->thread_id, "SoakRetain",
                              (uint64_t)i * sizeof(uint64_t), val, p[i],
                              &p[i]);
                    err++;
                }
                bytes_iter += sizeof(uint64_t);
            }
        } else {
            /* Heater: maximum DRAM traffic in its own buffer while the
             * soakers rest. NT stores, so that the traffic really passes the
             * cache and reaches the modules, generating heat there -- a
             * heater running cache-resident would be ineffective.
             * Deliberately without verification: only the load counts here,
             * and a verify pass would halve the write throughput. This
             * thread's buffer is checked itself in the next iteration. */
            double remain = ctx->use_deadline
                          ? deadline_remaining(&ctx->deadline) : SOAK_MAX_SECS;
            double heat   = remain / 4.0;
            if (heat > SOAK_MAX_SECS) heat = SOAK_MAX_SECS;
            if (heat < SOAK_MIN_SECS) heat = SOAK_MIN_SECS;
            double until  = now_secs() + heat;
            uint64_t hs   = ctx->seed ^ (iter * 0x9E3779B97F4A7C15ULL);

            i = 0;
            while (!g_stop && now_secs() < until) {
                for (size_t k = 0; k < 4096; k++) {
                    _mm_stream_si64((long long *)(p + i),
                                    (long long)xorshift64(&hs));
                    if (++i >= n) i = 0;
                }
                _mm_sfence();
                bytes_iter += 4096 * sizeof(uint64_t);
                if (ctx->use_deadline && deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto soakretain_done;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
soakretain_done:;

    ctx->errors += err;
    return err;
}


/* --- 14. HotRetain (v0.11.0, replaces REFIBoundary) ---------------------
 * Retention at full heat. Every thread splits its chunk into two halves:
 * one rests with a solid pattern while the thread streams into the other,
 * then the resting half is verified and the roles swap.
 *
 * Up to v0.10.7 REFIBoundary busy-waited single tREFI intervals on a 4 MiB
 * window. A cell there rested about 3.5 ms -- far below the refresh window
 * tREFW = 8192 x tREFI (179 ms at 65535 nCK and 6000 MT/s), so a cell that
 * only loses its charge between two refreshes was never caught. Now every
 * line rests HOT_REST_TREFW x tREFW (upper bound from refresh_trefw_secs()):
 * at least one full refresh interval without access, whatever the refresh
 * phase at the moment of the write.
 *
 * Heat is the other lever, retention roughly halves per ~10 K. The DIMM
 * temperature follows sustained traffic, not the ACT rate (measured at the
 * SPD hub sensor): the streaming tests form the plateau, the old busy waits
 * sat ~4 K below it. Unlike SoakRetain no thread sleeps -- every thread
 * heats while its other half rests, so the modules stay on the plateau.
 * SoakRetain keeps the longer rest (seconds) at half the heat.
 *
 * Patterns from soak_word(): both polarities and both checkerboard phases,
 * true/anti cells cannot be told apart from the outside. The index runs
 * (iter + iter/2) & 3 so that both halves see all four over time (plain
 * iter & 3 would give half A only phases 0 and 2).
 *
 * The heater writes random data, not the pattern: a solid pattern hardly
 * toggles the bus. It reads and writes random lines (16 reads in flight,
 * then 16 line writes), which gave the highest DIMM temperature of four
 * heaters measured on air cooling (+1.5 K over a sequential NT-store
 * stream). Its last pass writes the next pattern, which starts that half's
 * rest. Heater data is not verified (as in SoakRetain): only the load
 * counts, and that half is checked in the next iteration anyway.
 *
 * All writes are NT stores. A cached copy of the line is evicted by them, so
 * the rest really happens in DRAM and the verification reads from DRAM,
 * also with a buffer smaller than the LLC.
 * ---------------------------------------------------------------------- */
#define HOT_REST_TREFW  4      /* rest per half, in units of tREFW      */
#define TREFW_REFS  8192   /* REF commands per refresh window tREFW */

#define TREFI_MAX_NCK   65535  /* tREFI register maximum on AM5          */
#define TREFW_BOUND_MTS 5600   /* slowest common DDR5 OC data rate       */

/* Upper bound of tREFW: tREFI at its register maximum at 5600 MT/s
 * (tCK = 2000 / MT/s ns), 192 ms. Up to v0.11.0 an exact value from [7]
 * (frequency + tREFI) could shorten it -- at 6000 MT/s / 65535 nCK by 7 %,
 * which only changed how often a half is checked, not how much of the run
 * the cells spend resting (the heat phase fills the difference). Four of
 * these bounds are still at least one full tREFW down to 1400 MT/s. */
static double refresh_trefw_secs(void)
{
    return (double)TREFI_MAX_NCK * 2000.0 / TREFW_BOUND_MTS * TREFW_REFS / 1e9;
}

/* Heater building blocks. Lines are whole 64-byte lines, so the eight NT
 * stores of hot_write_line() fill one write-combining buffer and leave as a
 * single line write. */
static inline size_t hot_rand_line(uint64_t *s, size_t nl)
{
    return (size_t)(((unsigned __int128)xorshift64(s) * nl) >> 64);
}

static inline void hot_write_line(uint64_t *line, uint64_t *s)
{
    for (int w = 0; w < 8; w++)
        _mm_stream_si64((long long *)(line + w), (long long)xorshift64(s));
}

static inline uint64_t hot_read_line(const uint64_t *line)
{
    uint64_t a = 0;
    for (int w = 0; w < 8; w++) a ^= line[w];
    return a;
}

static inline int hot_phase(uint64_t iter)
{
    return (int)((iter + iter / 2) & 3);
}

static uint64_t test_hotretain(ThreadCtx *ctx)
{
    /* Halves in whole cache lines, so that no line is shared between the
     * resting and the heated half. */
    size_t    half  = (ctx->size / sizeof(uint64_t) / 2) & ~(size_t)7;
    uint64_t *p     = (uint64_t *)ctx->buf;
    uint64_t  err   = 0, iter = 0;
    uint64_t  bytes_iter = 0;
    double    trefw = refresh_trefw_secs();
    size_t    i;

    if (half == 0) { ctx->errors += err; return err; }

    /* Half A gets the first pattern; its rest starts after this pass. */
    {
        uint64_t val = soak_word(hot_phase(0));
        for (i = 0; i < half; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto hotretain_done;
            }
            _mm_stream_si64((long long *)(p + i), (long long)val);
            bytes_iter += sizeof(uint64_t);
        }
        _mm_sfence();
    }
    double rest_from = now_secs();

    do {
        uint64_t *soak = (iter & 1) ? p + half : p;
        uint64_t *heat = (iter & 1) ? p : p + half;
        uint64_t  val  = soak_word(hot_phase(iter));
        uint64_t  nxt  = soak_word(hot_phase(iter + 1));
        uint64_t  hs   = ctx->seed ^ (iter * 0x9E3779B97F4A7C15ULL);

        /* Rest duration coupled to the remaining runtime as in SoakRetain:
         * otherwise a short sandbox run never reaches the verification. */
        double rest   = HOT_REST_TREFW * trefw;
        double remain = ctx->use_deadline
                      ? deadline_remaining(&ctx->deadline) : rest;
        if (rest > remain / 4.0) rest = remain / 4.0;
        double until  = rest_from + rest;

        /* Phase 1: heat. IDD7-like: 16 independent random line reads in
         * flight (prefetched, so the banks are opened in parallel), then 16
         * random whole-line NT writes, in the other half until the resting
         * half has reached its rest time. Reads and writes both count as
         * traffic. */
        size_t   nl  = half / 8;
        uint64_t acc = 0;
        while (!g_stop && now_secs() < until) {
            for (size_t g = 0; g < 32; g++) {
                size_t ra[16], wa[16];
                for (int j = 0; j < 16; j++) {
                    ra[j] = hot_rand_line(&hs, nl);
                    wa[j] = hot_rand_line(&hs, nl);
                    _mm_prefetch((const char *)(heat + 8 * ra[j]),
                                 _MM_HINT_T0);
                }
                for (int j = 0; j < 16; j++)
                    acc ^= hot_read_line(heat + 8 * ra[j]);
                for (int j = 0; j < 16; j++)
                    hot_write_line(heat + 8 * wa[j], &hs);
            }
            hs ^= acc; if (!hs) hs = 1;   /* keeps the reads alive */
            _mm_sfence();
            bytes_iter += 512 * 64 * 2;
            if (ctx->use_deadline && deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto hotretain_done;
            }
        }

        /* Phase 2: the next pattern into the heated half -- its rest starts
         * when this pass ends. */
        for (i = 0; i < half; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto hotretain_done;
            }
            _mm_stream_si64((long long *)(heat + i), (long long)nxt);
            bytes_iter += sizeof(uint64_t);
        }
        _mm_sfence();
        double next_from = now_secs();

        /* Phase 3: verify the resting half. Untouched since its NT pass, so
         * every read goes to DRAM. */
        for (i = 0; i < half && !g_stop; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto hotretain_done;
            }
            if (soak[i] != val) {
                log_error(ctx->thread_id, "HotRetain",
                          (uint64_t)((uint8_t *)(soak + i) - ctx->buf), val,
                          soak[i], &soak[i]);
                err++;
            }
            bytes_iter += sizeof(uint64_t);
        }
        rest_from = next_from;

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
        bytes_iter = 0;
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
hotretain_done:;

    ctx->errors += err;
    return err;
}


/* --- DependentChain --------------------------------------------------------------
 * Dependent read chain over lines: word 0 of every line holds the index of
 * the next line, so at most one read per thread is in flight (isolated
 * reads with a pause in between). Words 1-7 are check words. Detection does
 * NOT come from the chain: every step verifies the seven check words and
 * compares the pointer with the expected successor, stopping at the first
 * wrong pointer, so an error is found at the corrupted word itself and
 * nothing propagates.
 * What the timing sweep supports is the write pass: the check words are
 * stored in Feistel word order with normal stores, i.e. scattered RFOs and
 * write-backs. At tWTR_L -5 and tCL -2 DependentChain and PointerChase fail
 * within 2-4 s, RdRdStress (sequential writes) does not.
 * Chain over lines since v0.12.0 (before: a word chain that verified one
 * word per line): an iteration is about 4x shorter, 16 threads 909 M
 * activates per second against 488 M before (UMC, 03.12.2026).
 * ---------------------------------------------------------------------- */
static uint64_t test_dependentchain(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    static const size_t MAX_WINDOW = 64UL * 1024 * 1024; /* 2^26 words */
    size_t wn = (n < MAX_WINDOW) ? n : MAX_WINDOW;
    wn &= ~(size_t)7;                     /* whole lines */
    size_t wl = wn / 8;
    if (wl < 2) { ctx->errors += err; return err; }

    int hb_l = feistel_half_bits_for(wl);
    int hb_w = feistel_half_bits_for(wn);

    CoverWalk cw = { .ntiles = 0 };
    size_t    cov_off = g_full_coverage
        ? cover_begin(ctx, &cw, wn * sizeof(uint64_t), sizeof(uint64_t), 0) : 0;

    do {
        if (iter > 0) cover_advance(ctx, &cw, iter, &cov_off);
        uint64_t seed     = ctx->seed ^ (iter * 0xABCD1234EF005678ULL)
                                      ^ ((uint64_t)ctx->thread_id << 32);
        uint64_t key      = seed ^ 0xFEEDBEEF00000000ULL;
        uint64_t key2     = seed ^ 0x0BADC0DE00000000ULL;
        uint64_t permkey  = seed ^ 0x5A5A5A5A5A5A5A5AULL;
        uint64_t permkey2 = seed ^ 0xA5C3A5C3A5C3A5C3ULL;
        uint64_t bytes_iter = 0;

        size_t span = n - wn + 1;
        size_t window_start =
            (size_t)(((mix64(ctx->seed) % (uint64_t)span) + iter * (wn / 2))
                     % (uint64_t)span);
        if (cw.ntiles) window_start = cov_off / sizeof(uint64_t);
        uint64_t *wp = p + window_start;

        #define DEPCHAIN_PERM_LINE(k) feistel_permute((uint64_t)(k), permkey,  hb_l, wl)
        #define DEPCHAIN_PERM_WORD(k) feistel_permute((uint64_t)(k), permkey2, hb_w, wn)

        /* chain: word 0 of every line points to the next line */
        uint64_t cur = DEPCHAIN_PERM_LINE(0);
        for (size_t k = 0; k < wl; k++) {
            if ((k & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto dependentchain_done;
            }
            uint64_t nxt = DEPCHAIN_PERM_LINE((k + 1) % wl);
            wp[cur * 8] = nxt ^ key;
            cur = nxt;
            bytes_iter += sizeof(uint64_t);
        }
        /* check words 1..7 of every line, scattered word order */
        for (size_t k = 0; k < wn; k++) {
            if ((k & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto dependentchain_done;
            }
            uint64_t j = DEPCHAIN_PERM_WORD(k);
            if ((j & 7) == 0) continue;
            wp[j] = j ^ key2;
            bytes_iter += sizeof(uint64_t);
        }
        flush_buffer((uint8_t *)wp, wn * sizeof(uint64_t));

        size_t pos = (size_t)DEPCHAIN_PERM_LINE(0);
        for (size_t step = 0; step < wl && !g_stop; step++) {
            if ((step & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto dependentchain_done;
            }
            size_t    expected = (size_t)DEPCHAIN_PERM_LINE((step + 1) % wl);
            uint64_t *line     = wp + pos * 8;
            uint64_t  raw      = *(volatile uint64_t *)line;
            size_t    actual   = (size_t)(raw ^ key);

            uint64_t d = 0;
            for (size_t w = 1; w < 8; w++)
                d |= line[w] ^ ((uint64_t)(pos * 8 + w) ^ key2);
            if (d) {
                for (size_t w = 1; w < 8; w++) {
                    uint64_t exp = (uint64_t)(pos * 8 + w) ^ key2;
                    uint64_t got = *(volatile uint64_t *)(line + w);
                    if (got != exp) {
                        log_error(ctx->thread_id, "DependentChain",
                                  (uint64_t)(window_start + pos * 8 + w) * 8,
                                  exp, got,
                                  (const volatile uint64_t *)(line + w));
                        err++;
                    }
                }
            }
            if (actual != expected) {
                log_error(ctx->thread_id, "DependentChain",
                          (uint64_t)(window_start + pos * 8) * 8,
                          (uint64_t)expected ^ key, raw,
                          (const volatile uint64_t *)line);
                err++;
                break;
            }
            pos = actual;
            bytes_iter += 64;
        }
        #undef DEPCHAIN_PERM_LINE
        #undef DEPCHAIN_PERM_WORD

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, 2ULL * wn * sizeof(uint64_t), __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
dependentchain_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}

/* --- PointerChase ----------------------------------------------------------
 * Scattered write pass (one word store per Feistel index: an RFO plus a
 * write-back for nearly every store, the property the timing sweep
 * supports), then independent reads of whole lines in a second Feistel
 * order with a prefetch batch of 16 lines; every line is verified in full
 * (v0.12.0, review point 8; before: one word read and checked per index).
 * Unlike RdRdStress (dense random reads) the weight lies on the scattered
 * writes. The window stays 2^26 words; the line domain 2^23 costs 50 %
 * Feistel rejection.
 * ---------------------------------------------------------------------- */
#define POINTERCHASE_BATCH 16

static uint64_t test_pointerchase(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    if (n < 2) { ctx->errors += err; return err; }

    static const size_t MAX_WINDOW = 64UL * 1024 * 1024; /* 2^26 words */
    size_t wn = (n < MAX_WINDOW) ? n : MAX_WINDOW;
    size_t wl = wn / 8;

    int half_bits = feistel_half_bits_for(wn);
    int hb_l      = feistel_half_bits_for(wl ? wl : 1);

    CoverWalk cw = { .ntiles = 0 };
    size_t    cov_off = g_full_coverage
        ? cover_begin(ctx, &cw, wn * sizeof(uint64_t), sizeof(uint64_t), 0) : 0;

    do {
        if (iter > 0) cover_advance(ctx, &cw, iter, &cov_off);
        uint64_t seed     = ctx->seed ^ (iter * 0x9E3779B97F4A7C15ULL)
                                      ^ ((uint64_t)ctx->thread_id << 40);
        uint64_t key      = seed ^ 0xC0FFEE0000000000ULL;
        uint64_t permkey  = seed ^ 0x3C3C3C3C3C3C3C3CULL;
        uint64_t permkey2 = seed ^ 0xC3C3C3C3C3C3C3C3ULL;
        uint64_t bytes_iter = 0;

        size_t span = n - wn + 1;
        size_t window_start =
            (size_t)(((mix64(ctx->seed) % (uint64_t)span) + iter * (wn / 2))
                     % (uint64_t)span);
        if (cw.ntiles) window_start = cov_off / sizeof(uint64_t);
        uint64_t *wp = p + window_start;

        /* Write: unchanged, scattered word stores */
        for (size_t i = 0; i < wn; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto pointerchase_done;
            }
            uint64_t idx = feistel_permute((uint64_t)i, permkey, half_bits, wn);
            wp[idx] = idx ^ key;
            bytes_iter += sizeof(uint64_t);
        }
        flush_buffer((uint8_t *)wp, wn * sizeof(uint64_t));

        /* Read: whole lines in a second permutation, batch prefetch */
        for (size_t i = 0; i < wl && !g_stop; i += POINTERCHASE_BATCH) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto pointerchase_done;
            }
            size_t lb[POINTERCHASE_BATCH];
            size_t nb = (wl - i < POINTERCHASE_BATCH) ? wl - i : POINTERCHASE_BATCH;
            for (size_t b = 0; b < nb; b++) {
                lb[b] = (size_t)feistel_permute(i + b, permkey2, hb_l, wl) * 8;
                _mm_prefetch((const char *)(wp + lb[b]), _MM_HINT_T0);
            }
            for (size_t b = 0; b < nb; b++) {
                uint64_t d = 0;
                for (size_t w = 0; w < 8; w++)
                    d |= wp[lb[b] + w] ^ ((uint64_t)(lb[b] + w) ^ key);
                if (!d) continue;
                for (size_t w = 0; w < 8; w++) {
                    size_t   idx = lb[b] + w;
                    uint64_t exp = (uint64_t)idx ^ key;
                    uint64_t got = *(volatile uint64_t *)(wp + idx);
                    if (got != exp) {
                        log_error(ctx->thread_id, "PointerChase",
                                  (uint64_t)(window_start + idx) * 8, exp, got,
                                  (const volatile uint64_t *)(wp + idx));
                        err++;
                    }
                }
            }
            bytes_iter += nb * 64;
        }
        /* words past the last whole line */
        for (size_t idx = wl * 8; idx < wn && !g_stop; idx++) {
            uint64_t exp = (uint64_t)idx ^ key;
            uint64_t got = *(volatile uint64_t *)(wp + idx);
            if (got != exp) {
                log_error(ctx->thread_id, "PointerChase",
                          (uint64_t)(window_start + idx) * 8, exp, got,
                          (const volatile uint64_t *)(wp + idx));
                err++;
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
pointerchase_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}

/* --- AddrBitReverse -----------------------------------------------------------
 * FFT bit reversal access pattern: the word index is mirrored bit by bit.
 * Phase 1 writes sequentially, phase 2 reads whole lines in bit-reversed
 * line order, phase 3 stores words in bit-reversed order and reads the
 * window back line by line in bit-reversed line order (v0.12.0, review
 * point 21; before, both read passes fetched single words and checked one
 * word per line).
 *
 * What it does at the DRAM (review 14.11.2026, corrected in v0.12.0; the
 * earlier header claimed address-bit / dual-channel interleave stress and
 * that y-cruncher uses the pattern, neither is backed):
 *  - The reads behave like a random order (measured with the earlier word
 *    reads: 1.1-1.2 activates per read, no sign of same-bank clustering;
 *    Zen 4/5 hash the bank bits). The fastest changing bits are the TOP
 *    bits of the window, and above the 2 MiB page (4 KiB under Windows)
 *    they only pick an arbitrary physical frame.
 *  - The bit-reversed write pass is the test's own: every 8-byte store hits
 *    a line no longer in cache, one DRAM read plus one full write back, so
 *    each line is read and written eight times. 16 threads: ~600 M reads,
 *    450 M writes and 1.1 G activates per second in that phase, 22-27 % of
 *    the test time; averaged over the test 921 M activates per second
 *    with the line reads (UMC, 03.12.2026; 778 M with the word reads).
 *  - Iteration time grows linearly with the window (measured with the word
 *    reads: 12 s per GiB with 16 threads on the 9800X3D, 17 s per GiB with
 *    32 threads on a 9950X3D).
 * ---------------------------------------------------------------------- */
/* Bit reversal via masks + bswap instead of a loop. The loop used here
 * previously ran `bits` times (25-28 iterations with large buffers) and sat
 * in the critical path of address generation; measured 11-16 ns per call
 * against a constant 2.0 ns here. Bit-exactly equivalent to the old loop
 * implementation, verified exhaustively for bits<=22 and by sampling (96M
 * values) for bits up to 48. */
static inline uint64_t rampage_rev64(uint64_t v)
{
    v = ((v >> 1) & 0x5555555555555555ULL) | ((v & 0x5555555555555555ULL) << 1);
    v = ((v >> 2) & 0x3333333333333333ULL) | ((v & 0x3333333333333333ULL) << 2);
    v = ((v >> 4) & 0x0F0F0F0F0F0F0F0FULL) | ((v & 0x0F0F0F0F0F0F0F0FULL) << 4);
    return __builtin_bswap64(v);
}

static inline size_t bit_reverse(size_t val, int bits)
{
    return (size_t)(rampage_rev64((uint64_t)val) >> (64 - bits));
}

#define ADDRBITREV_BATCH 16

/* Verifies the window line by line in bit-reversed line order. phase 0:
 * q[j] = j ^ key, phase 1: q[j] = rev(j) ^ key. Returns 1 on deadline. */
static int addrbitreverse_verify(ThreadCtx *ctx, const uint64_t *q, size_t n_pow2,
                     int bits, size_t window_start, uint64_t key, int phase,
                     uint64_t *err, uint64_t *bytes_iter)
{
    int    lbits = bits - 3;
    size_t nl    = n_pow2 >> 3;
    for (size_t i = 0; i < nl && !g_stop; i += ADDRBITREV_BATCH) {
        if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
            deadline_passed(&ctx->deadline))
            return 1;
        size_t lb[ADDRBITREV_BATCH];
        size_t nb = (nl - i < ADDRBITREV_BATCH) ? nl - i : ADDRBITREV_BATCH;
        for (size_t b = 0; b < nb; b++) {
            lb[b] = bit_reverse(i + b, lbits) << 3;
            _mm_prefetch((const char *)(q + lb[b]), _MM_HINT_T0);
        }
        for (size_t b = 0; b < nb; b++) {
            uint64_t d = 0;
            for (size_t w = 0; w < 8; w++) {
                size_t j = lb[b] + w;
                uint64_t exp = (phase ? (uint64_t)bit_reverse(j, bits)
                                      : (uint64_t)j) ^ key;
                d |= q[j] ^ exp;
            }
            if (!d) continue;
            for (size_t w = 0; w < 8; w++) {
                size_t   j   = lb[b] + w;
                uint64_t exp = (phase ? (uint64_t)bit_reverse(j, bits)
                                      : (uint64_t)j) ^ key;
                uint64_t got = *(volatile uint64_t *)(q + j);
                if (got != exp) {
                    log_error(ctx->thread_id, "AddrBitReverse",
                              (uint64_t)(window_start + j) * 8, exp, got,
                              (const volatile uint64_t *)(q + j));
                    (*err)++;
                }
            }
        }
        *bytes_iter += nb * 64;
    }
    return 0;
}

static uint64_t test_addrbitreverse(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    int bits = 0;
    size_t n_pow2 = 1;
    while (n_pow2 * 2 <= n) { n_pow2 *= 2; bits++; }

    if (bits < 4) { ctx->errors += err; return err; }

    CoverWalk cw = { .ntiles = 0 };
    size_t    cov_off = g_full_coverage
        ? cover_begin(ctx, &cw, n_pow2 * sizeof(uint64_t), sizeof(uint64_t), 0)
        : 0;

    do {
        if (iter > 0) cover_advance(ctx, &cw, iter, &cov_off);
        uint64_t key = ctx->seed ^ (iter * 0x55AA55AA55AA55AAULL)
                                 ^ ((uint64_t)ctx->thread_id << 32);
        uint64_t bytes_iter = 0;
        size_t i;

        size_t span = n - n_pow2 + 1;
        size_t window_start = (n > n_pow2)
                             ? (size_t)(((mix64(ctx->seed) % (uint64_t)span)
                                         + iter * (n_pow2 / 2)) % (uint64_t)span)
                             : 0;
        if (cw.ntiles) window_start = cov_off / sizeof(uint64_t);
        uint64_t *q = p + window_start;

        /* Phase 1: write sequentially (unchanged) */
        for (i = 0; i < n_pow2; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto addrbitreverse_done;
            }
            q[i] = (uint64_t)i ^ key;
            bytes_iter += sizeof(uint64_t);
        }
        flush_buffer((uint8_t *)q, n_pow2 * sizeof(uint64_t));

        /* Phase 2: whole lines in bit-reversed line order */
        if (addrbitreverse_verify(ctx, q, n_pow2, bits, window_start, key, 0,
                      &err, &bytes_iter)) {
            __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
            goto addrbitreverse_done;
        }

        /* Phase 3: bit-reversed word stores (unchanged), then whole lines */
        if (!g_stop) {
            uint64_t key2 = ~key ^ (iter * 0xAA55AA55AA55AA55ULL);
            for (i = 0; i < n_pow2; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto addrbitreverse_done;
                }
                size_t rev = bit_reverse(i, bits);
                q[rev] = (uint64_t)i ^ key2;
                bytes_iter += sizeof(uint64_t);
            }
            flush_buffer((uint8_t *)q, n_pow2 * sizeof(uint64_t));

            if (addrbitreverse_verify(ctx, q, n_pow2, bits, window_start, key2, 1,
                          &err, &bytes_iter)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto addrbitreverse_done;
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
addrbitreverse_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}

/* --- RMWStorm --------------------------------------------------------------
 * Read-modify-write storm: atomic 64-bit operations under full load, with
 * alternating operations (XOR, ADD, then AND with ~key followed by XOR with
 * key).
 * Not a cache coherency test (corrected in v0.6.1): every thread works on
 * its own disjoint memory region (main(): ctxs[t].buf = buf + t*chunk, see
 * the comment at the thread split further below). The atomic operations
 * therefore never compete between threads - there is no MESI invalidation
 * and no fabric transfer between them.
 * The test is instead an RMW test with locked operations on thread-local
 * memory.
 *
 * What reaches the DRAM (review 14.11.2026, corrected in v0.12.0): there is
 * no read-modify-write at the DRAM. A line is read once, modified eight
 * times in L1 and written back once - the same traffic as any normal store
 * (the write passes of LLCEvict, RandomData and SubChannelPair produce it
 * too). No write-combining buffer is involved, the stores are cacheable.
 * The `lock` prefix only costs CPU time, 4.6-4.8 ns per op regardless of
 * the thread count: with 8 threads that caps the bus at ~35 % (53 % without
 * lock), with 16 threads the bus is the limit anyway (62 % against 69 %).
 * What sets it apart from RandomData with 16 threads is the share of write
 * passes with reads and writes interleaved (~69 % of its time, CAS
 * read/write 1.4 instead of 2.0). Whether that explains its detection rate
 * (best detector in the corpus) is open.
 *
 * A lock that straddles a cache line is a split lock and stalls the bus for
 * all cores (~600 ns against ~4 ns aligned). Until v0.11.3 thread chunks at
 * 6/12/24 threads were not 8-byte aligned, which is what made RMWStorm
 * collapse to ~1 GB/s on the 8400F; v0.11.4 aligns the chunks.
 * ---------------------------------------------------------------------- */
/* v0.8.15: expected value of a single word for a possibly INCOMPLETE RMW
 * phase, so that an iteration cut short by the deadline can still be
 * verified (see the rationale in test_rmwstorm()).
 *
 * `stage` counts the RMW sub-loops that were entered -- phases 2 and 3
 * consist of two of them, phases 0 and 1 of one. `done` is how far the last
 * entered sub-loop got. With (stage, done) = (1, n) resp. (2, n) this
 * reproduces exactly the expectations of a completed iteration; a cut-short
 * iteration simply passes smaller values.
 *
 * Same bookkeeping idea as PartialWrite's done_round/done_lines: without it the
 * verification cannot tell a word that was never reached from a corrupted
 * one, and every unreached word of the tail becomes a false positive. */
static inline uint64_t rmwstorm_expected(int phase, int stage, size_t done,
                                         size_t i, uint64_t init, uint64_t key)
{
    uint64_t v = init;

    if (stage >= 1 && (stage >= 2 || i < done)) {
        switch (phase) {
        case 0:  v ^= key;  break;   /* XOR storm                          */
        case 1:  v += key;  break;   /* ADD storm                          */
        case 2:  v &= ~key; break;   /* AND, first of the two sub-loops    */
        case 3:  v ^= key;  break;   /* XOR, first of the two sub-loops    */
        default: break;
        }
    }
    if (stage >= 2 && i < done) {
        switch (phase) {
        case 2:  v ^= key;  break;   /* XOR, second sub-loop (key bits 0)  */
        case 3:  v ^= key;  break;   /* XOR, second sub-loop               */
        default: break;
        }
    }
    return v;
}

/* v0.8.15: how far the recovery verification may overrun the test deadline.
 * The verification is a plain sequential read sweep and runs at streaming
 * speed, so on every machine measured so far it finishes far inside this
 * budget -- the cap only exists so that a machine with an extreme T_iter
 * cannot stretch the test measurably. */
#define RMWSTORM_VERIFY_GRACE_SECS 3.0

static uint64_t test_rmwstorm(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;
    int       aborted = 0;

    do {
        uint64_t seed  = ctx->seed ^ (iter * 0xDECAFBAD12345678ULL);
        uint64_t key   = seed ^ ((uint64_t)ctx->thread_id * 0x1111111111111111ULL);
        /* v0.8.15: the phase rotates with the PASS as well, not with `iter`
         * alone. `iter` restarts at 0 in every pass, so `iter % 4` gave every
         * pass the identical phase sequence -- on a machine that completes
         * fewer than four iterations per call, phases 1..3 (ADD, AND/OR,
         * double XOR) were then never verified in ANY pass. That is not
         * hypothetical: measured on a 6-core with 31.5 GiB (Ryzen 5 8400F,
         * tester logs), RMWStorm gets through about 1.2 iterations per
         * 120 s call, so only the XOR phase ever ran. (That slowdown was
         * split locks from unaligned chunks, fixed in v0.11.4; the rotation
         * stays for slow machines.) This violates
         * criterion K2 (iterations >= cycle length of the iter-driven
         * variants, RMWStorm 4); the machine misses it by a factor of 3.
         *
         * Deliberately a plain rotation by the pass instead of a seed-derived
         * offset: a rotation visits all four phases in four passes, a random
         * offset repeats phases and reaches all four in four passes with a
         * probability of only 3/32. The raw seed is unusable here anyway --
         * it carries the thread id in bit 32, so the threads would run
         * DIFFERENT phases at the same time and the uniform storm that the
         * test is built around would fall apart. */
        int      phase = (int)((iter + (uint64_t)(ctx->pass - 1)) % 4);
        uint64_t bytes_iter = 0;
        size_t   i;
        /* v0.8.15: progress of the current iteration, for the verification
         * of an iteration that the deadline cuts short (see below). */
        size_t   init_done = 0;   /* words written by phase 1               */
        int      rmw_stage = 0;   /* RMW sub-loops entered                  */
        size_t   rmw_done  = 0;   /* progress in the last entered sub-loop  */

        aborted = 0;

        /* Phase 1: initialise with known values */
        uint64_t s = seed;
        for (i = 0; i < n; i++) {
            /* C-11: mid-loop deadline check, masked (0xFFFF) - RMWStorm is
             * named explicitly in the hardening plan as one of the
             * two main examples for the overshoot risk.
             * v0.8.15: `break` instead of the former `goto rmwstorm_done`,
             * so that the work done so far still reaches the verification
             * below. bytes_iter is booked once at the end of the loop body
             * for every exit path -- no path bypasses it any more. */
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                aborted = 1;
                break;
            }
            p[i] = xorshift64(&s);
            bytes_iter += sizeof(uint64_t);
        }
        init_done = i;
        flush_buffer(ctx->buf, init_done * sizeof(uint64_t));

        /* Phase 2: apply RMW operation — vary by iteration */
        if (!aborted) {
            switch (phase) {
            case 0: /* XOR storm */
                rmw_stage = 1;
                for (i = 0; i < n; i++) {
                    if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                        deadline_passed(&ctx->deadline)) { aborted = 1; break; }
                    __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
                    bytes_iter += 2 * sizeof(uint64_t); /* RMW = Read+Write */
                }
                rmw_done = i;
                break;
            case 1: /* ADD storm */
                rmw_stage = 1;
                for (i = 0; i < n; i++) {
                    if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                        deadline_passed(&ctx->deadline)) { aborted = 1; break; }
                    __atomic_fetch_add(p + i, key, __ATOMIC_RELAXED);
                    bytes_iter += 2 * sizeof(uint64_t);
                }
                rmw_done = i;
                break;
            case 2: /* AND storm (clears the key bits), then XOR sets them
                     * again. v0.12.0: XOR instead of OR - after a correct AND
                     * both give the same value, but OR forced the key bits
                     * to 1 and thereby masked any error in them, XOR passes
                     * it on to the verification. */
                rmw_stage = 1;
                for (i = 0; i < n; i++) {
                    if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                        deadline_passed(&ctx->deadline)) { aborted = 1; break; }
                    __atomic_fetch_and(p + i, ~key, __ATOMIC_RELAXED);
                    bytes_iter += 2 * sizeof(uint64_t);
                }
                rmw_done = i;
                if (!aborted) {
                    rmw_stage = 2;
                    for (i = 0; i < n; i++) {
                        if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                            deadline_passed(&ctx->deadline)) { aborted = 1; break; }
                        __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
                        bytes_iter += 2 * sizeof(uint64_t);
                    }
                    rmw_done = i;
                }
                break;
            case 3: /* XOR twice = identity, verifiable */
                rmw_stage = 1;
                for (i = 0; i < n; i++) {
                    if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                        deadline_passed(&ctx->deadline)) { aborted = 1; break; }
                    __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
                    bytes_iter += 2 * sizeof(uint64_t);
                }
                rmw_done = i;
                if (!aborted) {
                    rmw_stage = 2;
                    for (i = 0; i < n; i++) {
                        if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                            deadline_passed(&ctx->deadline)) { aborted = 1; break; }
                        __atomic_fetch_xor(p + i, key, __ATOMIC_RELAXED);
                        bytes_iter += 2 * sizeof(uint64_t);
                    }
                    rmw_done = i;
                }
                break;
            }
            _mm_mfence();
            flush_buffer(ctx->buf, ctx->size);
        }

        /* Phase 3: verify the part that was actually processed.
         *
         * v0.8.15: this used to be reached only by an iteration that ran to
         * completion -- every deadline check above jumped straight past it.
         * An iteration cut short therefore produced load and detected
         * nothing at all. That is the normal case as soon as T_iter comes
         * anywhere near test_secs: on the 8400F of the tester logs
         * RMWStorm manages about 1.2 iterations per 120 s call, so roughly
         * every run ended in an unverified iteration, and the test found one
         * single error in twelve runs.
         *
         * The bound is init_done, not n: words past it still carry the
         * values of the PREVIOUS iteration and are not verifiable.
         * rmwstorm_expected() supplies the right expectation per word for the
         * RMW progress actually reached.
         *
         * The verification gets its own budget past the deadline
         * (RMWSTORM_VERIFY_GRACE_SECS) instead of the plain deadline check --
         * with the plain check an iteration that hits the deadline in phase 2
         * would abort its verification at the very first check and nothing
         * would be gained. */
        s = seed;
        for (i = 0; i < init_done && !g_stop; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_remaining(&ctx->deadline) < -RMWSTORM_VERIFY_GRACE_SECS)
                break;
            uint64_t init = xorshift64(&s);
            uint64_t exp  = rmwstorm_expected(phase, rmw_stage, rmw_done,
                                              i, init, key);
            if (p[i] != exp) {
                log_error(ctx->thread_id, "RMWStorm",
                          (uint64_t)i * 8, exp, p[i],
                          &p[i]);
                err++;
            }
            bytes_iter += sizeof(uint64_t);
        }

        /* Only a complete iteration counts as one -- g_iter_done is the basis
         * for the T_iter measurements. */
        if (!aborted) {
            iter++;
            __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        }
        /* init write(n) + RMW ops(rmw_ops, read+write=2x each) + verify read(n) */
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!aborted && !g_stop && ctx->use_deadline &&
             !deadline_passed(&ctx->deadline));

    ctx->errors += err;
    return err;
}

/* --- SameBankCycle --------------------------------------------------------------
 * The test the suite did not have until v0.8.7: sustained row conflicts
 * INSIDE one bank.
 *
 * Distinction from the existing row tests:
 *   - RowActSweep drives a high activation rate, but deliberately
 *     bank-parallel (ascending scan over many pages): a bank is only
 *     touched again once all the others have had their turn, which is
 *     wrong for tRP/tRAS/tRC.
 *   - FullRowConflict/Hammer assume the bank conflict via a guessed
 *     address distance (see the bankset_discover() comment for why that does
 *     not hold), RowHopping aims at none. FullRowConflict and RowHopping
 *     additionally write full 4 KiB rows -- 64 cache lines run
 *     over the bus per activation, so the conflict rate per unit of time
 *     stays low.
 * Here both are reversed: the address set is MEASURED instead of guessed,
 * and exactly one cache line is touched per row. Consecutive accesses
 * therefore lie in the same bank and different rows -- every single one
 * forces precharge + activate.
 *
 * Measured (review of tests 10-14, 15./16.11.2026, 9800X3D, UMC counters):
 * single-threaded every further set line costs 28 ns against 14 ns for
 * random lines -- the accesses really do queue at the bank. Up to one
 * thread per core 31 ns per line; with 16 threads 86 ns, 123 million ACT/s
 * and 42 % of the time in the search. The drop is not an SMT limit (8
 * threads on 4 cores reach 95 % of 8 threads on 8 cores; 12 threads 139,
 * 16 threads 125 million ACT/s), most likely the same per-channel bound as
 * in ActBurst. The 255 million ACT/s and 62.8 ns of the old ranking
 * (before v0.9.2, 32 lines per set, two thirds of them no real partners)
 * were no tRC cycle.
 *
 * Data pattern: neighboring set entries carry INVERSE patterns of each
 * other. That is the worst case for a tight tRP: after too short a
 * precharge the bitlines are still biased towards the row activated last,
 * and the sense amp has to resolve against that residual voltage in the
 * opposite direction. Solid patterns (0x00/0xFF) additionally maximize the
 * ACT current from VPP, because all cells of the row are restored in the
 * same direction at the same time.
 *
 * The throughput is very low by construction (64 bytes per activation, plus
 * the measurement phase) -- expected and not a bug, as with RowActSweep.
 * ---------------------------------------------------------------------- */

/* Read storm rounds per bank set found.
 *
 * The value balances the measurement against the storm phase. The search
 * costs about 30000 DRAM accesses (v0.9.2, two stages:
 * BANKSET_PROBE_PAGES * BANKSET_COARSE * 2 plus
 * BANKSET_SHORTLIST * BANKSET_FINE * 2; before that ~37000 in one stage), a
 * storm round 32 * 2 (flush + read) = 64. At 192 rounds about 75 % of the
 * test time went into the calibration instead of into the row conflict
 * (measured in the first regression run). At 3072 rounds the storm is at
 * about 84 %, and the repetition rate per row is exactly what makes
 * marginal timings visible in the first place.
 *
 * This is also the reason why SameBankCycle is the one test that needs no fixed
 * window: the repetition rate comes from these rounds on the same bank set,
 * not from returning into the same region (see test_samebankcycle()). */
#define SAMEBANKCYCLE_ROUNDS  3072

static inline uint64_t samebankcycle_pattern(int phase, int inv)
{
    uint64_t p;
    switch (phase & 3) {
    case 0:  p = 0x0000000000000000ULL; break;  /* with inv: solid 0 / solid 1 */
    case 1:  p = 0xAAAAAAAAAAAAAAAAULL; break;
    case 2:  p = 0xCCCCCCCCCCCCCCCCULL; break;
    default: p = 0x0F0F0F0F0F0F0F0FULL; break;
    }
    return inv ? ~p : p;
}

static uint64_t test_samebankcycle(ThreadCtx *ctx)
{
    /* v0.9.1: the WHOLE chunk, deliberately NOT compute_stress_window().
     * The reason for a fixed window elsewhere is the repetition rate on the
     * same cells, and that reason does not apply here -- SameBankCycle gets its
     * repetition rate from SAMEBANKCYCLE_ROUNDS on one bank set and never has to
     * return into the same region. The window only cost row coverage:
     * 16384 pages against ~300000 in the chunk, about a factor of 18 fewer
     * different rows per bank. Bank coverage is unaffected either way, the
     * 768 probe candidates hit all ~128 bank instances reliably. */
    uint8_t  *wbuf     = ctx->buf;
    size_t    win_size = ctx->size;
    uint64_t  err  = 0, iter = 0;
    uint8_t  *set[BANKSET_MAX];

    /* Align to a cache line: "one line" spread over two cache lines would
     * hit two banks instead of one -- the mechanism of the test depends on
     * that. Since v0.11.4 the thread region is 4-KiB aligned already
     * (thread_chunk_bytes()), the adjustment stays as a safety net. */
    {
        size_t adj = (size_t)(-(uintptr_t)wbuf) & (CACHE_LINE - 1);
        if (adj >= win_size) { ctx->errors += err; return err; }
        wbuf     += adj;
        win_size -= adj;
    }

    static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);

    size_t pages = win_size / PAGE_BYTES;
    if (pages < 8) { ctx->errors += err; return err; }
    uint64_t retry = 0;

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x27C1F0B3A5D6E849ULL)
                                  ^ ((uint64_t)ctx->thread_id << 36)
                                  ^ (retry * 0xD1B54A32D192ED03ULL);
        uint64_t bytes_iter = 0;
        int      phase = (int)(iter & 3);

        /* Pick a new base line per iteration: a new page -> a different
         * bank, a new page offset -> a different bank group. The coverage of
         * this test comes from the number of bank sets visited, not from
         * bytes. */
        size_t   base_page = (size_t)(mix64(seed) % (uint64_t)pages);
        size_t   page_off  = (size_t)(mix64(seed ^ 0x5A5AULL)
                                      % (uint64_t)(PAGE_BYTES / CACHE_LINE))
                             * CACHE_LINE;
        uint8_t *base = wbuf + base_page * PAGE_BYTES + page_off;

        int nset = bankset_discover(wbuf, win_size, base, set, BANKSET_MAX,
                                    seed, ctx, &bytes_iter);
        if (nset < 2) {
            /* Measurement unusable (too few candidates, or the deadline hit
             * in the middle of the search). Book the probe traffic and search
             * again with another seed; the deadline ends it in the loop
             * condition. v0.11.0: leaving here idled the thread for the rest
             * of test_secs (same bug as in ActBurst). */
            __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
            retry++;
            continue;
        }

        /* --- Setup: neighboring set entries inverse to each other ------- */
        for (int k = 0; k < nset; k++) {
            uint64_t *line = (uint64_t *)set[k];
            uint64_t  val  = samebankcycle_pattern(phase, k & 1);
            for (size_t w = 0; w < CL_WORDS; w++) line[w] = val;
            bytes_iter += CACHE_LINE;
        }
        for (int k = 0; k < nset; k++) _mm_clflush(set[k]);
        _mm_mfence();

        /* --- Read storm: every access a row conflict -------------------- */
        for (int round = 0; round < SAMEBANKCYCLE_ROUNDS && !g_stop; round++) {
            if (ctx->use_deadline && deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto samebankcycle_done;
            }
            /* Evict all lines first, then read -- this way the next
             * activation is not queued behind a clflush (same rationale as
             * in RowActSweep). */
            for (int k = 0; k < nset; k++) _mm_clflush(set[k]);
            _mm_mfence();

            for (int k = 0; k < nset; k++) {
                volatile uint64_t *line = (volatile uint64_t *)set[k];
                uint64_t exp = samebankcycle_pattern(phase, k & 1);
                for (size_t w = 0; w < CL_WORDS; w++) {
                    uint64_t got = line[w];
                    if (got != exp) {
                        log_error(ctx->thread_id, "SameBankCycle",
                                  (uint64_t)(set[k] - ctx->buf) + w * 8,
                                  exp, got,
                                  &line[w]);
                        err++;
                    }
                }
                bytes_iter += CACHE_LINE;
            }
        }

        /* --- Write storm: the same conflict sequence on the write path ---
         * Hits tRCD_WR and tWR, and at the same time turns every line to its
         * inverse, so that every address has seen both polarities. */
        for (int k = 0; k < nset; k++) {
            uint64_t *line = (uint64_t *)set[k];
            uint64_t  val  = samebankcycle_pattern(phase, !(k & 1));
            for (size_t w = 0; w < CL_WORDS; w++) line[w] = val;
            _mm_clflush(set[k]);
            bytes_iter += CACHE_LINE;
        }
        _mm_mfence();

        /* --- Verification after the write storm ------------------------- */
        for (int k = 0; k < nset; k++) {
            volatile uint64_t *line = (volatile uint64_t *)set[k];
            uint64_t exp = samebankcycle_pattern(phase, !(k & 1));
            for (size_t w = 0; w < CL_WORDS; w++) {
                uint64_t got = line[w];
                if (got != exp) {
                    log_error(ctx->thread_id, "SameBankCycle",
                              (uint64_t)(set[k] - ctx->buf) + w * 8,
                              exp, got,
                              &line[w]);
                    err++;
                }
            }
            bytes_iter += CACHE_LINE;
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
samebankcycle_done:;

    ctx->errors += err;
    return err;
}

/* --- FullRowConflict ----------------------------------------------------------
 * Pairs of 4 KiB pages at 8, 16, 32 or 64 pages distance (one distance per
 * iteration): write page A, write page B with the inverse pattern, then
 * flush the written pages and verify all pairs column-wise.
 * Built to hit the same DRAM bank in a different row (tRC/tRAS/tRP), with
 * the bank bits guessed as "typically bits 13-15". Measured against the
 * AM5 mapping (review of tests 15-19, 15.11.2026, 9800X3D, 2x16 GiB 1Rx8):
 * a 4 KiB page spreads over 8 banks; distance 8 (address bit 15) always
 * lands in another bank, 16/32/64 (bits 16-18, column bits) in 53-86 % of
 * the pairs in the same bank AND the same row, otherwise another bank.
 * "Same bank, other row" occurs in 0.0 % of the pairs; the counters show
 * 0.07-0.11 activates per pair round against 2.05 for a real partner.
 *
 * v0.12.0 (review points 52/53): until then only pages whose number is a
 * multiple of 8 were touched (87.5 % of the window never), and 73 % of the
 * time went into flushing the whole window before the verification. Now
 * the row offset moves by one every 16 iterations (one full round of the
 * 4 distances x 4 patterns), so every row of the window gets its turn, and
 * only the rows written in this iteration are flushed: 4.1 times the
 * iterations, bus 12 -> 46 %, 37 -> 205 million ACT/s (prototype, 16
 * threads). Whether a real same-bank partner makes the test fail at
 * tRP/tRAS is open (point 58).
 *
 * Important for context: this bank conflict is GUESSED, not measured -- why
 * the guessed distance only hits statistically without huge pages and under
 * Zen address hashing is explained in detail in the comment at
 * bankset_discover(). The measured path lives in SameBankCycle. FullRowConflict remains
 * next to it because it is the only one of the two that moves full rows and
 * therefore covers a completely different byte volume.
 *
 * Two corrections in this version:
 *   - Pattern: rowA and rowB previously differed in exactly ONE bit.
 *     rowB[i] was rowA[i] with 4096 added to the index, so only bit 12
 *     flipped -- 98.4 % identical and thus the most favorable conceivable
 *     case for the sense amp. Exactly the opposite is right: rowB now
 *     carries the bitwise inverse of rowA. After too short a tRP the
 *     bitlines are still biased towards the row activated last, and the
 *     sense amp has to resolve against that residual voltage.
 *   - Verification order: see the comment at phase 2.
 * ---------------------------------------------------------------------- */
/* Pattern for rowA; rowB always carries the inverse of it. Phase 3 keeps
 * the earlier address pattern so that pure addressing errors stay covered --
 * phases 0-2 are the timing worst cases (solid pair 0/1, then two stripe
 * patterns with a different bitline period). */
static inline uint64_t fullrowconflict_word(uint64_t key, size_t r, size_t i,
                                      int phase)
{
    switch (phase & 3) {
    case 0:  return 0x0000000000000000ULL;
    case 1:  return 0xAAAAAAAAAAAAAAAAULL;
    case 2:  return 0xCCCCCCCCCCCCCCCCULL;
    default: return (uint64_t)(r * (DRAM_ROW / sizeof(uint64_t)) + i) ^ key;
    }
}

static uint64_t test_fullrowconflict(ThreadCtx *ctx)
{
    /* v5.0: fixed window instead of a sweep through ctx->size, see the
     * STRESS_WINDOW_BYTES comment. */
    size_t win_off, win_size;
    CoverWalk cw;
    stress_window_begin(ctx, &cw, STRESS_WINDOW_BYTES, &win_off, &win_size);
    uint8_t  *wbuf = ctx->buf + win_off;
    uint64_t *p    = (uint64_t *)wbuf;
    uint64_t  err  = 0, iter = 0;

    /* Stride between two rows in the same bank: typically 8 rows apart
     * (depending on the bank interleave). We test several stride sizes. */
    static const size_t bank_strides[] = { 8, 16, 32, 64 }; /* in DRAM_ROW units */
    const int n_strides = 4;

    size_t rows = win_size / DRAM_ROW;
    if (rows < 64) { ctx->errors += err; return err; }

    do {
        if (iter > 0 && cover_advance(ctx, &cw, iter, &win_off)) {
            wbuf = ctx->buf + win_off;
            p    = (uint64_t *)wbuf;
        }
        size_t   stride_rows = bank_strides[iter % n_strides];
        uint64_t seed = ctx->seed ^ (iter * 0xBA0000CAFE000000ULL);
        uint64_t key  = seed ^ 0xC0DEBABE00000000ULL;
        uint64_t bytes_iter = 0;
        /* Not iter % 4: that would be tied to the stride (stride 8 always
         * with pattern 0) and would give only 4 instead of 16
         * combinations. */
        int      phase = (int)((iter / (uint64_t)n_strides) & 3);
        /* Row offset: pairs start at row_off, row_off + 2 * stride, ...
         * and cover the rows == row_off (mod stride). Moving it once per
         * 16 iterations keeps every distance/pattern combination on each
         * offset; with ~300 iterations/s every offset of the largest
         * distance comes up within a few seconds. */
        size_t   row_off = (size_t)((iter / 16) % stride_rows);

        /* Phase 1: write alternating rows in same bank */
        for (size_t r = row_off; r + stride_rows < rows && !g_stop; r += stride_rows * 2) {
            /* C-11: mid-loop deadline check (pattern as in test_rowhammer) -
             * already 2 full DRAM rows of work per step, unmasked as in the
             * model. FullRowConflict is named explicitly in the plan: considerably
             * slower than before due to the A-16/A-18 flush fixes
             * (v0.6.0). */
            if (ctx->use_deadline && deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto fullrowconflict_done;
            }
            uint64_t *rowA = p + r            * (DRAM_ROW / sizeof(uint64_t));
            uint64_t *rowB = p + (r + stride_rows) * (DRAM_ROW / sizeof(uint64_t));
            size_t    wpr  = DRAM_ROW / sizeof(uint64_t);

            /* Write rowA */
            for (size_t i = 0; i < wpr; i++)
                rowA[i] = fullrowconflict_word(key, r, i, phase);
            /* flush_buffer instead of _mm_clflush: the latter only empties the
             * one cache line at the pointer, not the complete 4 KiB row. Of
             * 64 written cache lines, all but one therefore stayed dirty in
             * the cache and the intended bank conflict never arose. */
            flush_buffer((const uint8_t *)rowA, DRAM_ROW);
            _mm_mfence();

            /* Immediately activate rowB (forces precharge+activate of same bank).
             * Inverse pattern to rowA -- see the header comment. */
            for (size_t i = 0; i < wpr; i++)
                rowB[i] = ~fullrowconflict_word(key, r, i, phase);
            flush_buffer((const uint8_t *)rowB, DRAM_ROW);
            _mm_mfence();

            /* Re-activate rowA — this is the bank conflict */
            volatile uint64_t *va = (volatile uint64_t *)rowA;
            (void)*va;
            _mm_mfence();

            bytes_iter += 2ULL * wpr * sizeof(uint64_t) + sizeof(uint64_t);
        }
        /* Flush only the rows of this iteration (the re-read line of rowA
         * and whatever the prefetcher pulled next to it). Flushing the
         * whole window cost 73 % of the time for rows nobody touched. */
        for (size_t r = row_off; r + stride_rows < rows; r += stride_rows * 2) {
            flush_buffer(wbuf + r * DRAM_ROW, DRAM_ROW);
            flush_buffer(wbuf + (r + stride_rows) * DRAM_ROW, DRAM_ROW);
        }

        /* Phase 2: verify -- COLUMN-WISE, not row-wise.
         *
         * Previously the verification ran row by row sequentially through
         * the full 4 KiB. Of 64 cache lines read, exactly ONE followed an
         * activate; the other 63 were row hits and were additionally
         * prefetched by the L2 streamer, so they arrived with plenty of
         * slack. A transient tRCD read error (data taken before the sense
         * amps had settled) therefore had only 1/64 of the opportunities to
         * make it into a comparison at all.
         *
         * In column order the outer loop runs over the cache line position
         * within the row, the inner one over the rows. Measured that is
         * 0.15-0.58 activates per line read, not "every access a row miss",
         * but seven to ten times the 0.02-0.06 of the row-wise order (review
         * of tests 15-19). The volume read and the bytes checked are
         * identical, only the order changes. The distance between two
         * consecutive accesses is at least stride_rows * DRAM_ROW
         * (>= 32 KiB), so outside any prefetch range. */
        {
            static const size_t LINES_PER_ROW = DRAM_ROW / CACHE_LINE;
            static const size_t CL_WORDS      = CACHE_LINE / sizeof(uint64_t);
            const  size_t       wpr           = DRAM_ROW / sizeof(uint64_t);
            size_t chk = 0;

            for (size_t ln = 0; ln < LINES_PER_ROW && !g_stop; ln++) {
                for (size_t r = row_off; r + stride_rows < rows && !g_stop;
                     r += stride_rows * 2) {
                    /* Masked instead of per step: a step here covers only 2 cache
                     * lines instead of 2 full rows, and unmasked
                     * clock_gettime() would dominate the phase. */
                    if ((chk++ & 0x3F) == 0 && ctx->use_deadline &&
                        deadline_passed(&ctx->deadline)) {
                        __atomic_fetch_add(&g_bytes_done, bytes_iter,
                                           __ATOMIC_RELAXED);
                        goto fullrowconflict_done;
                    }
                    uint64_t *rowA = p + r * wpr + ln * CL_WORDS;
                    uint64_t *rowB = p + (r + stride_rows) * wpr + ln * CL_WORDS;

                    for (size_t w = 0; w < CL_WORDS; w++) {
                        size_t   i    = ln * CL_WORDS + w;
                        uint64_t expA = fullrowconflict_word(key, r, i, phase);
                        if (rowA[w] != expA) {
                            log_error(ctx->thread_id, "FullRowConflict",
                                      (uint64_t)((uint8_t*)(rowA + w) - ctx->buf),
                                      expA, rowA[w],
                                      &rowA[w]);
                            err++;
                        }
                        uint64_t expB = ~expA;
                        if (rowB[w] != expB) {
                            log_error(ctx->thread_id, "FullRowConflict",
                                      (uint64_t)((uint8_t*)(rowB + w) - ctx->buf),
                                      expB, rowB[w],
                                      &rowB[w]);
                            err++;
                        }
                    }
                    bytes_iter += 2ULL * CACHE_LINE;
                }
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
fullrowconflict_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}

/* --- RowActSweep (FourActWindow until v0.12.0) -----------------------------
 * Activation rate instead of data traffic: one line per row, flushed and
 * read back, sweeping the window with rotating strides.
 *
 * Distinction from the existing row tests: RowHopping and FullRowConflict each write
 * FULL 4 KiB rows. Both are therefore dominated by data traffic - 4096 bytes
 * run over the bus per row activation, the ACT rate itself stays low. Here
 * it is exactly the other way round: exactly ONE cache line is touched per
 * row (64 bytes), then it moves straight on to the next row of a different
 * bank. The ratio of ACT per transferred byte is thus a factor of 64 higher
 * than in RowHopping.
 *
 * What this hits:
 *   - Row activate/precharge at a high rate: every read of the storm opens
 *     a row. In the timing sweep it fails at tRAS -13, tRRD_L -2 and
 *     tRCD -3 after about 1 s.
 *   - Power delivery: every activate draws a pulse from VPP/VDD.
 *
 * Measured (review of tests 10-14, 15.11.2026, 16 threads, UMC counters):
 * 567 million ACT/s, 1.24 CAS per ACT, bus 47 %; time split setup 10 %,
 * clflush 22 %, read storm 68 %. That is 38 % of the bound from tRRD_S and
 * tFAW -- the four-activate window is never reached (tFAW down to 8 left
 * the test clean in the sweep), and it is not the highest rate of the
 * suite either (RandomRowMix 1096, AddrBitReverse 855, RdRdStress 817
 * million/s). Hence the name since v0.12.0.
 *
 * The order of the rows runs over rotating strides (1-16 rows) to hit
 * different bank/bank group combinations. As already with
 * Hammer/FullRowConflict/RowHopping: the mapping virtual address -> bank/row is not
 * known and contiguous only within a 2 MiB huge page (Linux requests them
 * via MADV_HUGEPAGE, on Windows they do not exist without a privilege). All
 * strides used therefore deliberately stay below 2 MiB; the hit accuracy is
 * statistical, not exact, as with the other row tests.
 *
 * The ACT storm is repeated ROWACTSWEEP_ROUNDS times per iteration so that
 * the one-off write setup does not dominate the runtime. Within a round all
 * target lines are flushed first and read afterwards (not alternating
 * flush/read): this way the next row activation is not queued behind a
 * clflush, and several ACTs are in flight at the same time.
 *
 * The throughput is low by construction (64 bytes per row activation) -
 * expected and not a bug, as with ActBurst.
 * ---------------------------------------------------------------------- */

#define ROWACTSWEEP_ROUNDS 4   /* ACT storm repetitions per write setup */

static const size_t rowactsweep_strides[] = { 1, 2, 4, 8, 16 };  /* in DRAM_ROW */
#define ROWACTSWEEP_N_STRIDES ((int)(sizeof(rowactsweep_strides)/sizeof(rowactsweep_strides[0])))

static inline uint64_t rowactsweep_word(uint64_t key, size_t row, size_t word)
{
    uint64_t x = key ^ ((uint64_t)row * 0x9E3779B97F4A7C15ULL)
                     ^ ((uint64_t)word * 0xC2B2AE3D27D4EB4FULL);
    x ^= x >> 31; x *= 0x9E3779B97F4A7C15ULL;
    x ^= x >> 29;
    return x;
}

static uint64_t test_rowactsweep(ThreadCtx *ctx)
{
    size_t win_off, win_size;
    CoverWalk cw;
    stress_window_begin(ctx, &cw, STRESS_WINDOW_BYTES, &win_off, &win_size);
    uint8_t  *wbuf = ctx->buf + win_off;
    size_t    rows = win_size / DRAM_ROW;
    uint64_t  err  = 0, iter = 0;

    static const size_t CL_WORDS   = CACHE_LINE / sizeof(uint64_t);
    static const size_t COLS_PER_ROW = DRAM_ROW / CACHE_LINE;

    if (rows < 64) { ctx->errors += err; return err; }

    do {
        if (iter > 0 && cover_advance(ctx, &cw, iter, &win_off))
            wbuf = ctx->buf + win_off;
        size_t   stride = rowactsweep_strides[iter % ROWACTSWEEP_N_STRIDES];
        /* The column position within the row rotates along, so that not
         * always the same cache line of every row is tested. */
        size_t   col    = (size_t)(iter % COLS_PER_ROW) * CACHE_LINE;
        uint64_t key    = ctx->seed ^ (iter * 0xFA000FA000FA0000ULL)
                                    ^ ((uint64_t)ctx->thread_id << 44);
        uint64_t bytes_iter = 0;
        size_t   r;

        /* --- Setup: write one cache line per row ------------------------ */
        for (r = 0; r < rows; r += stride) {
            if ((r & 0xFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto rowactsweep_done;
            }
            uint64_t *line = (uint64_t *)(wbuf + r * DRAM_ROW + col);
            for (size_t w = 0; w < CL_WORDS; w++)
                line[w] = rowactsweep_word(key, r, w);
            bytes_iter += CACHE_LINE;
        }

        /* --- ACT storm -------------------------------------------------- */
        for (int round = 0; round < ROWACTSWEEP_ROUNDS && !g_stop; round++) {
            /* Evict all target lines first: after that every read access
             * below is guaranteed to be a real DRAM access with a row
             * activate. */
            for (r = 0; r < rows; r += stride) {
                if ((r & 0xFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto rowactsweep_done;
                }
                _mm_clflush(wbuf + r * DRAM_ROW + col);
            }
            _mm_mfence();

            /* The actual storm: one row after another, exactly one activate
             * each. The eight words of the line are in L1 after the first
             * access - they cost no further activate and still allow the
             * complete verification of the line. */
            for (r = 0; r < rows; r += stride) {
                if ((r & 0xFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto rowactsweep_done;
                }
                volatile uint64_t *line =
                    (volatile uint64_t *)(wbuf + r * DRAM_ROW + col);
                for (size_t w = 0; w < CL_WORDS; w++) {
                    uint64_t exp = rowactsweep_word(key, r, w);
                    uint64_t got = line[w];
                    if (got != exp) {
                        log_error(ctx->thread_id, "RowActSweep",
                                  (uint64_t)(win_off + r * DRAM_ROW + col + w * 8),
                                  exp, got,
                                  &line[w]);
                        err++;
                    }
                }
                bytes_iter += CACHE_LINE;
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
rowactsweep_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}

/* --- TLBWalk -------------------------------------------------------------
 * Sequential write pass over the whole buffer, then one word per 4K page
 * read back in scattered (Feistel) order.
 * Despite the name this is NOT a page-walk test: on Linux the buffer sits
 * on 2 MiB huge pages and a thread's chunk fits the L2 TLB, so no page walk
 * happens at all. On Windows (4K pages) the walks do run, but the page
 * tables of a GiB-sized chunk stay in the cache and add no DRAM reads
 * (Review Tests 5-9, point 13). What reaches the DRAM is a full sequential
 * write (normal stores, read + write per line) and a sparse random read.
 * Only 1/512 of the written words is checked per iteration (word_off
 * rotates, so the whole page is covered over many iterations).
 * ---------------------------------------------------------------------- */
static uint64_t test_tlbwalk(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    static const size_t PAGE = 4096;
    size_t page_words  = PAGE / sizeof(uint64_t);
    size_t n_pages     = ctx->size / PAGE;

    if (n_pages < 2) { ctx->errors += err; return err; }

    /* v0.7.0 (C-15): n_pages does not change within the function, so the
     * bit width for the Feistel bijection is computed once up front. */
    int half_bits = feistel_half_bits_for(n_pages);

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x71B5E3C9A2D40F86ULL)
                                  ^ ((uint64_t)ctx->thread_id << 36);
        uint64_t key  = seed ^ 0xABCDEF0000000000ULL;
        uint64_t bytes_iter = 0;

        /* Phase 1: write every page sequentially — content = (index ^ key).
         * Simple sequential write so the data is deterministic and verifiable. */
        for (size_t pg = 0; pg < n_pages && !g_stop; pg++) {
            /* C-11: mid-loop deadline check (pattern as in test_rowhammer) -
             * already a full 4 KiB row of work per page, unmasked as in the
             * model. */
            if (ctx->use_deadline && deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto tlbwalk_done;
            }
            uint64_t *page_ptr = p + pg * page_words;
            for (size_t w = 0; w < page_words; w++)
                page_ptr[w] = (uint64_t)(pg * page_words + w) ^ key;
            bytes_iter += page_words * sizeof(uint64_t);
        }
        flush_buffer(ctx->buf, ctx->size);

        /* Phase 2 (C-15): previously an LCG draw WITH replacement (about 37%
         * of the pages stayed unvisited per pass) plus a complete read of
         * all 512 words per visited page - the TLB miss thereby amortized
         * over 512 accesses (measured 1.21 ns/access, hardly TLB bound).
         * Now: a Feistel bijection over n_pages (as in DependentChain/PointerChase) -
         * every page is guaranteed to be visited exactly once, the order
         * stays scattered. Only ONE word is read per visited page instead of
         * all 512 (measured 79.51 ns/access in v0.7.0; that is DRAM latency
         * of serialized reads behind the Feistel arithmetic, not a TLB
         * effect - on huge pages there is no TLB miss, see the function
         * comment). The word position within the page rotates per iteration
         * (word_off), so that the complete page is still covered across
         * several iterations. */
        uint64_t permkey  = seed ^ 0x7157B0FE7157B0FEULL;
        size_t   word_off = (size_t)((seed >> 16) % page_words);
        for (size_t i = 0; i < n_pages && !g_stop; i++) {
            /* C-11: masked here (0xFFFF) - unlike phase 1, only ONE word is
             * processed per page, and unmasked the clock_gettime() overhead
             * would be dominant with millions of pages. */
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto tlbwalk_done;
            }
            size_t tgt = (size_t)feistel_permute(i, permkey, half_bits, n_pages);
            uint64_t *page_ptr = p + tgt * page_words;
            uint64_t exp = (uint64_t)(tgt * page_words + word_off) ^ key;
            uint64_t got = *(volatile uint64_t *)(page_ptr + word_off);
            if (got != exp) {
                log_error(ctx->thread_id, "TLBWalk",
                          (uint64_t)(tgt * page_words + word_off) * 8, exp, got,
                          (const volatile uint64_t *)(page_ptr + word_off));
                err++;
            }
            bytes_iter += sizeof(uint64_t);
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* Write pass (full pages) + read pass (only 1 word/page instead of
         * page_words/page) - g_bytes_done therefore reflects the data volume
         * actually transferred, no longer the full page size. */
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
tlbwalk_done:;

    ctx->errors += err;
    (void)n;
    return err;
}

/* --- WriteFlood ------------------------------------------------------------
 * NT store flood: every thread floods its own disjoint chunk with
 * non-temporal stores (see main(): ctxs[t].buf = buf + t*chunk, as in
 * RMWStorm). Maximizes the write queue pressure on the IMC: many
 * simultaneous dirty lines from different threads (on disjoint regions, but
 * in parallel) force write combining and flush decisions in the IMC
 * scheduler. Uncovers errors that only arise under maximum simultaneous
 * write pressure - stresses tWR (write recovery, which has to elapse before
 * the next precharge of the same row). NOT a tWTR test (D-08): the write and
 * read phases are completely separate per iteration (first a complete NT
 * store pass over the whole chunk, only then the read verify pass) - tWTR
 * needs a tight, immediate write-to-read turnaround on the same row, which
 * this test does not produce this way (see BusTurnaround/RdRdStress/RandomRowMix for real
 * bus timing tests).
 * ---------------------------------------------------------------------- */
static uint64_t test_writeflood(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    /* Interleave granularity: 1 cache line = 8 uint64 words */
    static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xD3ADBEEF0C0FFEEULL ^ 0xD3ADBEEF00FFEEULL);
        uint64_t key  = seed ^ ((uint64_t)ctx->thread_id * 0x1111111111111111ULL);
        uint64_t bytes_iter = 0;
        size_t i;

        /* Phase 1: NT-store every cache line with unique pattern
         * Non-temporal so all lines hit the write buffer simultaneously */
        uint64_t s = seed;
        for (i = 0; i < n; i++) {
            /* C-11: mid-loop deadline check, masked (0xFFFF). */
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto writeflood_done;
            }
            uint64_t val = xorshift64(&s) ^ key ^ (uint64_t)(i / CL_WORDS);
            _mm_stream_si64((long long*)(p + i), (long long)val);
            bytes_iter += sizeof(uint64_t);
        }
        _mm_sfence();

        /* Phase 2: immediately read back — IMC must drain write buffer */
        _mm_mfence();
        s = seed;
        for (i = 0; i < n && !g_stop; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto writeflood_done;
            }
            uint64_t exp = xorshift64(&s) ^ key ^ (uint64_t)(i / CL_WORDS);
            uint64_t got = *(volatile uint64_t *)(p + i);
            if (got != exp) {
                log_error(ctx->thread_id, "WriteFlood",
                          (uint64_t)i * 8, exp, got,
                          (const volatile uint64_t *)(p + i));
                err++;
            }
            bytes_iter += sizeof(uint64_t);
        }

        /* Phase 3: inverted NT-store pass */
        if (!g_stop) {
            s = seed;
            for (i = 0; i < n; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto writeflood_done;
                }
                uint64_t val = ~(xorshift64(&s) ^ key ^ (uint64_t)(i / CL_WORDS));
                _mm_stream_si64((long long*)(p + i), (long long)val);
                bytes_iter += sizeof(uint64_t);
            }
            _mm_sfence();
            _mm_mfence();

            s = seed;
            for (i = 0; i < n && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto writeflood_done;
                }
                uint64_t exp = ~(xorshift64(&s) ^ key ^ (uint64_t)(i / CL_WORDS));
                uint64_t got = *(volatile uint64_t *)(p + i);
                if (got != exp) {
                    log_error(ctx->thread_id, "WriteFlood",
                              (uint64_t)i * 8, exp, got,
                              (const volatile uint64_t *)(p + i));
                    err++;
                }
                bytes_iter += sizeof(uint64_t);
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
writeflood_done:;

    ctx->errors += err;
    return err;
}


/* =========================================================================
 * v0.8.0 -- signal integrity (SSOToggle) and load transients (PMICLoadStep)
 *
 * Common pattern basis of the two tests. Every test before v0.8.0 writes
 * xorshift random data or index-derived patterns - on the bit level that is
 * the AVERAGE CASE (on average half the DQ lines flip per beat), never the
 * electrical worst case. That is exactly why TM5/anta777 configs work with
 * fixed patterns instead of an RNG: everything concerning VDDQ, VDDIO, drive
 * strength and termination is only hit by chance with random data.
 *
 * The DDR5 geometry the patterns are designed for: a sub-channel is 32 bits
 * wide, a 64-byte cache line goes over the bus as BL16, so 16 beats of 4
 * bytes each. A uint64_t therefore covers exactly two consecutive beats - on
 * little endian the low 32 bits are the temporally earlier beat. A pattern
 * that alternates between the lower and upper half per uint64_t thus makes
 * every DQ line flip on EVERY beat on the real bus.
 *
 * DELIBERATE LIMITATION: within a phase the value written is identical for
 * all words (except in phase 2). A pure ADDRESS error (an access lands in
 * the wrong row/bank, the data itself intact) is therefore NOT caught here -
 * AddrBitReverse, SubChannelPair and DependentChain are there for that, and their expected
 * value depends on the index. SSOToggle targets the electrical side
 * exclusively; making its pattern index dependent would destroy exactly the
 * property that matters (simultaneous switching of ALL lines).
 * ========================================================================= */

#define SSO_PHASES 4

/* DDR5 HAS NO DATA BUS INVERSION (JESD79-5B: no DBI, no DMI pin; DM_n is a
 * plain data mask). v0.8.16 built every pattern here around a write-DBI rule
 * ("at most 4 zeros per byte lane, complement included") that DDR4 had and
 * DDR5 does not. The patterns from that time stay, the rule is gone.
 *
 * What the patterns load electrically: a DQ line driven low draws current
 * through its termination to VDDQ, a high line draws none. With exactly
 * four lows per lane in every beat (phases 0, 2, 3) that current stays
 * constant while every line toggles - they stress crosstalk between
 * opposing neighbours and ISI, not the supply. Phase 1 is the opposite:
 * whole lanes swing 0x00 <-> 0xFF, eight lows to none, the largest current
 * step a lane can make. Its beat sequence is the one JEDEC uses for the
 * IDD4R/W measurement.
 *
 * `word` is the index of the uint64_t, one word = two beats of a 32-bit
 * sub-channel; eight words are one BL16 burst. Only phase 1 varies inside
 * the burst, the others repeat the same two beats.
 */
/* v0.12.0: rotation of the SSOVictim victim line, see sso_word() phase 2.
 * `visit` counts the SSOVictim visits of this test call (iter / SSO_PHASES),
 * `pass` is ctx->pass. The visit counter is spread over the victim index by
 * a 5-bit rotate-left by 2: visits 0..7 of a pass walk index bits 2..4 first
 * (bit 2 = address bit 8 = channel on AM5, the bit that used to pin half of
 * the 32 lines per channel out of the victim role), the pass then moves bits
 * 0..1. Four passes of eight visits each XOR every line with all 32 values. */
static inline uint32_t sso_victim_rot(uint64_t visit, int pass)
{
    uint32_t k = (uint32_t)visit + (uint32_t)(pass > 0 ? pass - 1 : 0) * 8u;
    return ((k << 2) | (k >> 3)) & 31u;
}

static inline uint64_t sso_word(int phase, size_t word, uint32_t rot)
{
    uint32_t a, b;   /* beat n (temporally earlier) and beat n+1 */

    switch (phase) {
    case 0:
        /* Solid: every lane goes 0x0F <-> 0xF0, so all 32 DQ flip on every
         * beat at the full toggle rate, with the two nibbles of a lane
         * switching against each other. */
        a = 0x0F0F0F0Fu; b = 0xF0F0F0F0u;
        break;
    case 1: {
        /* Full swing: all 32 DQ in the same direction, 0x00 <-> 0xFF per
         * lane, over the 16 beats of a line in JEDEC's IDD4 sequence
         *   00 FF FF 00 00 FF 00 FF FF 00 00 FF 00 FF 00 FF
         * - single and double runs, so the low-frequency content and the
         * isolated pulse are part of it. Both beats of a word always differ,
         * the runs of two sit on the word boundaries; bit w of
         * FULL_SWING_HIGH says which words start high (beats 2 and 8).
         * Up to v0.10.7 this phase was phase 0 with the beats swapped,
         * which phase 0's inv pass already wrote. */
        static const unsigned FULL_SWING_HIGH = 0x12;
        a = ((FULL_SWING_HIGH >> (word & 7)) & 1u) ? 0xFFFFFFFFu : 0u;
        b = ~a;
        break;
    }
    case 2: {
        /* Crosstalk victim: ONE DQ line is held constant while 6 of the 7
         * neighbours in its own byte lane switch at full swing, so crosstalk
         * is the only thing that can flip the victim bit. The victim rotates
         * over the line index so all 32 positions get their turn - this is
         * also the only phase with an address-dependent expected value.
         *
         * v0.12.0: the line index alone is address bits 6..10, and every
         * line kept the same victim forever. On AM5 address bit 8 (index
         * bit 2) selects the channel, so on each channel half of the 32
         * lines were never a victim (the same holds for Zen 4; Intel hashes
         * the channel and is unmeasured). XOR with `rot` from
         * sso_victim_rot() makes the assignment independent of the
         * controller's address mapping.
         *
         * Six neighbours, not seven: that came from the v0.8.16 four-ones
         * rule (see above) and is kept so the pattern stays the one that
         * was measured. The inv pass pins the victim to the opposite level. */
        uint32_t victim = (uint32_t)(((word / (CACHE_LINE / sizeof(uint64_t))) ^ rot) & 31);
        uint32_t bit    = 1u << victim;
        uint32_t lane   = victim & ~7u;          /* bit 0 of the victim lane */

        a = 0x0F0F0F0Fu; b = 0xF0F0F0F0u;
        if (victim & 4u) {
            /* Victim sits in the lane's upper nibble: b already carries it,
             * so add it to a and drop a's lowest bit in that lane. */
            a = (a | bit) & ~(1u << lane);
        } else {
            /* Lower nibble: a already carries it, add it to b and drop b's
             * top bit in that lane. */
            b = (b | bit) & ~(0x80u << lane);
        }
        break;
    }
    default:
        /* Checkerboard: every DQ line runs against both of its neighbours
         * and all 32 flip between the beats - the strongest odd-mode
         * crosstalk on the bus. In the array it is at the same time the
         * classic checkerboard pattern (cell-to-cell coupling). */
        a = 0x55555555u; b = 0xAAAAAAAAu;
        break;
    }

    return ((uint64_t)b << 32) | (uint64_t)a;
}

static const char *sso_phase_name(int phase)
{
    switch (phase) {
    case 0:  return "SSOSolid";
    case 1:  return "SSOFullSwing";
    case 2:  return "SSOVictim";
    default: return "SSOCheck";
    }
}

/* --- SSOToggle --------------------------------------------------------------
 * Worst-case switching patterns on the DQ bus: an NT store flood with the
 * four sso_word() patterns, followed by read-back verification. The setup is
 * deliberately identical to WriteFlood (same access path, same window size)
 * - the only difference is the bit pattern, so that an error here can be
 * attributed unambiguously to signal integrity and not to the access type.
 *
 * NT stores instead of normal stores, because only that guarantees the
 * pattern actually reaches the bus in this form: a normal store runs through
 * RFO + write-back and mixes read transfers in between.
 *
 * Every iteration writes the pattern and afterwards its complement (the inv
 * loop), so that every cell sees both states.
 * ---------------------------------------------------------------------- */
static uint64_t test_ssotoggle(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);
    if (n < CL_WORDS) { ctx->errors += err; return err; }

    do {
        int      phase      = (int)(iter % SSO_PHASES);
        uint32_t rot        = sso_victim_rot(iter / SSO_PHASES, ctx->pass);
        uint64_t bytes_iter = 0;
        size_t   i;

        for (int inv = 0; inv < 2 && !g_stop; inv++) {
            /* Phase 1: NT store flood with the worst-case pattern */
            for (i = 0; i < n; i++) {
                /* C-11 pattern: masked mid-loop deadline check. */
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto ssotoggle_done;
                }
                uint64_t val = sso_word(phase, i, rot);
                if (inv) val = ~val;
                _mm_stream_si64((long long *)(p + i), (long long)val);
                bytes_iter += sizeof(uint64_t);
            }
            _mm_sfence();
            _mm_mfence();

            /* Phase 2: read back. The NT stores bypassed the cache, so the
             * lines come back from DRAM - no flush needed. */
            for (i = 0; i < n && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto ssotoggle_done;
                }
                uint64_t exp = sso_word(phase, i, rot);
                if (inv) exp = ~exp;
                uint64_t got = *(volatile uint64_t *)(p + i);
                if (got != exp) {
                    /* Phase name instead of "SSOToggle": the four patterns indicate
                     * different causes (toggle rate vs. current step vs.
                     * crosstalk) and therefore have their own
                     * DIAGNOSIS[] entries - same approach as with
                     * SubChPairHi/Lo and NTBurstFlushInv. */
                    log_error(ctx->thread_id, sso_phase_name(phase),
                              (uint64_t)i * 8, exp, got,
                              (const volatile uint64_t *)(p + i));
                    err++;
                }
                bytes_iter += sizeof(uint64_t);
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
ssotoggle_done:;

    ctx->errors += err;
    return err;
}

/* --- PMICLoadStep --------------------------------------------------------------
 * Load step test against the power delivery of the module.
 *
 * Every other test in RAMpage is steady state: after a few milliseconds the
 * PMIC on the DDR5 module has settled on the load present, and VDD/VDDQ then
 * stand stable (albeit lowered). The failure mode this never hits is the
 * TRANSIENT one: if the load jumps from 0 to full write load within a few
 * microseconds, the regulator does not follow fast enough and the voltage
 * dips briefly (undershoot). With a tightly set VDDQ, exactly that dip is
 * the moment data flips.
 *
 * Implementation: a square load profile with a 50% duty cycle, the period
 * swept per iteration (50us..1ms = 20kHz..1kHz) in order to hit the control
 * loop of the PMIC and the resonance of the module decoupling instead of
 * catching only a single frequency. During the burst phase the NT store
 * flood runs with the four sso_word() patterns in turn (SSOFullSwing is the
 * one with the largest current step), during the idle phase memory is NOT
 * touched.
 *
 * SYNCHRONIZATION WITHOUT A BARRIER -- important: the load step only takes
 * effect if ALL threads jump at the same time; offset individually they
 * average out into a constant load. The obvious solution (pthread_barrier)
 * is deliberately NOT used here: that is exactly what the old FalseShare
 * version failed on (participant count != actual worker count -> threads
 * leave the barrier unsynchronized -> false positives, see the detailed
 * comment at test_falseshare()). Instead every thread derives its phase
 * from the ABSOLUTE monotonic clock: fmod(now, period) < period/2 is true
 * for all threads at the same time, entirely without shared state, without a
 * participant count and without a deadlock risk on the deadline exit. The
 * threads therefore cannot block each other by construction, and since every
 * thread works exclusively in its own disjoint ctx->buf, a
 * missynchronization here cannot produce false positives either.
 *
 * The throughput is about half of SSOToggle by construction (50% duty cycle)
 * - that is expected and not a bug.
 *
 * Period, pattern and verification hang on the thread's own iter, so the
 * threads drift apart over a run (all writers on the same period: 81 % of
 * the time in the first third, 13 % in the last; review of tests 15-19,
 * 15.11.2026). Do NOT "fix" that by deriving them from the clock: a 0.12.1
 * build did exactly that (0.30 s slots, all threads in step over the whole
 * run) and found nothing any more. Air-cooled 9800X3D, 21.12.2026: at
 * tRAS -13 the drifting version failed 4 of 4 passes after 9-15 s, the
 * clocked one 0 of 4 and 0 of 18 over five edges, at 33 % less throughput.
 * What this test finds comes from threads verifying while others still
 * write, not from the clean load step.
 *
 * Verification density: within one load phase a thread writes its window
 * a good five times over; only the last pass is verified, the earlier four
 * fifths are checked by nobody (review of tests 15-19, 15.11.2026).
 * ---------------------------------------------------------------------- */

/* Half a period = burst duration. The lower bound of 50us is deliberately
 * not smaller: with shorter windows the overhead of the chunk rhythm (see
 * PMICLOADSTEP_CHUNK_WORDS) dominates the edge, and the load step becomes soft
 * instead of steep. */
static const long PMICLOADSTEP_PERIODS_NS[] = {
    50000L, 100000L, 200000L, 500000L, 1000000L
};
#define PMICLOADSTEP_N_PERIODS ((int)(sizeof(PMICLOADSTEP_PERIODS_NS)/sizeof(PMICLOADSTEP_PERIODS_NS[0])))

/* NT stores between two clock queries. 256 words = 2 KiB, at a realistic
 * write rate considerably below 1us - fine enough to hit the 25us edge of
 * the fastest period cleanly, coarse enough that clock_gettime() does not
 * eat half of the burst time. */
#define PMICLOADSTEP_CHUNK_WORDS 256

/* Duration of the load step phase per iteration, verification follows. */
#define PMICLOADSTEP_ITER_SECS   0.25

static uint64_t test_pmicloadstep(ThreadCtx *ctx)
{
    size_t win_off, win_size;
    CoverWalk cw;
    stress_window_begin(ctx, &cw, STRESS_WINDOW_BYTES, &win_off, &win_size);
    uint64_t *p   = (uint64_t *)(ctx->buf + win_off);
    size_t    n   = win_size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    if (n < PMICLOADSTEP_CHUNK_WORDS) { ctx->errors += err; return err; }

    do {
        if (iter > 0 && cover_advance(ctx, &cw, iter, &win_off))
            p = (uint64_t *)(ctx->buf + win_off);
        long   period_ns = PMICLOADSTEP_PERIODS_NS[iter % PMICLOADSTEP_N_PERIODS];
        double period    = (double)period_ns / 1e9;
        double half      = period / 2.0;
        int    phase     = (int)(iter % SSO_PHASES);
        uint32_t rot     = sso_victim_rot(iter / SSO_PHASES, ctx->pass);

        uint64_t bytes_iter = 0;
        size_t   idx        = 0;   /* write position in the window          */
        size_t   written    = 0;   /* total words written                   */
        double   t_end      = now_secs() + PMICLOADSTEP_ITER_SECS;
        size_t   i;

        /* --- Load step phase ------------------------------------------- */
        while (!g_stop) {
            double now = now_secs();
            if (now >= t_end) break;
            if (ctx->use_deadline && deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto pmicloadstep_done;
            }

            if (fmod(now, period) < half) {
                /* Burst: full NT store load with maximum switching current */
                for (size_t k = 0; k < PMICLOADSTEP_CHUNK_WORDS; k++) {
                    uint64_t val = sso_word(phase, idx, rot);
                    _mm_stream_si64((long long *)(p + idx), (long long)val);
                    if (++idx >= n) idx = 0;
                }
                _mm_sfence();
                written    += PMICLOADSTEP_CHUNK_WORDS;
                bytes_iter += PMICLOADSTEP_CHUNK_WORDS * sizeof(uint64_t);
            } else {
                /* Idle: NO memory access - that is half the test. */
                _mm_pause();
            }
        }
        _mm_sfence();
        _mm_mfence();

        /* --- Verification ---------------------------------------------- */
        /* idx starts at 0 every iteration and continues cyclically - what
         * has been written (possibly several times, but always with the same
         * position-dependent value) is therefore exactly the prefix
         * [0, min(written, n)). */
        size_t vn = (written < n) ? written : n;

        /* No flush (v0.12.1): every line of the prefix was NT-stored in THIS
         * iteration, and an NT store invalidates any cached copy, including
         * the verify reads of the previous iteration. Lines outside the
         * prefix may still be cached, but they are not verified. Measured
         * 0.996 DRAM reads per verified line without the flush, the
         * verification 20 instead of 31 ms (review of tests 15-19). */

        for (i = 0; i < vn && !g_stop; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto pmicloadstep_done;
            }
            uint64_t exp = sso_word(phase, i, rot);
            uint64_t got = *(volatile uint64_t *)(p + i);
            if (got != exp) {
                log_error(ctx->thread_id, "PMICLoadStep",
                          (uint64_t)(win_off + i * 8), exp, got,
                          (const volatile uint64_t *)(p + i));
                err++;
            }
            bytes_iter += sizeof(uint64_t);
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
pmicloadstep_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}

/* --- PartialWrite ----------------------------------------------------------------
 * Partial writes: the path no other test enters.
 *
 * A normal store from userspace NEVER produces a partial DRAM write - it
 * loads the line via RFO and writes it back completely later. WriteFlood/
 * NTBurstFlush do not produce any either: their NT stores run sequentially
 * through memory, so the write-combining buffer always fills completely and
 * is evacuated as a whole 64-byte line.
 *
 * Here exactly ONE word per cache line is written deliberately via an NT
 * store and pushed out immediately with an sfence, so the WC buffer leaves
 * the core only partially filled.
 *
 * What the memory controller makes of it (measured 14.11.2026 on AM5,
 * 9800X3D, amd_umc CAS counters): NO masked write. Per partial NT store the
 * UMC issues one CAS read and one full CAS write (1.05 / 0.98 per line; a
 * full-line NT store: 0.00 / 1.00). The
 * controller reads the line, merges the word and writes the whole line
 * back, so the DRAM-internal on-die-ECC read-modify-write (tCCD_L_WR) is
 * never entered. In the test itself CAS read/write is 1.09-1.12 (1.11
 * expected with one read per partial store, 0.21 with masked writes).
 * What the test does produce: per line a read and a write to the same
 * address, then the read of the neighbouring line in the same row - a
 * write-to-read switch in the same bank group at minimum distance, ~15 M
 * times per second and thread. That matches the timing sweep (tWTR_L -5:
 * FAIL after 1 s in both passes). AM4 behaves the same (see DIAGNOSIS[]).
 *
 * The verification checks not only the target word but also the seven
 * words of the same line that were NOT written. Since every round reads
 * the whole line and writes it back, a read error in one of them is stored
 * and found here - unlike the read tests, every transferred bit ends up
 * verified.
 *
 * Rotating over the iterations: target word position (0-7) and mask width
 * (8 bytes via _mm_stream_si64 or 4 bytes via _mm_stream_si32), so that all
 * byte lane positions get their turn.
 *
 * The sfence per line caps the throughput hard (~20% bus utilisation) - low
 * GB/s are expected here and not a bug. It is not what prevents combining
 * (every store hits a different line, without the sfence it is still one
 * read plus one write per line, only 30x faster); it makes the
 * write-to-read switch strictly serial, which may be exactly where the
 * sharpness comes from. Not removed without a measurement at the tWTR_L
 * edge.
 *
 * PARTIALWRITE_ROUNDS: the partial write phase runs several times per setup.
 * Without that, the base pattern pass (writing 64 B/line) and the verify
 * pass (reading 64 B/line) dominate the runtime completely - in the first
 * measurement run the test was at 19 GB/s because of that, so close to
 * normal full-line bandwidth, and the partial writes it is all about were
 * only a marginal phenomenon. Every round writes a different value (a
 * round-dependent salt), and verification is against the last round written
 * COMPLETELY.
 * ---------------------------------------------------------------------- */
#define PARTIALWRITE_ROUNDS 8
static inline uint64_t partialwrite_base(uint64_t key, size_t line, size_t word)
{
    uint64_t x = key ^ ((uint64_t)line * 0x9E3779B97F4A7C15ULL)
                     ^ ((uint64_t)word * 0xBF58476D1CE4E5B9ULL);
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    return x;
}

static inline uint64_t partialwrite_over(uint64_t key, size_t line, int round)
{
    /* A clearly different bit picture than partialwrite_base(), so that a partial
     * write that was not executed or landed in the wrong place is guaranteed
     * to stand out. `round` is included so that each of the PARTIALWRITE_ROUNDS
     * rounds writes a different value to the same spot - otherwise, from
     * round 2 on, it would no longer be distinguishable whether the partial
     * write was executed at all. */
    uint64_t x = ~key ^ ((uint64_t)line * 0xD6E8FEB86659FD93ULL)
                      ^ ((uint64_t)round * 0x94D049BB133111EBULL);
    x ^= x >> 32; x *= 0xD6E8FEB86659FD93ULL;
    x ^= x >> 29;
    return x;
}

static uint64_t test_partialwrite(ThreadCtx *ctx)
{
    size_t win_off, win_size;
    CoverWalk cw;
    stress_window_begin(ctx, &cw, STRESS_WINDOW_BYTES, &win_off, &win_size);
    uint64_t *p   = (uint64_t *)(ctx->buf + win_off);
    uint64_t  err = 0, iter = 0;

    static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);
    size_t lines = win_size / CACHE_LINE;
    if (lines < 2) { ctx->errors += err; return err; }

    do {
        /* Only here, between two iterations: the previous one has verified
         * every line including the done_round bookkeeping. */
        if (iter > 0 && cover_advance(ctx, &cw, iter, &win_off))
            p = (uint64_t *)(ctx->buf + win_off);
        uint64_t key    = ctx->seed ^ (iter * 0x4D3A5F1200BEEF00ULL)
                                    ^ ((uint64_t)ctx->thread_id << 40);
        size_t   tgt    = (size_t)(iter % CL_WORDS);        /* target word in the line */
        int      narrow = (int)((iter / CL_WORDS) & 1);     /* 4-byte instead of 8-byte mask */
        uint64_t bytes_iter = 0;
        size_t   l, w;

        /* --- Phase 1: base pattern into the complete line --------------- */
        for (l = 0; l < lines; l++) {
            if ((l & 0x3FFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto partialwrite_done;
            }
            uint64_t *line = p + l * CL_WORDS;
            for (w = 0; w < CL_WORDS; w++)
                line[w] = partialwrite_base(key, l, w);
            bytes_iter += CACHE_LINE;
        }
        /* Write everything back to DRAM and evict the cache: the partial
         * write below only takes effect if the line is NOT in the cache -
         * otherwise the cache catches it and no partial transfer appears on
         * the bus at all. */
        flush_buffer((const uint8_t *)p, lines * CACHE_LINE);

        /* --- Phase 2: exactly ONE word per line via NT store + sfence ---
         * PARTIALWRITE_ROUNDS passes, each with its own value. `done_round`/
         * `done_lines` record how far the last pass (possibly aborted by the
         * deadline) got - the verification below needs that to form the
         * right expected value per line. Without this bookkeeping, an abort
         * in the middle of a round reported the lines not yet reached
         * wrongly as errors (false positives). */
        int    done_round = -1;   /* last completely written round */
        size_t done_lines = 0;    /* lines with the value from done_round + 1 */
        int    aborted    = 0;

        for (int round = 0; round < PARTIALWRITE_ROUNDS && !g_stop && !aborted; round++) {
            for (l = 0; l < lines; l++) {
                if ((l & 0x3FFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    done_lines = l;
                    aborted    = 1;
                    break;
                }
                uint64_t  val  = partialwrite_over(key, l, round);
                uint64_t *slot = p + l * CL_WORDS + tgt;

                if (narrow)
                    _mm_stream_si32((int *)slot, (int)(uint32_t)val);
                else
                    _mm_stream_si64((long long *)slot, (long long)val);

                /* Forces the evacuation of the only partially filled WC
                 * buffer and serialises the read/write switch per line
                 * (see the header comment). */
                _mm_sfence();
                bytes_iter += narrow ? 4 : 8;
            }
            if (!aborted) { done_round = round; done_lines = 0; }
        }
        _mm_mfence();

        /* Nothing written (abort in round 0 before the first line) ->
         * there is no meaningful expected value for the target word. */
        if (done_round < 0 && done_lines == 0) {
            __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
            goto partialwrite_done;
        }

        /* --- Phase 3: check the target word AND untouched neighbors ----- */
        flush_buffer((const uint8_t *)p, lines * CACHE_LINE);
        for (l = 0; l < lines && !g_stop; l++) {
            if ((l & 0x3FFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto partialwrite_done;
            }
            uint64_t *line = p + l * CL_WORDS;
            /* Lines before done_lines already carry the value of the round
             * done_round+1 that was started, all others that of
             * done_round. */
            int       vround = (l < done_lines) ? (done_round + 1) : done_round;
            uint64_t  val    = partialwrite_over(key, l, vround);

            for (w = 0; w < CL_WORDS; w++) {
                uint64_t exp = partialwrite_base(key, l, w);
                /* vround < 0: this line never saw a partial write in phase 2
                 * (abort in the middle of round 0) - then the target word
                 * still holds the base pattern unchanged. */
                if (w == tgt && vround >= 0) {
                    if (narrow)
                        /* Little endian: _mm_stream_si32 replaced exactly the
                         * lower 4 bytes of the word, the upper 4 must show
                         * the base pattern unchanged. */
                        exp = (exp & 0xFFFFFFFF00000000ULL)
                            | (uint64_t)(uint32_t)val;
                    else
                        exp = val;
                }
                uint64_t got = *(volatile uint64_t *)(line + w);
                if (got != exp) {
                    log_error(ctx->thread_id, "PartialWrite",
                              (uint64_t)(win_off + (l * CL_WORDS + w) * 8),
                              exp, got,
                              (const volatile uint64_t *)(line + w));
                    err++;
                }
            }
            bytes_iter += CACHE_LINE;
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
partialwrite_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}

/* --- BusTurnaround ---------------------------------------------------------
 * Stresses tRDWR and tWRRD: the switching delay between read and write
 * bursts on the same memory bus.
 * When switching from reads to writes (and back), the IMC has to observe a
 * dead time - tRDWR (read->write) and tWRRD (write->read).
 * Values that are too tight lead to bus collisions that show up as data
 * errors.
 *
 * v0.7.0 (C-13): the earlier 1 MiB chunk approach (write the whole chunk,
 * then read the whole chunk) fits entirely into the L3 of every realistic
 * AM5 CPU - the read burst therefore demonstrably never reached the memory
 * bus (measured 4.74 ns/line, exactly at the L3 reference level of 4.96,
 * against 11.24 ns/line for real DRAM). New pattern at cache line
 * granularity: one NT store per line (which bypasses the cache on writing
 * anyway), sfence, then clflush + read of the neighboring line written just
 * before - which is thereby guaranteed to be removed from every cache level
 * before it is read. Every step is therefore a real turnaround over the
 * memory bus, independent of the chunk size. */
static inline uint64_t busturnaround_word(uint64_t seed, size_t l, size_t w, uint64_t key)
{
    /* A pure function of (l, w), no running RNG state: writing and the
     * verification offset by one line have to be able to compute the same
     * expected value independently of each other. */
    uint64_t s = seed ^ ((uint64_t)l * 0x9E3779B97F4A7C15ULL)
                      ^ ((uint64_t)w * 0xBF58476D1CE4E5B9ULL);
    return xorshift64(&s) ^ key;
}

static uint64_t test_busturnaround(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    static const size_t CL_WORDS = CACHE_LINE / sizeof(uint64_t);
    size_t n_lines = n / CL_WORDS;
    if (n_lines < 2) { ctx->errors += err; return err; }

    do {
        uint64_t seed = ctx->seed ^ (iter * 0xB057A000B057A000ULL)
                                  ^ ((uint64_t)ctx->thread_id << 20);
        uint64_t key  = seed ^ 0x5A5A5A5A5A5A5A5AULL;
        uint64_t bytes_iter = 0;

        /* Write line 0 up front (NT store) - there is no previous line yet
         * that could be verified along with it in the same step. */
        for (size_t w = 0; w < CL_WORDS; w++)
            _mm_stream_si64((long long *)(p + w),
                             (long long)busturnaround_word(seed, 0, w, key));
        _mm_sfence();
        bytes_iter += CACHE_LINE;

        for (size_t l = 1; l < n_lines && !g_stop; l++) {
            /* C-11: mid-loop deadline check, masked (0xFFFF lines = 4 MiB
             * between checks) - there is already clflush+mfence overhead per
             * line, but with very large buffers (millions of lines) the
             * clock_gettime() overhead would still be noticeable
             * unmasked. */
            if ((l & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto busturnaround_done;
            }
            uint64_t *cur  = p + l       * CL_WORDS;
            uint64_t *prev = p + (l - 1) * CL_WORDS;

            /* Write: current line via NT store (the cache is never touched) */
            for (size_t w = 0; w < CL_WORDS; w++)
                _mm_stream_si64((long long *)(cur + w),
                                 (long long)busturnaround_word(seed, l, w, key));
            _mm_sfence();

            /* Turnaround: evict the previous line, then read it - forces a
             * real DRAM access directly after the write. One clflush evicts
             * the whole 64-byte line. v0.12.1 (review of tests 25-29, point
             * 85): up to 0.12.0 this flushed the same line eight times
             * (prev + w with w < 8 stays inside the line); one flush is 3x
             * the steps per second, the comparison still reads DRAM. */
            _mm_clflush((void *)prev);
            _mm_mfence();

            for (size_t w = 0; w < CL_WORDS && !g_stop; w++) {
                uint64_t exp = busturnaround_word(seed, l - 1, w, key);
                uint64_t got = *(volatile uint64_t *)(prev + w);
                if (got != exp) {
                    log_error(ctx->thread_id, "BusTurnaround",
                              (uint64_t)((l - 1) * CL_WORDS + w) * 8, exp, got,
                              (const volatile uint64_t *)(prev + w));
                    err++;
                }
            }
            bytes_iter += 2ULL * CACHE_LINE;
        }

        /* The last written line has not received a verify read yet (that
         * would only happen in the next loop step) - catch up here, so that
         * fail-fast checks every written line within the same iteration, as
         * in every other test. */
        if (!g_stop) {
            size_t last = n_lines - 1;
            uint64_t *lp = p + last * CL_WORDS;
            _mm_clflush((void *)lp);
            _mm_mfence();
            for (size_t w = 0; w < CL_WORDS && !g_stop; w++) {
                uint64_t exp = busturnaround_word(seed, last, w, key);
                uint64_t got = *(volatile uint64_t *)(lp + w);
                if (got != exp) {
                    log_error(ctx->thread_id, "BusTurnaround",
                              (uint64_t)(last * CL_WORDS + w) * 8, exp, got,
                              (const volatile uint64_t *)(lp + w));
                    err++;
                }
            }
            bytes_iter += CACHE_LINE;
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
busturnaround_done:;

    ctx->errors += err;
    return err;
}

/* --- RdRdStress ------------------------------------------------------------
 * Originally meant for tRDRD_SC/SD/DD (minimum distance between consecutive
 * reads by source). Measured (14.11.2026) it is something else: after a
 * short sequential write pass it reads randomly over four regions, i.e.
 * over the whole chunk - activate-heavy.
 * The timing sweep fits that: tRCD -3 fails after 2 s, tRP and tRAS within
 * a pass, while at tRDRD_SCL -3 it passed and six other tests failed.
 * Tightly consecutive reads come from streaming instead (a single
 * sequential reader produces more CAS reads per second at 7.5 reads per
 * activate). SD/DD do not apply with one DIMM per channel anyway. Name
 * kept, diagnosis moved to tRCD/tRP/tRAS (v0.12.0).
 * Since v0.12.0 (review point 8) every fetched line is verified in full
 * (one line of each region per Feistel index, batch of 4 with prefetch),
 * and each write pass is followed by 8 read rounds with a fresh Feistel
 * key, so reads still dominate: 16 threads 862 M CAS reads and 806 M
 * activates per second (UMC, 03.12.2026; before 843 M and 698 M).
 * ---------------------------------------------------------------------- */
#define RDRDSTRESS_ROUNDS 8
#define RDRDSTRESS_BATCH  4

static uint64_t test_rdrdstress(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    size_t region = n / 4;
    if (region < 1024) { ctx->errors += err; return err; }

    uint64_t *r[4] = { p, p + region, p + region * 2, p + region * 3 };
    size_t    rl   = region / 8;          /* whole lines per region */
    int       hb   = feistel_half_bits_for(rl);

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x4D4D4D4D4D4D4D4DULL)
                                  ^ ((uint64_t)ctx->thread_id << 28);
        uint64_t key  = seed ^ 0x1234ABCD5678EF01ULL;
        uint64_t k[4] = { key, ~key, key << 1, key >> 1 };
        uint64_t bytes_iter = 0;
        size_t i;

        for (i = 0; i < region; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto rdrdstress_done;
            }
            r[0][i] = (uint64_t)i ^ k[0];
            r[1][i] = (uint64_t)i ^ k[1];
            r[2][i] = (uint64_t)i ^ k[2];
            r[3][i] = (uint64_t)i ^ k[3];
            bytes_iter += 4 * sizeof(uint64_t);
        }
        flush_buffer(ctx->buf, ctx->size);

        for (int rd = 0; rd < RDRDSTRESS_ROUNDS && !g_stop; rd++) {
            uint64_t permkey = seed ^ 0x8E1A9C6F8E1A9C6FULL
                                    ^ ((uint64_t)rd * 0x9E3779B97F4A7C15ULL);
            for (i = 0; i < rl && !g_stop; i += RDRDSTRESS_BATCH) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto rdrdstress_done;
                }
                size_t li[RDRDSTRESS_BATCH];
                size_t nb = (rl - i < RDRDSTRESS_BATCH) ? rl - i : RDRDSTRESS_BATCH;
                for (size_t b = 0; b < nb; b++) {
                    li[b] = (size_t)feistel_permute(i + b, permkey, hb, rl) * 8;
                    for (int g = 0; g < 4; g++)
                        _mm_prefetch((const char *)(r[g] + li[b]), _MM_HINT_T0);
                }
                for (size_t b = 0; b < nb; b++) {
                    for (int g = 0; g < 4; g++) {
                        const uint64_t *q = r[g] + li[b];
                        uint64_t d = 0;
                        for (size_t w = 0; w < 8; w++)
                            d |= q[w] ^ ((uint64_t)(li[b] + w) ^ k[g]);
                        if (!d) continue;
                        for (size_t w = 0; w < 8; w++) {
                            size_t   idx = li[b] + w;
                            uint64_t exp = (uint64_t)idx ^ k[g];
                            uint64_t got = *(volatile uint64_t *)(r[g] + idx);
                            if (got != exp) {
                                log_error(ctx->thread_id, "RdRdStress",
                                          (uint64_t)(region * g + idx) * 8,
                                          exp, got,
                                          (const volatile uint64_t *)(r[g] + idx));
                                err++;
                            }
                        }
                    }
                }
                bytes_iter += nb * 4 * 64;
            }
        }

        /* words past the last whole line of each region, once */
        for (int g = 0; g < 4 && !g_stop; g++)
            for (size_t idx = rl * 8; idx < region; idx++) {
                uint64_t exp = (uint64_t)idx ^ k[g];
                uint64_t got = *(volatile uint64_t *)(r[g] + idx);
                if (got != exp) {
                    log_error(ctx->thread_id, "RdRdStress",
                              (uint64_t)(region * g + idx) * 8, exp, got,
                              (const volatile uint64_t *)(r[g] + idx));
                    err++;
                }
            }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
rdrdstress_done:;

    ctx->errors += err;
    return err;
}

/* --- RandomRowMix (WrWrStress until v0.12.0) ------------------------------
 * Per step one random index, one 8-byte store into each of four 64 MiB
 * regions (Feistel order); then flush and verify every word in another
 * random order; the same again with inverted data.
 *
 * Built as a tWRWR_SC/SD/DD test, measured as something else (review of
 * tests 10-14, 15.11.2026, 16 threads, UMC counters):
 *   - Every cacheable 8-byte store misses: one DRAM read plus one full line
 *     write. Per step 4.9 reads and 2.0 writes, 2.5 reads per write; 72 %
 *     of the time is the random verify pass. Dense back-to-back writes are
 *     rarer here than in most other tests.
 *   - 1096 million ACT/s at 1.03 CAS per ACT, bus 76 %: the highest
 *     activate rate of the measured tests -- nearly every access opens a
 *     new row.
 *   - The distance between the regions has no effect on the channel
 *     (address bit 8), see RANDOMROWMIX_WINDOW_BYTES. tWRWR_SCL went down to
 *     1 in the timing sweep without a hit.
 *   - The throughput display counts 32 bytes per step, the bus moves about
 *     442 -- per-TB comparisons with other tests are a counting artifact.
 * ---------------------------------------------------------------------- */
static uint64_t test_randomrowmix(ThreadCtx *ctx)
{
    /* A window instead of the whole chunk, see RANDOMROWMIX_WINDOW_BYTES.
     * The access pattern, the region split and the verification stay unchanged - only
     * the region they run over shrinks. */
    size_t win_off, win_size;
    CoverWalk cw;
    stress_window_begin(ctx, &cw, RANDOMROWMIX_WINDOW_BYTES, &win_off, &win_size);
    uint64_t *p   = (uint64_t *)(ctx->buf + win_off);
    size_t    n   = win_size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    size_t region = n / 4;
    if (region < 1024) { ctx->errors += err; return err; }

    uint64_t *r0 = p;
    uint64_t *r1 = p + region;
    uint64_t *r2 = p + region * 2;
    uint64_t *r3 = p + region * 3;

    /* v0.7.0 (C-17): region does not change within the function, so the
     * bit width for the Feistel bijection is computed once up front. */
    int half_bits = feistel_half_bits_for(region);

    do {
        /* The four regions keep their distance, only the base moves. */
        if (iter > 0 && cover_advance(ctx, &cw, iter, &win_off)) {
            p  = (uint64_t *)(ctx->buf + win_off);
            r0 = p;
            r1 = p + region;
            r2 = p + region * 2;
            r3 = p + region * 3;
        }
        uint64_t seed = ctx->seed ^ (iter * 0x5757575757575757ULL)
                                  ^ ((uint64_t)ctx->thread_id << 24);
        uint64_t key      = seed ^ 0xFEDCBA9876543210ULL;
        uint64_t permkey1 = seed ^ 0x3D5B1F793D5B1F79ULL;
        uint64_t bytes_iter = 0;
        size_t i;

        /* Phase 1 (C-17): the written order within each region via a Feistel
         * bijection instead of strictly sequential - rationale as in
         * RdRdStress (otherwise the prefetcher recognizes four clean forward
         * streams, measured a factor of 10.3). No fence between the four
         * words of a step, so that the IMC still has to schedule all four
         * writes in rapid succession (unchanged from before). The content
         * depends only on the index, as before. */
        for (i = 0; i < region && !g_stop; i++) {
            /* C-11: mid-loop deadline check, masked (0xFFFF). */
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto randomrowmix_done;
            }
            size_t idx = (size_t)feistel_permute(i, permkey1, half_bits, region);
            *(volatile uint64_t *)(r0 + idx) = (uint64_t)idx ^ key;
            *(volatile uint64_t *)(r1 + idx) = (uint64_t)idx ^ ~key;
            *(volatile uint64_t *)(r2 + idx) = (uint64_t)idx ^ (key << 1);
            *(volatile uint64_t *)(r3 + idx) = (uint64_t)idx ^ (key >> 1);
            bytes_iter += 4 * sizeof(uint64_t);
        }
        _mm_sfence();
        flush_buffer((const uint8_t *)p, win_size);

        /* Phase 2: verify - its own independent permutation, so that the
         * verify order does not coincide with the write order by
         * accident. */
        uint64_t permkey2 = permkey1 ^ 0x9E9E9E9E9E9E9E9EULL;
        for (i = 0; i < region && !g_stop; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto randomrowmix_done;
            }
            size_t idx = (size_t)feistel_permute(i, permkey2, half_bits, region);
            uint64_t e0 = (uint64_t)idx ^ key;
            uint64_t e1 = (uint64_t)idx ^ ~key;
            uint64_t e2 = (uint64_t)idx ^ (key << 1);
            uint64_t e3 = (uint64_t)idx ^ (key >> 1);

            uint64_t g0 = *(volatile uint64_t *)(r0 + idx);
            uint64_t g1 = *(volatile uint64_t *)(r1 + idx);
            uint64_t g2 = *(volatile uint64_t *)(r2 + idx);
            uint64_t g3 = *(volatile uint64_t *)(r3 + idx);

            if (g0 != e0) { log_error(ctx->thread_id, "RandomRowMix", (uint64_t)(win_off + idx*8), e0, g0, (const volatile uint64_t *)(r0 + idx)); err++; }
            if (g1 != e1) { log_error(ctx->thread_id, "RandomRowMix", (uint64_t)(win_off + (region+idx)*8), e1, g1, (const volatile uint64_t *)(r1 + idx)); err++; }
            if (g2 != e2) { log_error(ctx->thread_id, "RandomRowMix", (uint64_t)(win_off + (region*2+idx)*8), e2, g2, (const volatile uint64_t *)(r2 + idx)); err++; }
            if (g3 != e3) { log_error(ctx->thread_id, "RandomRowMix", (uint64_t)(win_off + (region*3+idx)*8), e3, g3, (const volatile uint64_t *)(r3 + idx)); err++; }
            bytes_iter += 4 * sizeof(uint64_t);
        }

        /* Phase 3: inverted interleaved write + verify (different bit patterns),
         * with a separate permutation each for writing and verifying. */
        if (!g_stop) {
            uint64_t permkey3 = permkey1 ^ 0x5151515151515151ULL;
            for (i = 0; i < region && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto randomrowmix_done;
                }
                size_t idx = (size_t)feistel_permute(i, permkey3, half_bits, region);
                *(volatile uint64_t *)(r0 + idx) = ~((uint64_t)idx ^ key);
                *(volatile uint64_t *)(r1 + idx) = ~((uint64_t)idx ^ ~key);
                *(volatile uint64_t *)(r2 + idx) = ~((uint64_t)idx ^ (key << 1));
                *(volatile uint64_t *)(r3 + idx) = ~((uint64_t)idx ^ (key >> 1));
                bytes_iter += 4 * sizeof(uint64_t);
            }
            _mm_sfence();
            flush_buffer((const uint8_t *)p, win_size);

            uint64_t permkey4 = permkey1 ^ 0xC3C3C3C3C3C3C3C3ULL;
            for (i = 0; i < region && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto randomrowmix_done;
                }
                size_t idx = (size_t)feistel_permute(i, permkey4, half_bits, region);
                uint64_t e0 = ~((uint64_t)idx ^ key);
                uint64_t e1 = ~((uint64_t)idx ^ ~key);
                uint64_t e2 = ~((uint64_t)idx ^ (key << 1));
                uint64_t e3 = ~((uint64_t)idx ^ (key >> 1));

                uint64_t g0 = *(volatile uint64_t *)(r0 + idx);
                uint64_t g1 = *(volatile uint64_t *)(r1 + idx);
                uint64_t g2 = *(volatile uint64_t *)(r2 + idx);
                uint64_t g3 = *(volatile uint64_t *)(r3 + idx);

                if (g0 != e0) { log_error(ctx->thread_id, "RandomRowMix", (uint64_t)(win_off + idx*8), e0, g0, (const volatile uint64_t *)(r0 + idx)); err++; }
                if (g1 != e1) { log_error(ctx->thread_id, "RandomRowMix", (uint64_t)(win_off + (region+idx)*8), e1, g1, (const volatile uint64_t *)(r1 + idx)); err++; }
                if (g2 != e2) { log_error(ctx->thread_id, "RandomRowMix", (uint64_t)(win_off + (region*2+idx)*8), e2, g2, (const volatile uint64_t *)(r2 + idx)); err++; }
                if (g3 != e3) { log_error(ctx->thread_id, "RandomRowMix", (uint64_t)(win_off + (region*3+idx)*8), e3, g3, (const volatile uint64_t *)(r3 + idx)); err++; }
                bytes_iter += 4 * sizeof(uint64_t);
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
randomrowmix_done:;
    cover_end(ctx, &cw, iter);

    ctx->errors += err;
    return err;
}


/* --- FabricFlood -----------------------------------------------------------
 * Stresses the Infinity Fabric (CCD<->IOD<->IMC) through simultaneous
 * independent cache line requests from all threads at once.
 * Sequential bursts are easy for the fabric (stream mode).
 * Many parallel random cache line requests fill the fabric request queue and
 * force the scheduler into maximum arbitration effort.
 * With FCLK marginals: error correction raises the latency measurably, and
 * with enough load data errors appear.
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
        uint64_t bytes_iter = 0;
        size_t i;

        /* Phase 1: write the address-based pattern (O(1) verification without
         * extra memory, see phase 2).
         *
         * v0.7.3: there used to be an ADDITIONAL complete write pass with an
         * xorshift pattern here, including its own flush_buffer() -- nobody
         * ever read its values, they were overwritten by the address-based
         * pattern immediately afterwards. About a third of the test time went
         * into data nobody verifies; without the dead pass, correspondingly
         * more flood reads fit into the same time window. */
        uint64_t rng = seed ^ 0xDEADF00D00000000ULL;
        for (i = 0; i < n; i++) {
            if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto fabricflood_done;
            }
            p[i] = (uint64_t)i ^ key;
            bytes_iter += sizeof(uint64_t);
        }
        flush_buffer(ctx->buf, ctx->size);

        /* Now flood: random CL reads, verify first word of each CL */
        for (size_t hit = 0; hit < n_cls && !g_stop; hit++) {
            /* C-11: mid-loop deadline check, masked (0xFFFF) - every hit
             * already reads a whole cache line (8 words). */
            if ((hit & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto fabricflood_done;
            }
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            size_t cl_idx = (size_t)(rng >> 33) % n_cls;
            size_t base   = cl_idx * CL;

            /* Read all 8 words of this cache line */
            for (size_t w = 0; w < CL; w++) {
                uint64_t exp = (uint64_t)(base + w) ^ key;
                uint64_t got = *(volatile uint64_t *)(p + base + w);
                if (got != exp) {
                    log_error(ctx->thread_id, "FabricFlood",
                              (uint64_t)(base + w) * 8, exp, got,
                              (const volatile uint64_t *)(p + base + w));
                    err++;
                }
            }
            bytes_iter += CL * sizeof(uint64_t);
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* 1x full write (address pattern) + n_cls flood reads of CL words */
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
fabricflood_done:;

    ctx->errors += err;
    return err;
}

/* --- ProducerConsumer ------------------------------------------------------
 * Producer/consumer pattern: one half of the threads writes, the other reads
 * the same addresses immediately.
 * Forces maximum coherency invalidation traffic over the Infinity Fabric:
 * every write of the producer invalidates the cache line at the consumer,
 * which then triggers a fresh fetch over the fabric.
 * With FCLK marginals, errors accumulate in the coherency transfers before
 * the error correction takes hold.
 * Implementation: two thread groups share a buffer. The producer writes
 * sequentially, the consumer reads with minimum delay.
 * The roles are distributed alternately over the logical CPUs and every
 * worker pins itself -- both are mandatory for the test to be effective, see
 * the rationale in pc_worker() and test_prodcons().
 * ---------------------------------------------------------------------- */

/* Shared state between producer and consumer threads */
typedef struct {
    volatile uint64_t  seq;       /* sequence counter, written by producer  */
    uint64_t           pad[7];    /* pad to full cache line                  */
} ProdConsSlot;

/* Global shared buffer for ProducerConsumer test.
 * Allocated once per test run, reused across iterations. */
static ProdConsSlot *g_pc_slots    = NULL;
static size_t        g_pc_nslots   = 0;
static volatile int  g_pc_running  = 0;
static uint64_t      g_pc_key      = 0;
/* v0.7.3: step size of the arena traversal. Coprime to g_pc_nslots so that
 * a traversal still hits every slot exactly once (see test_prodcons()). A
 * sequential sweep (stride 1) was served by the hardware prefetcher -- the
 * lines did come from DRAM then, but in the stream mode that is easy for the
 * fabric instead of as real demand misses. */
static size_t        g_pc_stride   = 1;

/* v0.7.3 -- SELF-VALIDATING PAYLOAD, do not revert.
 *
 * Previously the consumer checked exclusively `if (seq_got == 0)`, i.e.
 * whether the decoded value is exactly 0. That only holds if the word read
 * happens to be exactly `key ^ i` -- with real corruption practically never.
 * Demonstrated by error injection: a permanently defective cell that every
 * consumer reads thousands of times per second yielded 0 errors/PASS; even
 * with EVERY slot permanently corrupted it stayed at 0 errors/PASS. ProdCons
 * was therefore not a test but a pure load generator.
 *
 * Why not simply check against the expected seq value: several producers
 * write the same slots concurrently, so the consumer fundamentally cannot
 * know the current seq state (which is exactly the intent of the
 * producer/consumer pattern). Solution: the value carries its own checksum.
 * Low 32 bits = sequence number, high 32 bits = a check field derived from
 * it and the slot index. The consumer decodes the sequence number from the
 * word read and recomputes the check field -- that works regardless of which
 * producer wrote when. A bit flip in either half breaks the consistency and
 * is detected with probability 1 - 2^-32.
 *
 * The key is deliberately GLOBAL (g_pc_key) instead of per thread: with a
 * per-thread key a consumer could not recompute the value of another
 * producer -- exactly the reason the old check could not check anything. */
static inline uint64_t pc_check32(uint64_t seq32, uint64_t idx, uint64_t key)
{
    /* splitmix64 finalizer, as elsewhere in the code (strong avalanche). */
    uint64_t x = (seq32 << 20) ^ idx ^ key;
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27; x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x >> 32;
}

static inline uint64_t pc_payload(uint64_t seq, uint64_t idx, uint64_t key)
{
    uint64_t s32 = seq & 0xFFFFFFFFULL;
    return (pc_check32(s32, idx, key) << 32) | s32;
}

/* The value a slot word SHOULD hold, reconstructed from the word itself:
 * keeps its sequence number, recomputes the check field. got == pc_expect()
 * <=> the word is a valid payload of slot idx. */
static inline uint64_t pc_expect(uint64_t got, uint64_t idx, uint64_t key)
{
    uint64_t s32 = got & 0xFFFFFFFFULL;
    return (pc_check32(s32, idx, key) << 32) | s32;
}

/* v0.12.1: the exact value a corrupted slot word held, if it can be pinned
 * down. pc_expect() keeps the sequence half of the word read, so a flip
 * there turns the whole check field into noise and the log line says
 * nothing about which bits flipped (`exp~=`). But a valid payload is a
 * 32-bit code word, so every corruption confined to ONE byte lane (the
 * lanes of the DQ analysis) can be tried: in the check field (then the
 * sequence half is intact and pc_expect() is the answer) or in the
 * sequence half (255 values per lane whose check field must match the one
 * read). Exactly one candidate = the original word; none or several = not
 * recoverable, the caller keeps the reconstructed value and the `exp~=`
 * mark. A false match needs a 2^-32 coincidence per candidate, about
 * 2.4e-7 over the ~1000 tried. Air-cooled 9800X3D, 21.12.2026: all 11
 * ProdCons flips of a measurement package sat in one lane (5 x DQ3, 6 x
 * lane 1, up to three bits) and were recovered by hand this way. Runs only
 * on the error path. */
static int pc_recover(uint64_t got, uint64_t idx, uint64_t key, uint64_t *out)
{
    uint64_t lo   = got & 0xFFFFFFFFULL;
    uint64_t hi   = got >> 32;
    uint64_t cand = 0;
    int      n    = 0;

    /* Check field hit, sequence number intact. */
    uint64_t d = pc_check32(lo, idx, key) ^ hi;
    for (int l = 0; l < 4 && d; l++)
        if ((d & ~(0xFFULL << (8 * l))) == 0) {
            cand = pc_expect(got, idx, key);
            n++;
            break;
        }
    /* Sequence number hit, check field intact. */
    for (int l = 0; l < 4; l++)
        for (uint64_t v = 1; v < 256; v++) {
            uint64_t s32 = lo ^ (v << (8 * l));
            if (pc_check32(s32, idx, key) == hi) {
                cand = (hi << 32) | s32;
                n++;
            }
        }
    if (n != 1)
        return 0;
    *out = cand;
    return 1;
}

/* Error line for a slot word that failed its check: the exact expected
 * value if pc_recover() finds it, otherwise the reconstructed one, marked
 * as such (`exp~=`, left out of the DQ analysis). */
static void pc_log_error(int tid, const char *name, uint64_t idx,
                         uint64_t got, uint64_t key)
{
    uint64_t exp;
    if (pc_recover(got, idx, key, &exp))
        log_error_ex(tid, name, idx * sizeof(ProdConsSlot), exp, got, 0);
    else
        log_error_ex(tid, name, idx * sizeof(ProdConsSlot),
                     pc_expect(got, idx, key), got, 1);
}

/* v0.12.1 -- PRODUCER PRE-CHECK, do not revert.
 *
 * The consumers alone see only a fraction of the corrupted values: a wrong
 * value lives until the next producer passes the slot, and the consumers
 * sweep in a pack, so most slots are rewritten before any consumer gets
 * there. Measured with injected errors (review of tests 15-19, 15.11.2026,
 * 9800X3D, 16 threads): the consumers found 22-42 % of them in four runs.
 * The producer therefore checks the word it is about to overwrite -- the
 * store fetches the line anyway (RFO), so the read costs no extra DRAM
 * access. With it 99.97 % of the injected errors were found, producer speed
 * unchanged, consumers -6 %. Producer finds go through the same log line and
 * the same de-duplication as consumer finds.
 *
 * Several producers write the same slot concurrently; an aligned 8-byte
 * store is atomic, so the word read is always SOME producer's valid payload
 * and the check cannot produce a false positive from the race. */

/* v0.8.15 -- CONSUMER FAN-OUT DE-DUPLICATION, do not revert.
 *
 * Every consumer sweeps the WHOLE arena, and a corrupted slot survives until
 * the producer overwrites it again -- roughly one producer traversal. Within
 * that window each of the N consumers passes the slot exactly once, so ONE
 * physical event produced N identical log lines and was counted N times.
 * Seen in the tester logs (0.8.4, 16 threads): eight ERROR lines with a
 * byte-identical (offset, exp, got) triple, 21 of 83 error lines in one
 * session were such duplicates. The first reporter also sets g_stop, so the
 * other seven arrived in the short window before their next loop check --
 * the `!g_stop` check in the sweep alone therefore does NOT prevent this.
 *
 * A direct-mapped table of (slot, value) pairs suppresses the repeats. The
 * key deliberately includes the value read: a slot that fails AGAIN with a
 * different wrong value is a new event and is still reported; only the
 * identical re-read of the same corruption is dropped. A hash collision can
 * only ever cost a suppression (the full key is compared), never cause one.
 *
 * The table is reset per test_prodcons() call, i.e. per pass -- a defect that
 * survives into the next pass is meant to be reported again. */
#define PC_DEDUP_SLOTS 256
typedef struct {
    uint64_t idx;
    uint64_t got;
    int      used;
} PCDedupEntry;
static PCDedupEntry    g_pc_dedup[PC_DEDUP_SLOTS];
static pthread_mutex_t g_pc_dedup_mutex = PTHREAD_MUTEX_INITIALIZER;

static void pc_dedup_reset(void)
{
    pthread_mutex_lock(&g_pc_dedup_mutex);
    memset(g_pc_dedup, 0, sizeof(g_pc_dedup));
    pthread_mutex_unlock(&g_pc_dedup_mutex);
}

/* Returns 1 if this exact (slot, value) pair has already been reported. */
static int pc_dedup_seen(uint64_t idx, uint64_t got)
{
    /* mix64() because the slot index and the check field are both far from
     * uniform in their low bits -- same reason as for the window starts. */
    size_t h = (size_t)(mix64(idx ^ (got * 0x9E3779B97F4A7C15ULL))
                        % PC_DEDUP_SLOTS);
    int seen;

    pthread_mutex_lock(&g_pc_dedup_mutex);
    seen = g_pc_dedup[h].used && g_pc_dedup[h].idx == idx
                              && g_pc_dedup[h].got == got;
    if (!seen) {
        g_pc_dedup[h].idx  = idx;
        g_pc_dedup[h].got  = got;
        g_pc_dedup[h].used = 1;
    }
    pthread_mutex_unlock(&g_pc_dedup_mutex);
    return seen;
}

typedef struct {
    int      is_producer;
    int      thread_id;
    int      cpu_id;      /* v5.14: its own logical CPU, see pc_worker() */
    uint64_t errors;
    uint64_t seed;
    struct timespec deadline;
} PCThreadArg;

static void *pc_worker(void *arg)
{
    /* C-11: deliberately WITHOUT an additional mid-loop deadline check inside
     * the for loops below. Unlike in the other tests, the loop length here
     * does NOT depend on ctx->size/RAM% but on ns = g_pc_nslots, the 2x L3
     * arena (see test_prodcons(); 3.1 million slots on a 96 MiB L3). A full
     * traversal takes 54-56 ms there (measured 15.11.2026), so the overshoot
     * risk (double-digit seconds with AddrBitReverse/RMWStorm on a large chunk)
     * does not exist here in the first place. The deadline is already
     * enforced by the driver test_prodcons() via a 50ms poll (g_pc_running),
     * which limits the maximum overshoot to one slot traversal + 50ms -
     * uncritical (all threads were done 0.03 s after the stop signal). */
    PCThreadArg *a = (PCThreadArg *)arg;
    uint64_t err   = 0;
    /* v0.7.3: a global key instead of one derived per thread -- see the
     * rationale at pc_payload(). */
    uint64_t key   = g_pc_key;
    size_t   ns    = g_pc_nslots;

    /* v5.14 (bugfix): these threads are created from framework thread 0,
     * which has already been pinned to CPU 0 in thread_worker(). On Linux
     * they inherit its mask -- ALL producers and consumers therefore ran on
     * the single logical CPU 0. The entire coherency traffic thus ran within
     * a single core over its L1/L2 and never touched the Infinity Fabric,
     * even though ProdCons is declared precisely as an FCLK/fabric test.
     * Every worker therefore sets its mask explicitly itself -- that
     * overrides the inherited mask. */
    if (a->cpu_id >= 0)
        ram_set_thread_affinity(a->cpu_id);

    /* v0.7.3: staggered start offset. Previously all consumers started
     * synchronously at slot 0 and swept the arena in lockstep -- the first
     * consumer pulled the line into the shared L3 and the other seven found
     * it there. Measured, 93.7% of all fills came from L2/L3 and only 6.3%
     * from DRAM, even though ProdCons is declared as a fabric test (on a
     * 1-CCD CPU the L3 is the shared CCX cache, and coherency traffic inside
     * it never touches the fabric). With offset start points the threads work
     * on different regions of the arena. */
    size_t start = ns ? (size_t)(((uint64_t)a->thread_id * 2654435761ULL) % ns) : 0;

    if (a->is_producer) {
        uint64_t seq = 1;
        while (!g_stop && g_pc_running) {
            size_t i = start;
            for (size_t j = 0; j < ns && !g_stop; j++) {
                /* Pre-check: verify the value about to be overwritten (see
                 * pc_expect() above), then write the self-validating value
                 * (see pc_payload()). */
                uint64_t old = *(volatile uint64_t *)&g_pc_slots[i].seq;
                uint64_t oexp = pc_expect(old, (uint64_t)i, key);
                if (old != oexp && !pc_dedup_seen((uint64_t)i, old)) {
                    pc_log_error(a->thread_id, "ProdCons", (uint64_t)i, old, key);
                    err++;
                }
                g_pc_slots[i].seq = pc_payload(seq, (uint64_t)i, key);
                /* CLFLUSH is already ordered with respect to preceding writes
                 * to THE SAME cache line -- the _mm_sfence() that used to be
                 * here after EVERY flush was not needed for that and
                 * throttled the producer to one fence per 64-byte line (no
                 * requests in flight). A single fence at the end of the
                 * traversal is enough. */
                _mm_clflush(&g_pc_slots[i]);
                i += g_pc_stride; if (i >= ns) i -= ns;
            }
            _mm_sfence();
            /* A slot is a full cache line: the store dirties 64 bytes, the
             * CLFLUSH writes 64 bytes back. Previously only 8 bytes per slot
             * were booked here -- 8x too few. */
            __atomic_fetch_add(&g_bytes_done,
                               (uint64_t)ns * sizeof(ProdConsSlot),
                               __ATOMIC_RELAXED);
            seq++;
        }
    } else {
        /* Consumer: verify every slot against its own check field. No
         * waiting for the first producer traversal and no skipping of zero
         * values needed any more: test_prodcons() pre-fills the arena with
         * valid seq=0 payloads before the start. That makes EVERY value read
         * checkable -- a cell permanently stuck at 0 (previously skipped
         * silently via `continue`) now stands out as well. */
        while (!g_stop && g_pc_running) {
            size_t i = start;
            for (size_t j = 0; j < ns && !g_stop; j++) {
                uint64_t got = *(volatile uint64_t *)&g_pc_slots[i].seq;
                uint64_t exp = pc_expect(got, (uint64_t)i, key);
                if (got != exp && !pc_dedup_seen((uint64_t)i, got)) {
                    /* exp is RECONSTRUCTED from the word read (see
                     * pc_payload()); pc_log_error() logs the exact value
                     * where it can be pinned down, otherwise this one,
                     * marked `exp~=`. */
                    pc_log_error(a->thread_id, "ProdCons", (uint64_t)i, got, key);
                    err++;
                }
                i += g_pc_stride; if (i >= ns) i -= ns;
            }
            __atomic_fetch_add(&g_bytes_done,
                               (uint64_t)ns * sizeof(ProdConsSlot),
                               __ATOMIC_RELAXED);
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

    /* v0.7.3: the arena is tied to the L3 instead of a fixed 4 MiB. The old
     * 64K slots (4 MiB) were 1/24 of the 96 MiB L3 on an X3D CPU -- the
     * complete arena stayed cache-resident permanently, and the consumers
     * almost always hit the L3 instead of DRAM (measured: only 6.3% of the
     * fills from DRAM). At 2x L3 it no longer fits structurally. Falls back
     * to the previous 4 MiB if the L3 size cannot be determined.
     *
     * The arena now lives IN the main buffer instead of in its own block
     * (see g_buf): while ProdCons runs, all other framework threads return
     * immediately, so the buffer is exclusively available. Saves a 192 MiB
     * extra allocation next to a buffer that already holds ~90% of the free
     * RAM. */
    size_t l3     = ram_get_l3_cache_bytes();
    size_t arena  = (l3 > 0) ? (2 * l3) : (4UL * 1024 * 1024);
    if (!g_buf || g_bufsize < sizeof(ProdConsSlot) * 1024) {
        ctx->errors += err; return err;
    }
    if (arena > g_bufsize) arena = g_bufsize;
    size_t nslots = arena / sizeof(ProdConsSlot);
    if (nslots < 1024) nslots = 1024;

    ProdConsSlot *slots = (ProdConsSlot *)g_buf;

    /* Pre-fill with valid seq=0 payloads instead of zeros: this makes every
     * slot verifiable from the first consumer read on, without having to
     * wait for the first producer traversal or skip zero values (see
     * pc_worker()). */
    g_pc_key = ctx->seed ^ 0xCAFEBABE00000000ULL;
    /* Fresh de-duplication table per pass (see pc_dedup_seen()). */
    pc_dedup_reset();
    for (size_t i = 0; i < nslots; i++) {
        memset(&slots[i], 0, sizeof(ProdConsSlot));
        slots[i].seq = pc_payload(0, (uint64_t)i, g_pc_key);
    }
    flush_buffer((const uint8_t *)slots, nslots * sizeof(ProdConsSlot));

    /* Choose the step size: the first prime from the list that is coprime to
     * nslots. Only then does a traversal over nslots steps hit every slot
     * exactly once (a cyclic group) -- with a common divisor part of the
     * arena would stay untouched per traversal. Fallback 1 (sequential) if,
     * against expectation, none fits. */
    {
        static const size_t cand[] = { 521, 1031, 2053, 4099, 8209 };
        g_pc_stride = 1;
        for (size_t c = 0; c < sizeof(cand)/sizeof(cand[0]); c++) {
            size_t a = cand[c], b = nslots;
            while (b) { size_t t = a % b; a = b; b = t; } /* gcd */
            if (a == 1 && cand[c] < nslots) { g_pc_stride = cand[c]; break; }
        }
    }

    g_pc_slots   = slots;
    g_pc_nslots  = nslots;
    g_pc_running = 1;

    /* Producer/consumer alternating over the topology-aware order */
    int ncpus    = ram_get_ncpus();
    int npc      = (ncpus < 2) ? 2 : ncpus;
    int nproducers = 0, nconsumers = 0;

    int         *cpu_order = (int *)calloc((size_t)npc, sizeof(int));
    PCThreadArg *args      = calloc(npc, sizeof(PCThreadArg));
    pthread_t   *tids      = calloc(npc, sizeof(pthread_t));
    if (!args || !tids || !cpu_order) {
        /* slots is g_buf, not an allocation of its own -- never free it. */
        free(args); free(tids); free(cpu_order);
        g_pc_running = 0;
        g_pc_slots   = NULL;
        g_pc_nslots  = 0;
        return err;
    }
    int norder = ram_build_cpu_order(cpu_order, npc);

    for (int i = 0; i < npc; i++) {
        /* v5.14: roles ALTERNATING over cpu_order[] instead of over the raw
         * CPU numbers. cpu_order[] is built so that consecutive entries lie
         * on different physical cores (see ram_build_cpu_order()) -- this
         * guarantees producer and consumer never sit on the same SMT pair,
         * regardless of how the OS or BIOS numbers the logical processors.
         * Alternating over the raw numbers, by contrast, would only be right
         * on Linux and exactly wrong on Windows (per-core numbering, LP 0/1 =
         * core 0): there producer and consumer would end up pairwise on the
         * same core and the coherency traffic would be resolved in the shared
         * L1/L2 instead of running over the fabric.
         * On multi-CCD CPUs the order additionally spreads across the CCD
         * boundary. */
        args[i].is_producer = (i % 2 == 0) ? 1 : 0;
        if (args[i].is_producer) nproducers++; else nconsumers++;
        args[i].thread_id   = i;
        args[i].cpu_id      = (norder > 0) ? cpu_order[i % norder]
                                          : ram_cpu_id_at(i);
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

    /* no free(slots) any more -- the arena lives in the main buffer (see above) */
    free(args);
    free(tids);
    free(cpu_order);
    g_pc_slots  = NULL;
    g_pc_nslots = 0;

    ctx->errors += err;
    (void)nproducers;
    (void)nconsumers;
    return err;
}

/* --- CCDCross (v0.8.1) -----------------------------------------------------
 * Coherency traffic that MUST cross the CCD boundary.
 *
 * Distinction from ProdCons: that one distributes producers and consumers
 * alternately over ram_build_cpu_order(). That only guarantees different
 * physical CORES. On a single-CCD CPU both roles therefore lie in the same
 * CCX and the shared L3 resolves a large part of the traffic without it ever
 * touching the fabric -- for ProdCons that is measured and documented
 * (v0.7.3: 93.7% of the fills from L2/L3). On a two-CCD CPU cpu_order() does
 * spread across both CCDs, but unsystematically: about half of the
 * producer/consumer pairs still end up within the same CCD.
 *
 * Here the roles are assigned strictly by L3 DOMAIN instead: all producers
 * sit in domain 0 and the other even-numbered ones, all consumers in domain 1
 * and the other odd-numbered ones. That leaves no shared L3 in which a line
 * could land -- every single transfer inevitably runs over IOD and Infinity
 * Fabric. That is the longest coherency path the hardware offers.
 *
 * It is NOT a fabric-only test: the producer flushes every slot right after
 * the store, so each dirty line is written back to DRAM and a consumer that
 * comes later reads it from there (UMC counters with emulated L3 domains:
 * 61 % bus, the same as ProdCons). A DRAM error can therefore show up here
 * as well, see the entry in DIAGNOSIS[].
 *
 * On single-domain CPUs (9800X3D, 5800X3D, 8700F) the test is structurally
 * impossible and reports SKIP via ccdcross_avail() before threads start --
 * it does NOT silently degenerate into ProdCons there, otherwise the result
 * table would carry a test that checked something different from what its
 * name says.
 *
 * The payload and checksum scheme are shared with ProdCons
 * (pc_payload()/pc_check32()): several producers write the same slot
 * concurrently, so a consumer cannot know the current seq state. The value
 * therefore carries its checksum itself -- the detailed rationale is at
 * pc_payload().
 * ---------------------------------------------------------------------- */
static ProdConsSlot *g_cc_slots   = NULL;
static size_t        g_cc_nslots  = 0;
static volatile int  g_cc_running = 0;
static uint64_t      g_cc_key     = 0;
static size_t        g_cc_stride  = 1;

/* Availability check (see TestAvailFn). Runs in the main thread before the
 * threads start, not in the test itself -- rationale there. */
static const char *ccdcross_avail(void)
{
    /* RamL3Map is ~16 KiB, hence not on the stack. The call is made
     * exclusively from the driver thread, so static is uncritical here. */
    static RamL3Map map;
    int nd = ram_build_l3_map(&map);
    if (nd <= 0) return "CPU topology unavailable";
    if (nd < 2)  return "single L3 domain - no CCD boundary to cross";
    return NULL;
}

typedef struct {
    int      is_producer;
    int      thread_id;
    int      cpu_id;
    int      domain;
    uint64_t errors;
    struct timespec deadline;
} CCThreadArg;

static void *cc_worker(void *arg)
{
    CCThreadArg *a   = (CCThreadArg *)arg;
    uint64_t     err = 0;
    uint64_t     key = g_cc_key;
    size_t       ns  = g_cc_nslots;

    /* Mandatory as in pc_worker(): otherwise these threads inherit the
     * single-CPU mask of framework thread 0 and would all run on CPU 0 --
     * then there would be no CCD boundary left to cross and the test would
     * measure nothing. */
    if (a->cpu_id >= 0)
        ram_set_thread_affinity(a->cpu_id);

    /* Staggered start offset as in ProdCons: if all consumers run in
     * lockstep, the first one pulls the line into its L3 and the remaining
     * consumers of THE SAME domain find it there instead of fetching it
     * individually over the fabric. */
    size_t start = ns ? (size_t)(((uint64_t)a->thread_id * 2654435761ULL) % ns) : 0;

    if (a->is_producer) {
        uint64_t seq = 1;
        while (!g_stop && g_cc_running) {
            size_t i = start;
            for (size_t j = 0; j < ns && !g_stop; j++) {
                /* Producer pre-check as in pc_worker() (rationale at
                 * pc_expect()). */
                uint64_t old = *(volatile uint64_t *)&g_cc_slots[i].seq;
                uint64_t oexp = pc_expect(old, (uint64_t)i, key);
                if (old != oexp && !pc_dedup_seen((uint64_t)i, old)) {
                    pc_log_error(a->thread_id, "CCDCross", (uint64_t)i, old, key);
                    err++;
                }
                g_cc_slots[i].seq = pc_payload(seq, (uint64_t)i, key);
                _mm_clflush(&g_cc_slots[i]);
                i += g_cc_stride; if (i >= ns) i -= ns;
            }
            _mm_sfence();
            __atomic_fetch_add(&g_bytes_done,
                               (uint64_t)ns * sizeof(ProdConsSlot),
                               __ATOMIC_RELAXED);
            seq++;
        }
    } else {
        while (!g_stop && g_cc_running) {
            size_t i = start;
            for (size_t j = 0; j < ns && !g_stop; j++) {
                uint64_t got = *(volatile uint64_t *)&g_cc_slots[i].seq;
                uint64_t exp = pc_expect(got, (uint64_t)i, key);
                /* De-duplication shared with ProdCons (see pc_dedup_seen());
                 * the tests run one after another, test_ccdcross() resets
                 * the table per pass. */
                if (got != exp && !pc_dedup_seen((uint64_t)i, got)) {
                    pc_log_error(a->thread_id, "CCDCross", (uint64_t)i, got, key);
                    err++;
                }
                i += g_cc_stride; if (i >= ns) i -= ns;
            }
            __atomic_fetch_add(&g_bytes_done,
                               (uint64_t)ns * sizeof(ProdConsSlot),
                               __ATOMIC_RELAXED);
        }
    }
    a->errors = err;
    return NULL;
}

static uint64_t test_ccdcross(ThreadCtx *ctx)
{
    /* Like ProdCons: only thread 0 drives the test, it brings its own thread
     * distribution. The other framework threads return immediately, so the
     * main buffer is exclusively available. */
    if (ctx->thread_id != 0) return 0;

    uint64_t err = 0;

    RamL3Map *map = (RamL3Map *)malloc(sizeof(RamL3Map));
    if (!map) return 0;
    if (ram_build_l3_map(map) < 2) {   /* ccdcross_avail() should already have
                                        * caught this -- checked twice so
                                        * that a future call without the
                                        * avail() path does not have the test
                                        * work on a single domain */
        free(map);
        return 0;
    }

    /* The arena is tied to the L3 and lives IN the main buffer, as in
     * ProdCons. On a multi-CCD CPU ram_get_l3_cache_bytes() reports the L3 of
     * ONE domain; 2x that is still enough here, since the arena is used
     * jointly by both domains and must not reside completely in either. */
    size_t l3 = ram_get_l3_cache_bytes();
    size_t arena = (l3 > 0) ? l3 * 2 : (4UL * 1024 * 1024);
    if (!g_buf || g_bufsize < sizeof(ProdConsSlot) * 1024) {
        free(map);
        return 0;
    }
    if (arena > g_bufsize) arena = g_bufsize;
    size_t nslots = arena / sizeof(ProdConsSlot);
    if (nslots < 1024) nslots = 1024;

    ProdConsSlot *slots = (ProdConsSlot *)g_buf;
    g_cc_key = ctx->seed ^ 0x5CD0C0DE5CD0C0DEULL;
    /* Fresh de-duplication table per pass, as in ProdCons. */
    pc_dedup_reset();

    /* Pre-fill the arena so that EVERY value read is checkable from the
     * start (see the rationale at pc_worker()). */
    for (size_t i = 0; i < nslots; i++)
        slots[i].seq = pc_payload(0, (uint64_t)i, g_cc_key);
    flush_buffer((const uint8_t *)slots, nslots * sizeof(ProdConsSlot));

    /* The step size is coprime to nslots, otherwise part of the arena stays
     * untouched per traversal -- identical to ProdCons, where it is
     * explained in more detail. */
    {
        static const size_t cand[] = { 521, 1031, 2053, 4099, 8209 };
        g_cc_stride = 1;
        for (size_t c = 0; c < sizeof(cand)/sizeof(cand[0]); c++) {
            size_t a = cand[c], b = nslots;
            while (b) { size_t t = a % b; a = b; b = t; }
            if (a == 1 && cand[c] < nslots) { g_cc_stride = cand[c]; break; }
        }
    }

    g_cc_slots   = slots;
    g_cc_nslots  = nslots;
    g_cc_running = 1;

    /* Roles strictly by L3 domain: even-numbered domains produce,
     * odd-numbered ones consume. No alternating over CPU numbers -- that
     * would be ProdCons again. */
    int nthreads = 0;
    for (int d = 0; d < map->ndomains; d++) nthreads += map->n[d];
    if (nthreads < 2) { free(map); g_cc_running = 0; return 0; }

    CCThreadArg *args = (CCThreadArg *)calloc((size_t)nthreads, sizeof(CCThreadArg));
    pthread_t   *tids = (pthread_t *)calloc((size_t)nthreads, sizeof(pthread_t));
    if (!args || !tids) {
        free(args); free(tids); free(map);
        g_cc_running = 0;
        return 0;
    }

    int t = 0;
    for (int d = 0; d < map->ndomains; d++) {
        for (int k = 0; k < map->n[d] && t < nthreads; k++) {
            args[t].is_producer = ((d & 1) == 0);
            args[t].thread_id   = t;
            args[t].cpu_id      = map->lp[d][k];
            args[t].domain      = d;
            args[t].errors      = 0;
            args[t].deadline    = ctx->deadline;
            pthread_create(&tids[t], NULL, cc_worker, &args[t]);
            t++;
        }
    }

    while (!g_stop && !deadline_passed(&ctx->deadline))
        usleep(50000);

    g_cc_running = 0;
    _mm_mfence();

    for (int i = 0; i < t; i++) {
        pthread_join(tids[i], NULL);
        err += args[i].errors;
    }

    __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);

    free(args);
    free(tids);
    free(map);
    g_cc_slots  = NULL;
    g_cc_nslots = 0;

    ctx->errors += err;
    return err;
}


/* Global, lazily initialized shared buffer for SharedChain (see the detailed
 * rationale in the comment at test_sharedchain below). The size is tied to
 * the L3, independent of the per-thread buffer size.
 *
 * v0.7.3 -- two changes, neither to be reverted:
 *
 * 1. NO malloc'ed perm[] array any more. Previously there was an equally
 *    large size_t array next to the 128 MiB buffer, held for the whole
 *    process runtime AND read in the hot loop -- exactly the allocation
 *    pattern that triggered the reclaim livelock freeze in DependentChain/PointerChase
 *    (per thread there, only once here, hence defused but unnecessary).
 *    The chain build needs exclusively the FORWARD permutation
 *    (buf[F(k)] = F(k+1) ^ key) and the walk likewise only F(step+1) -- an
 *    inverse is needed nowhere. feistel_permute() therefore fits 1:1 and
 *    replaces the array outright, as in DependentChain/PointerChase since v0.5.10.
 *
 * 2. Size = 4x L3 instead of a fixed 128 MiB. On an X3D CPU (96 MiB L3) the
 *    old 128 MiB were only 1.33x L3 -- and because ALL threads chase the same
 *    chain, they kept the working set hot for each other. Measured, 89% of
 *    all fills came from L2/L3 and only 10.8% from DRAM, even though SharedChain
 *    is declared as a fabric test. The net memory requirement stays almost
 *    the same despite the larger buffer, since the perm[] array (point 1) is
 *    gone. */
static uint64_t        *g_sharedchain_shared = NULL;
static size_t             g_sharedchain_words = 0;
static uint64_t           g_sharedchain_key   = 0;
static int                g_sharedchain_hbits = 0;
static pthread_mutex_t    g_sharedchain_mutex = PTHREAD_MUTEX_INITIALIZER;

#define SHAREDCHAIN_FALLBACK_WORDS (16UL * 1024 * 1024) /* 128 MiB if L3 unknown */
#define SHAREDCHAIN_MAX_WORDS      (64UL * 1024 * 1024) /* 512 MiB Obergrenze         */

static int sharedchain_ensure_shared(void)
{
    if (__atomic_load_n(&g_sharedchain_shared, __ATOMIC_ACQUIRE)) return 1;

    pthread_mutex_lock(&g_sharedchain_mutex);
    if (!g_sharedchain_shared) {
        size_t l3 = ram_get_l3_cache_bytes();
        size_t wn = (l3 > 0) ? (4 * l3 / sizeof(uint64_t))
                             : SHAREDCHAIN_FALLBACK_WORDS;
        if (wn > SHAREDCHAIN_MAX_WORDS) wn = SHAREDCHAIN_MAX_WORDS;

        /* v0.11.4: page aligned (was CACHE_LINE): the logged offset is
         * relative to this buffer, and only page alignment keeps address
         * bits 8/9 of the DQ analysis valid. aligned_alloc() wants the
         * size as a multiple of the alignment. */
        size_t    bytes = (wn * sizeof(uint64_t) + PAGE_BYTES - 1)
                        & ~((size_t)PAGE_BYTES - 1);
        uint64_t *buf   = ram_aligned_alloc(PAGE_BYTES, bytes);

        if (buf) {
            /* A fixed, non-thread-specific key: the chain has to be known
             * identically for ALL threads (see the rationale below for why
             * the pattern is never written again after the setup). */
            uint64_t key   = 0xFAB01234FAB05678ULL;
            uint64_t pkey  = 0x5EED5EED5EED5EEDULL;
            int      hbits = feistel_half_bits_for((uint64_t)wn);

            /* buf[F(k)] = F(k+1) ^ key -- F is bijective over [0, wn), so
             * the chain runs through all words exactly once. */
            uint64_t cur = feistel_permute(0, pkey, hbits, (uint64_t)wn);
            for (size_t k = 0; k < wn; k++) {
                uint64_t next = feistel_permute((uint64_t)((k + 1) % wn),
                                                pkey, hbits, (uint64_t)wn);
                buf[cur] = next ^ key;
                cur = next;
            }
            flush_buffer((uint8_t *)buf, wn * sizeof(uint64_t));

            g_sharedchain_key   = key;
            g_sharedchain_hbits = hbits;
            g_sharedchain_words = wn;
            __atomic_store_n(&g_sharedchain_shared, buf, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&g_sharedchain_mutex);

    return g_sharedchain_shared != NULL;
}

/* --- SharedChain -----------------------------------------------------------
 * Dependent fabric chains: all threads access the same address space at the
 * same time, and every access depends on the result of the previous one.
 * Unlike DependentChain (DRAM latency), the stress here is on the fabric path:
 * many parallel dependent transfers from different threads that all have to
 * go over the same CCD<->IOD path.
 * With an FCLK marginal: retry cascades because every faulty transfer blocks
 * the next one - the error correction can no longer keep up.
 *
 * BUGFIX v5.0: `shared = p` was previously only an alias for ctx->buf -- the
 * DISJOINT chunk of the respective calling thread (see main():
 * ctxs[t].buf = buf + t*chunk). The comment "all threads share the start of
 * the buffer" was not true: there was never any real cross-thread sharing,
 * the test was effectively just DependentChain with a fixed instead of a moving
 * window -- the actual point of SharedChain (cross-thread fabric conflict on top
 * of the latency chain) was missing entirely.
 *
 * Fix: a genuinely global, lazily allocated shared buffer (see
 * sharedchain_ensure_shared() below), independent of ctx->buf.
 *
 * IMPORTANT - deliberately READ-ONLY after the one-off setup: the
 * permutation and the expected chain are generated ONCE globally (a fixed
 * seed, not per thread) and never written again afterwards. The obvious
 * approach ("every thread writes into the shared region with its own key")
 * was deliberately rejected: that is exactly the race bug pattern FalseShare
 * had before the fix in 2.17/2.18 -- several threads overwrite each other,
 * the reading thread sees foreign values and wrongly reports them as memory
 * errors (false positives instead of real findings).
 * Instead all threads chase the same immutable chain at the same time --
 * that produces real simultaneous cross-core read pressure on the same cache
 * lines (the actual fabric stress mechanism), without any risk of competing
 * writes. A spontaneous bit flip in the chain (e.g. from the fabric load
 * itself) is still detected, since all threads verify against the same
 * firmly known expected chain.
 * Trade-off: the pattern is fixed for the complete process runtime instead of
 * regenerated per iteration (reliability before pattern freshness -- by
 * explicit request, hardness/robustness has priority). ctx->buf/ctx->size
 * stay unused for this test (the buffer is exclusively the global shared
 * region, not part of the per-thread coverage).
 * ---------------------------------------------------------------- */
static uint64_t test_sharedchain(ThreadCtx *ctx)
{
    uint64_t err = 0;

    if (!sharedchain_ensure_shared()) { ctx->errors += err; return err; }

    uint64_t *shared = g_sharedchain_shared;
    size_t    wn     = g_sharedchain_words;
    uint64_t  key    = g_sharedchain_key;
    int       hbits  = g_sharedchain_hbits;
    /* v0.7.3: the same permutation key as during the build in
     * sharedchain_ensure_shared() -- the chain has to be reproduced identically,
     * otherwise the verification fails across the board. */
    const uint64_t pkey = 0x5EED5EED5EED5EEDULL;

    /* v0.7.3: a separate entry point per thread. Previously EVERY thread
     * started at F(0) and then ran exactly the same address sequence -- the
     * threads ran in lockstep, the first one pulled every line into the cache
     * and the other 15 found it there. Effectively 16 threads produced only
     * the miss load of a single one. With an offset start they work on
     * different sections of the chain. The chain itself stays unchanged
     * (read-only, identical for all threads) -- only where a thread enters
     * changes, not what it verifies. */
    int    nthr  = (g_nthreads > 0) ? g_nthreads : 1;
    size_t step0 = (size_t)(((uint64_t)ctx->thread_id * (uint64_t)wn)
                            / (uint64_t)nthr);

    do {
        size_t pos = (size_t)feistel_permute((uint64_t)step0, pkey, hbits,
                                             (uint64_t)wn);
        uint64_t bytes_iter = 0; /* only for the C-11 deadline exit; the
                                   * regular end path (also on an early break
                                   * due to an error) still books the full wn
                                   * as before. */
        for (size_t step = 0; step < wn && !g_stop; step++) {
            /* C-11: mid-loop deadline check, masked (0xFFFF) - wn depends on
             * the L3 size (see sharedchain_ensure_shared()), not on
             * ctx->size/RAM%. */
            if ((step & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto sharedchain_done;
            }
            size_t   expected = (size_t)feistel_permute(
                                    (uint64_t)((step0 + step + 1) % wn),
                                    pkey, hbits, (uint64_t)wn);
            uint64_t raw      = *(volatile uint64_t *)(shared + pos);
            size_t   actual   = (size_t)(raw ^ key);

            if (actual != expected) {
                log_error(ctx->thread_id, "SharedChain",
                          (uint64_t)pos * 8,
                          (uint64_t)expected ^ key, raw,
                          (const volatile uint64_t *)(shared + pos));
                err++;
                break;
            }
            pos = actual;
            bytes_iter += sizeof(uint64_t);
        }

        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, (uint64_t)wn * sizeof(uint64_t), __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
sharedchain_done:;

    ctx->errors += err;
    return err;
}

/* --- BidirectFabric -------------------------------------------------------------
 * Simultaneous LLC thrash + IMC write flood.
 * Two halves of the threads work at the same time:
 * - LLC eviction half: reads randomly through the entire buffer, exceeds the
 *   LLC capacity -> forces evictions CCD->IOD (fabric)
 * - Write flood half: writes NT stores -> forces IMC writes IOD->DRAM
 * Both directions on the fabric at once -> maximum bidirectional fabric
 * stress. With verification that the data is still correct after the storm.
 * ---------------------------------------------------------------------- */
static uint64_t test_bidirectfabric(ThreadCtx *ctx)
{
    uint64_t *p   = (uint64_t *)ctx->buf;
    size_t    n   = ctx->size / sizeof(uint64_t);
    uint64_t  err = 0, iter = 0;

    int is_writer = (ctx->thread_id % 2 == 0);

    do {
        uint64_t seed = ctx->seed ^ (iter * 0x11C7000000000000ULL)
                                  ^ ((uint64_t)ctx->thread_id << 36);
        uint64_t key  = seed ^ 0xC0DEDEAD00000000ULL;
        uint64_t bytes_iter = 0;
        size_t i;

        if (is_writer) {
            /* Writer: NT-store flood through entire buffer */
            uint64_t s = seed;
            for (i = 0; i < n; i++) {
                /* C-11: mid-loop deadline check, masked (0xFFFF). */
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto bidirectfabric_done;
                }
                uint64_t val = xorshift64(&s) ^ key;
                _mm_stream_si64((long long*)(p + i), (long long)val);
                bytes_iter += sizeof(uint64_t);
            }
            _mm_sfence();
            _mm_mfence();

            /* Verify after flood */
            s = seed;
            for (i = 0; i < n && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto bidirectfabric_done;
                }
                uint64_t exp = xorshift64(&s) ^ key;
                uint64_t got = *(volatile uint64_t *)(p + i);
                if (got != exp) {
                    log_error(ctx->thread_id, "BidirectFabric",
                              (uint64_t)i * 8, exp, got,
                              (const volatile uint64_t *)(p + i));
                    err++;
                }
                bytes_iter += sizeof(uint64_t);
            }
        } else {
            /* Reader: random reads across entire buffer to thrash LLC.
             * Use LCG for speed - we want maximum cache-miss rate.
             *
             * v0.7.3: the reader half previously verified NOTHING AT ALL --
             * the values read went into a `checksum` that was thrown away via
             * `(void)checksum`. Half of all threads therefore contributed
             * zero error detection, and their chunk stayed completely
             * unchecked during this test. Fixed via an address-derived
             * pattern (as in FabricFlood): the expected value follows from the
             * index in O(1), so without extra memory and without changing the
             * access pattern. */
            uint64_t rng = seed ^ 0xDEAD000000000000ULL;

            /* Phase 1: write the address-derived pattern and evict it from the
             * cache, so that the random reads afterwards are real DRAM
             * accesses and do not see the cache contents just written. */
            for (i = 0; i < n; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto bidirectfabric_done;
                }
                p[i] = (uint64_t)i ^ key;
                bytes_iter += sizeof(uint64_t);
            }
            flush_buffer(ctx->buf, ctx->size);

            /* Phase 2: random reads WITH verification */
            for (i = 0; i < n && !g_stop; i++) {
                if ((i & 0xFFFF) == 0 && ctx->use_deadline &&
                    deadline_passed(&ctx->deadline)) {
                    __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                    goto bidirectfabric_done;
                }
                rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                size_t idx = (size_t)(rng >> 33) % n;
                uint64_t exp = (uint64_t)idx ^ key;
                uint64_t got = *(volatile uint64_t *)(p + idx);
                if (got != exp) {
                    log_error(ctx->thread_id, "BidirectFabric",
                              (uint64_t)idx * 8, exp, got,
                              (const volatile uint64_t *)(p + idx));
                    err++;
                }
                bytes_iter += sizeof(uint64_t);
            }
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        /* Writer: NT write + verify read = 2x ctx->size. Reader: n random
         * 8-byte reads through the entire buffer = 1x ctx->size. */
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
bidirectfabric_done:;

    ctx->errors += err;
    return err;
}

/* --- FalseShare ----------------------------------------------------------
 * False sharing storm with verification - a redesign without a global
 * barrier.
 *
 * Old version (removed): a global shared buffer + a pthread_barrier with a
 * participant count of get_nprocs(). Bug: get_nprocs() (the logical CPUs of
 * the system) does NOT have to match the actual number of parallel worker
 * threads (which depends on -t). On a mismatch, threads never leave the
 * barrier in sync with each other -> timing races between write and read
 * accesses to the same arena region -> false positives that are not real RAM
 * errors. Demonstrably reproduced on a system that had been running stable at
 * FCLK 2167 MHz for over a year.
 *
 * Second attempt (the v0.7.0 state, likewise removed): every thread hammered
 * the head and tail zone of ITS OWN region ctx->buf/ctx->size and relied on
 * the boundary between two thread regions falling in the middle of a 64-byte
 * line ("because chunk is usually not a multiple of CACHE_LINE"). That
 * assumption is DEMONSTRABLY ALWAYS FALSE for power-of-two thread counts:
 * bufsize is rounded to a multiple of 2 MiB in main(), so chunk =
 * bufsize/nthreads is without exception a multiple of 64 bytes at 8, 16 or 32
 * threads (computed over 20000 possible buffer sizes: 0 of them unaligned).
 * On 9800X3D, 5800X3D, 8700F and 9950X3D there was therefore NEVER any false
 * sharing, only on 12-/24-thread CPUs. The measurement confirmed it: 179.8
 * billion stores produced all of 458 million fills (1 fill per 392 stores) --
 * the storm phase lay 100% in L1 in M state, was invalidated by nobody and at
 * ~260 GB/s simply delivered L1 write bandwidth. Neither a MESI cascade nor
 * fabric load.
 *
 * CURRENT APPROACH -- establish the sharing explicitly instead of hoping for
 * it: a shared arena in the main buffer (see g_buf) in which every thread
 * owns a fixed "lane": the thread with topology position pos writes
 * exclusively the 8-byte word no. (pos % 8) of EVERY cache line of its group.
 * Eight threads therefore share the same lines and invalidate each other on
 * every store -- real false sharing by construction, independent of buffer
 * size and thread count.
 *
 * The race freedom of the 2.17/2.18 redesign is fully preserved in the
 * process: every single BYTE still belongs to exactly one thread. No thread
 * ever reads or writes a foreign word, the verification is deterministic per
 * thread and needs neither a barrier nor a mutex -- exactly the property for
 * which the barrier version was rejected.
 *
 * The position is determined via ram_build_cpu_order() instead of the raw CPU
 * number: only that way are the eight threads of a group guaranteed to sit on
 * eight DIFFERENT physical cores (on multi-CCD CPUs additionally spread
 * across the CCD boundary, where the invalidation then really crosses the
 * fabric). Alternating over raw CPU numbers would, as in ProdCons, only be
 * right on exactly one platform -- see the rationale there.
 *
 * Block-wise hammering (SHARE_BLOCK_BYTES) instead of a single sweep over the
 * whole arena: within a block the actual MESI ping-pong cascade arises (the
 * block is small enough to stay in the L3 but larger than the private L2),
 * while the block change over an arena > L3 additionally forces real
 * DRAM/fabric traffic. So both mechanisms at the same time, as claimed in the
 * test table for the three hardest FCLK tests.
 *
 * The value written deliberately does NOT depend on the round number: every
 * round writes the same value again. For the invalidation that is equivalent
 * (every store needs the line exclusively, regardless of whether the content
 * changes), but it makes the verification independent of how many rounds a
 * block managed before the deadline exit.
 *
 * Measured on a single-CCD CPU (review of tests 10-14, 15.11.2026, 9800X3D,
 * 16 threads, UMC counters): the threads of a group run apart after the
 * first iteration -- thread 0 was alone in its block 57 % of the time, on
 * average 1.6 of 8 threads shared a block, and sharing costs only 16 % per
 * store. At the bus it is a DRAM test: 421 million reads and 229 million
 * writes per second (bus 44 %) on the same fixed arena at the start of the
 * buffer (192 MiB here), every line of it written back to DRAM ~73 times a
 * second -- about 25x RandomData. No other test rewrites the same cells
 * that often. Nothing is measured for multi-CCD CPUs.
 * ---------------------------------------------------------------------- */

#define SHARE_LANES          8      /* 8-byte words per 64-byte cache line       */
#define SHARE_BLOCK_BYTES    (2UL * 1024 * 1024) /* hot block per ping-pong phase */
#define SHARE_ROUNDS         16     /* storm rounds per block                    */

/* The value thread `lane` writes in line `line`. A pure function of lane and
 * line index (see the comment above: deliberately round-independent). */
static inline uint64_t share_word(uint64_t seed, size_t line, size_t lane)
{
    uint64_t x = seed ^ ((uint64_t)line * 0x9E3779B97F4A7C15ULL) ^ (lane << 3);
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    return x;
}

static uint64_t test_falseshare(ThreadCtx *ctx)
{
    uint64_t err = 0, iter = 0;

    if (!g_buf || g_bufsize < SHARE_BLOCK_BYTES * 2) return 0;

    int nthreads = (g_nthreads > 0) ? g_nthreads : 1;

    /* Determine the topology position of this thread (see the comment above:
     * NOT via the raw CPU number). Falls back to thread_id if the topology
     * cannot be determined.
     *
     * The rank IS the index in cpu_order[]: since v0.8.14 that array is
     * built over the ALLOWED CPUs only (ram_cpu_id_at()), so index i already
     * counts the CPUs actually in use, and consecutive indices still lie on
     * different physical cores because cpu_order[] is sorted exactly by
     * that.
     *
     * v0.8.16 -- this used to filter with "if (order[i] < nthreads) rank++",
     * which counted by RAW CPU NUMBER and thereby assumed the used CPUs are
     * 0..nthreads-1. That silently breaks under any offset or non-contiguous
     * affinity mask: under "taskset -c 4-7,12-15" the CPUs 12..15 are none
     * of them < 8, so all four stopped incrementing the rank and collapsed
     * onto pos = 4 -- four threads sharing one lane, writing and verifying
     * the same words, which reports as an error at offset 0x20 (lane 4) in
     * roughly every full run. It is the same class of assumption that
     * ram_build_cpu_order() exists to avoid. Nothing changes when the whole
     * machine is used (allowed set == 0..ncpus-1, so rank == i either way),
     * which is why it stayed unnoticed.
     *
     * The modulo keeps the original intent of the old filter: should the
     * thread count ever be smaller than the allowed-CPU count, a rank beyond
     * nthreads would put the thread in a group of its own -- without a
     * sharing partner and therefore without the effect the test is about. */
    size_t pos = (size_t)ctx->thread_id;
    {
        int order[RAM_MAX_CPUS];
        int norder = ram_build_cpu_order(order, RAM_MAX_CPUS);
        for (int i = 0; i < norder; i++) {
            if (order[i] == ctx->cpu_id) { pos = (size_t)i; break; }
        }
    }
    pos %= (size_t)nthreads;
    const size_t lane  = pos % SHARE_LANES;
    const size_t group = pos / SHARE_LANES;

    size_t ngroups = ((size_t)nthreads + SHARE_LANES - 1) / SHARE_LANES;
    if (ngroups == 0) ngroups = 1;

    /* Arena: 2x L3, so that the block change forces real DRAM fills (the L3
     * cannot hold both groups at the same time). Limited to the main buffer,
     * split evenly across the groups. */
    size_t l3    = ram_get_l3_cache_bytes();
    size_t arena = (l3 > 0) ? (2 * l3) : (64UL * 1024 * 1024);
    if (arena > g_bufsize) arena = g_bufsize;

    size_t group_bytes = (arena / ngroups) & ~(CACHE_LINE - 1);
    if (group_bytes < SHARE_BLOCK_BYTES) group_bytes = SHARE_BLOCK_BYTES;
    if (group * group_bytes + group_bytes > g_bufsize) return 0;

    uint8_t     *base        = g_buf + group * group_bytes;
    const size_t total_lines = group_bytes / CACHE_LINE;
    const size_t block_lines = SHARE_BLOCK_BYTES / CACHE_LINE;
    if (total_lines == 0) return 0;

    do {
        uint64_t seed       = ctx->seed ^ (iter * 0x9E3779B97F4A7C15ULL);
        uint64_t bytes_iter = 0;
        size_t   lines_done = 0; /* only completely hammered lines are
                                   * verified -- after a deadline exit the
                                   * rest of the arena still holds data from
                                   * the previous test. */

        /* Storm phase: hammer block by block. Within a block the MESI
         * ping-pong cascade arises between the eight lanes, the block change
         * forces DRAM/fabric traffic (see the comment above). */
        for (size_t bstart = 0; bstart < total_lines && !g_stop;
             bstart += block_lines) {
            size_t bend = bstart + block_lines;
            if (bend > total_lines) bend = total_lines;

            /* C-11: mid-loop deadline check. Unlike in the old version, the
             * loop length now really does depend on the arena and therefore
             * the L3 size -- the reason documented here previously for
             * omitting the check no longer applies. Granularity of a block
             * (2 MiB of work per step), analogous to the tests with
             * substantial work per step. */
            if (ctx->use_deadline && deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto falseshare_done;
            }

            for (uint64_t round = 0; round < SHARE_ROUNDS && !g_stop; round++) {
                for (size_t l = bstart; l < bend; l++) {
                    uint64_t *line = (uint64_t *)(base + l * CACHE_LINE);
                    *(volatile uint64_t *)(line + lane) =
                        share_word(seed, l, lane);
                }
            }
            _mm_mfence();
            lines_done = bend;
            /* One 8-byte store per line per round; the invalidation really
             * transports the full line, deliberately counted conservatively
             * as just the store here. */
            bytes_iter += (uint64_t)(bend - bstart) * SHARE_ROUNDS
                          * sizeof(uint64_t);
        }

        /* Verification: every thread checks exclusively ITS lane -- every
         * byte belongs to exactly one thread, so this is deterministic and
         * correct without synchronization (see the comment above). The flush
         * forces the verification to read from DRAM instead of from the cache
         * -- without it, it would only check the cache contents again. */
        flush_buffer(base, lines_done * CACHE_LINE);

        for (size_t l = 0; l < lines_done && !g_stop; l++) {
            if ((l & 0xFFFF) == 0 && ctx->use_deadline &&
                deadline_passed(&ctx->deadline)) {
                __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
                goto falseshare_done;
            }
            uint64_t *line = (uint64_t *)(base + l * CACHE_LINE);
            uint64_t  exp  = share_word(seed, l, lane);
            uint64_t  got  = *(volatile uint64_t *)(line + lane);
            if (got != exp) {
                log_error(ctx->thread_id, "FalseShare",
                          (uint64_t)(group * group_bytes + l * CACHE_LINE
                                     + lane * sizeof(uint64_t)),
                          exp, got,
                          (const volatile uint64_t *)(line + lane));
                err++;
            }
            bytes_iter += sizeof(uint64_t);
        }

        iter++;
        __atomic_fetch_add(&g_iter_done, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_bytes_done, bytes_iter, __ATOMIC_RELAXED);
    } while (!g_stop && ctx->use_deadline && !deadline_passed(&ctx->deadline));
falseshare_done:;

    ctx->errors += err;
    return err;
}

/* =========================================================================
 * Test table
 * ========================================================================= */
typedef uint64_t (*TestFn)(ThreadCtx *);

/* v0.8.1: optional availability check per test. Returns NULL if the test
 * can run on this machine, otherwise a short reason for the SKIP message.
 *
 * Background: the driver in run_tests() ALWAYS waits out the full test_secs
 * per test (a progress loop on the wall clock, not on thread completion). A
 * test that only recognizes itself as impossible inside its own function and
 * returns immediately would therefore burn the complete test duration idling.
 * The check must consequently take effect BEFORE the thread start. So far
 * only CCDCross needs it (no second CCD -> nothing to cross); all other tests
 * carry NULL here. */
typedef const char *(*TestAvailFn)(void);

static const struct {
    const char *name;
    const char *desc;
    TestFn      fn;
    TestAvailFn avail;
} TESTS[] = {
    /* --- The order has been based on MEASUREMENT instead of estimation
     * since v0.8.2. Basis: two full passes of 90 s per test on a
     * 9800X3D / 6000 MT/s, with row activate counters from the memory
     * controller (amd_umc), loaded latency, MAB occupancy, store queue
     * saturation and uncore power. Sorted by
     * 0.6 * measured hardness + 0.4 * coverage uniqueness
     * (1 / number of tests attacking the same mechanism).
     *
     * The order up to v0.8.1 correlated with the measured load at a
     * Spearman rho of -0.08, so practically not at all.
     *
     * Two positions deliberately do NOT sit at their measured place:
     * - DependentChain/PointerChase at 3/4 instead of 18/13. Until v0.11.4
     *   this was argued with error propagation (y-cruncher class); that
     *   does not hold, every chain step is compared against its expected
     *   value, so nothing propagates. What the timing sweep supports
     *   (review 14.11.2026) is their scattered write pass: Feistel-ordered
     *   normal stores, i.e. scattered RFOs and write-backs. At tWTR_L -5
     *   and tCL -2 both fail within 2-4 s, RdRdStress with the same kind
     *   of read pass but sequential writes does not. The positions stay.
     * - FalseShare (13) and HotRetain (14, REFIBoundary until v0.10.7)
     *   stand higher than measured
     *   because Quick & Dirty needs one FCLK and one tREFI test. Until
     *   v0.9.0 that was tied to the first 15 indices, and ProdCons (15)
     *   held the second FCLK place there. Since Quick & Dirty is an
     *   explicit list, the requirement hangs on that list instead of on an
     *   index range: it holds FalseShare, HotRetain and BidirectFabric (26).
     *   Their positions here are kept all the same - they were argued for
     *   over three versions, and nothing measured speaks against them.
     *
     * Three tests are under-captured by the measurements and stand higher
     * than their numbers alone would give:
     * - SSOToggle (7): the DQ switching current is dissipated in the drivers
     *   of the DIMM, outside any readable energy domain. SSOToggle and
     *   WriteFlood are deliberately built access-identical and measure
     *   within 1 % at EVERY size. Analytically the sso_word() patterns flip
     *   about 92 % of all 32 DQ per beat on average (SSOFullSwing 75 %, it
     *   trades toggles for the current step), against 50 % with random
     *   data.
     * - PMICLoadStep (19): load changes of 1-20 kHz lie below any practically
     *   achievable sampling rate. Only the time average is measured, and
     *   that is low by construction.
     * - CCDCross (16): skips on single-CCD CPUs and is therefore still
     *   unmeasured. Stays out of Quick & Dirty so that no SKIP appears
     *   there on single-CCD CPUs (until v0.9.0 that was expressed by the
     *   index boundary, now by the explicit list). As soon as a
     *   measurement from a multi-CCD CPU is available, it can move forward
     *   without further discussion.
     *
     * v0.9.1 sorted SameBankCycle in at 11 (measured, see there); everything
     * from the former index 11 on moved up by one.
     *
     * On future changes: is_fclk_test(), QD_ORDER[] in case 1 and the index
     * strings in the print_preset_line() calls depend on these positions and
     * have to move along. --- */
    /* --- Measured peak: the highest saturation of their respective axis.
     * LLCEvict backs up the memory pipeline the most of the whole suite
     * (latency 3.35x idle), PartialWrite is the only one to saturate the write
     * path (0.97 store queue), RdRdStress drives the second highest activation
     * rate. --- */
    { "LLCEvict",        "Organic LLC eviction, cross-verified halves (no clflush)",        test_llcevict,        NULL },
    { "PartialWrite",    "Partial NT stores — read + full write per line (tWTR_L)",         test_partialwrite,    NULL },
    { "RdRdStress",      "Random line reads over four regions (activate-heavy, tRCD/tRP)",  test_rdrdstress,      NULL },
    /* --- Scattered write pass + random reads (see the header) --- */
    { "DependentChain",  "Dependent line chain after scattered writes (serial latency)",    test_dependentchain,  NULL },
    { "PointerChase",    "Scattered writes, then independent random line reads",            test_pointerchase,    NULL },
    /* --- Strong measured values, each on its own mechanism --- */
    { "TLBWalk",         "Sequential write, one scattered read per 4K page", test_tlbwalk,         NULL },
    { "AddrBitReverse",  "Bit-reversed line reads + read-for-write stores",                 test_addrbitreverse,  NULL },
    { "SSOToggle",       "Worst-case DQ switching / crosstalk patterns (signal integrity)", test_ssotoggle,       NULL },
    { "RMWStorm",        "Locked RMW on every word (read + write-back per line)",           test_rmwstorm,        NULL },
    { "SubChannelPair",  "Two interleaved random-data streams per thread",                  test_subchannelpair,  NULL },
    /* --- Row and write load: high activation rates, but a mechanism
     * several tests share --- */
    { "RandomRowMix",    "Random reads + scattered 8-byte stores (highest activate rate)",  test_randomrowmix,    NULL },
    /* --- Measured in only after the fact (v0.8.8 appended it at 29 because
     * no measurement existed yet, v0.9.1 sorted it in): ranked at 255
     * million row activations/s and 62.8 ns per access and thread on the
     * 9800X3D at 6000 MT/s, second on the activation axis behind
     * RowActSweep (589 million/s, bank-PARALLEL). Those figures predate the
     * v0.9.2 search and were no tRC cycle; measured again on 15.11.2026:
     * 28 ns per set line single-threaded, 123 million ACT/s at 16 threads
     * (see test_samebankcycle()). Coverage uniqueness 1.0: the only test of
     * the suite producing row conflicts INSIDE one bank (tRP/tRAS/tRC),
     * which is what lifts it past RowActSweep here. --- */
    { "SameBankCycle",   "Same-bank row-conflict cycling (tRP/tRAS/tRC, measured banks)",   test_samebankcycle,   NULL },
    { "RowActSweep",     "One line per row, flushed + read back (activate rate, VPP)",      test_rowactsweep,     NULL },
    /* --- Secures the requirements for Quick & Dirty: two FCLK tests
     * (FalseShare here, BidirectFabric at 26) and one tREFI test --- */
    { "FalseShare",      "False sharing on a fixed 2x L3 arena (high DRAM rewrite rate)",   test_falseshare,      NULL },
    { "HotRetain",       "Retention at full heat (solid patterns, rest > tREFW)",           test_hotretain,       NULL },
    { "ProdCons",        "Producer/Consumer coherency storm — Fabric invalidation",         test_prodcons,        NULL },
    /* ===== ProdCons is where the Quick & Dirty range used to end (0-14).
     * Since v0.9.0 that preset is an explicit list -- 0-4, 6-10, 12-14 plus
     * WriteFlood (21) and BidirectFabric (26), see QD_ORDER[] in case 1 of
     * preset_apply(). Neither ProdCons nor SameBankCycle is part of it. ===== */
    { "CCDCross",        "Cross-CCD coherency storm — IOD/Fabric + DRAM (multi-CCD)",       test_ccdcross,        ccdcross_avail },
    /* --- Midfield --- */
    { "FullRowConflict", "Paired 4K rows, inverse patterns, rotating row offset",            test_fullrowconflict, NULL },
    { "RandomData",      "Pseudo-random data (new seed each iter)",                         test_randomdata,      NULL },
    { "PMICLoadStep",    "Duty-cycled load transients — PMIC/VRM droop (1–20 kHz sweep)",   test_pmicloadstep,    NULL },
    { "RowHopping",      "4K rows, flushed at once + read back column-wise (tRAS / tRC)",   test_rowhopping,      NULL },
    { "WriteFlood",      "NT-store write-queue flood (tWR stress)",                         test_writeflood,      NULL },
    { "FabricFlood",     "Parallel random CL-requests — Infinity Fabric flood",             test_fabricflood,     NULL },
    /* --- Measured weak, but the only access to their mechanism:
     * Hammer produces hardly any bus load (latency and uncore power at idle
     * level), which is right for a targeted row hammer on a few rows - its
     * effect lies in activations per row, not in bus load. --- */
    { "ActBurst",        "Maximum activate rate on a measured bank + verify",               test_actburst,        NULL },
    { "SoakRetain",      "Multi-second retention soak (tREFI margin, weak cells)",          test_soakretain,      NULL },
    { "QueueOverflow",   "Hammer + simultaneous random write (IMC cmd queue stress)",       test_queueoverflow,   NULL },
    /* --- Weak AND redundantly covered: candidates if Standard and
     * Overnight are thinned out later. BusTurnaround is the weakest test of the
     * suite on every measured axis (latency 1.19x, uncore power 0.8 W BELOW
     * idle). --- */
    { "BidirectFabric",  "Simultaneous LLC eviction + NT-write flood — bidirectional",      test_bidirectfabric,  NULL },
    { "BusTurnaround",   "Read↔Write bus turnaround stress (tRDWR / tWRRD)",                test_busturnaround,   NULL },
    { "NTBurstFlush",    "NT-store write flood + inverted pass (as WriteFlood)",            test_ntburstflush,    NULL },
    { "SharedChain",     "Dependent chain through shared region — Fabric retry stress",     test_sharedchain,     NULL },
};

#define NUM_TESTS ((int)(sizeof(TESTS)/sizeof(TESTS[0])))

/* v0.10.0: the tests that carry the size scale (see g_size_scale): the
 * windowed ones plus AddrBitReverse and RdRdStress. By function, not by index --
 * the index order is a measurement result and moves. QueueOverflow is not
 * among them: its verified zone is the whole lower 75 % already, the
 * window only places the aggressor. */
static int test_is_size_scaled(int ti)
{
    TestFn f = TESTS[ti].fn;
    return f == test_partialwrite   || f == test_dependentchain   ||
           f == test_pointerchase    || f == test_addrbitreverse ||
           f == test_randomrowmix  || f == test_rowactsweep   ||
           f == test_fullrowconflict ||
           f == test_pmicloadstep    || f == test_rowhopping   ||
           f == test_actburst    || f == test_rdrdstress;
}

/* Seconds one invocation of test ti runs. */
static int test_run_secs(int ti, int test_secs, int scale)
{
    return test_is_size_scaled(ti) ? test_secs * scale : test_secs;
}

/* Planned seconds of a whole run for the estimates. */
static double planned_run_secs(const int *mask, int test_secs, int passes,
                               int scale)
{
    double sum = 0.0;
    for (int i = 0; i < NUM_TESTS; i++)
        if (mask[i]) sum += test_run_secs(i, test_secs, scale);
    return sum * passes;
}

/* v0.9.0: execution order of the selected tests. The default is the index
 * order of TESTS[] -- that is the measured v0.8.2 hardness sort and stays
 * the order for every preset. Quick & Dirty is the sole exception: it is the
 * screening preset, the one that gets aborted, so it runs its tests sorted
 * by measured detection rate instead. That only moves the first FAIL
 * forward; which tests run and how often is unaffected, so the detection
 * rate over a full run is identical either way.
 * g_run_order_n == 0 means "index order"; anything else is an explicit
 * sequence of test indices. Cleared wherever the test selection changes
 * (preset_apply(), run_interactive_menu(), cli_config()), so only the preset
 * that sets it uses it and any later edit falls back to the index order. */
static int             g_run_order[NUM_TESTS];
static int             g_run_order_n = 0;

/* Copies an explicit execution order, or clears it with order==NULL. The
 * caller has to guarantee that the order lists exactly the tests that are
 * active in test_mask -- entries whose mask bit is 0 are skipped by the
 * driver loop, missing ones would silently not run at all. */
static void set_run_order(const int *order, int n)
{
    g_run_order_n = 0;
    if (!order || n <= 0 || n > NUM_TESTS) return;
    for (int i = 0; i < n; i++) {
        if (order[i] < 0 || order[i] >= NUM_TESTS) return;   /* leaves it at 0 */
        g_run_order[i] = order[i];
    }
    g_run_order_n = n;
}

/* Quick & Dirty (case 1 of preset_apply()), sorted by measured
 * detection rate per 120 s pass, highest first. The mask is built from this
 * array, so the set and the run order cannot drift apart.
 *
 * SSOToggle's 14 % was measured with the patterns before v0.8.16,
 * which were replaced on the false premise that DDR5 write DBI
 * neutralised them (DDR5 has no DBI). Counter-measurement of
 * 07.09.2026 (a tester's 8700F, 3 x 150 s against WriteFlood):
 * an error in 3 of 3 passes, where SSOToggle stood at 0/9 before
 * - but the profile had changed in between, WriteFlood rose from
 * 6/9 to 3/3 as well. The patterns changed again with
 * SSOFullSwing, so the 14 % describes neither set; the position
 * stays until the corpus carries a new rate. */
static const int QD_ORDER[] = {
    26,  /* BidirectFabric   49 % */
    21,  /* WriteFlood  36 % */
     8,  /* RMWStorm    31 % */
    10,  /* RandomRowMix 30 % (as WrWrStress) */
     9,  /* SubChannelPair     26 % */
    12,  /* RowActSweep  26 % (as FourActWindow) */
    13,  /* FalseShare  26 % */
     0,  /* LLCEvict  21 % */
     6,  /* AddrBitReverse 19 % */
    14,  /* HotRetain     18 % (as REFIBoundary) */
     3,  /* DependentChain    16 % */
     2,  /* RdRdStress     15 % */
     7,  /* SSOToggle    14 % */
     4,  /* PointerChase    12 % */
     1   /* PartialWrite      10 % */
};
#define QD_COUNT ((int)(sizeof(QD_ORDER) / sizeof(QD_ORDER[0])))

/* v5.4: per-test summary for the final result table, indexed like TESTS[]
 * itself. Global (statically zero-initialized), since it is accumulated
 * across all passes. */
static TestSummary g_summary[NUM_TESTS];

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
/* v0.10.1: a log without a RESULT line used to be read as a freeze or a
 * reboot, and a manually stopped run could not be told apart from one. A
 * user abort now writes an ABORTED line into the log the moment it is
 * noticed. The line is written at most once and only while the test loop
 * runs (g_run_active): closing the window at the final "press Enter" does
 * not turn a finished run into an aborted one. g_mutex guards it against
 * log_error_ex() and against the fclose() at the end of main(), because on
 * Windows the console handler writes it from its own thread. */
static const char *volatile g_abort_reason = NULL;
static volatile int         g_run_active   = 0;
static volatile int         g_run_done     = 0;
static volatile int         g_cur_pass     = 0;
static volatile int         g_cur_test     = -1;
static double               g_run_t0       = 0.0;
static int                  g_abort_logged = 0;

static void log_abort_line(void)
{
    pthread_mutex_lock(&g_mutex);
    if (g_logfile && g_run_active && !g_abort_logged) {
        const int ti = g_cur_test;
        fprintf(g_logfile,
                "ABORTED: run stopped by %s in pass %d/%d, test %s, "
                "after %.0f s -- not a crash\n",
                g_abort_reason ? g_abort_reason : "the user",
                g_cur_pass, g_passes, ti >= 0 ? TESTS[ti].name : "-",
                now_secs() - g_run_t0);
        log_sync();
        g_abort_logged = 1;
    }
    pthread_mutex_unlock(&g_mutex);
}

/* Only sets flags: log_abort_line() takes a mutex and is therefore called
 * by the main loop, not from signal context. SIGHUP is a closed terminal
 * window -- without a handler it killed the process and left a log that
 * looked like a crash. */
static void sig_handler(int sig)
{
    if (!g_abort_reason) {
        g_abort_reason = (sig == SIGINT)  ? "Ctrl+C"
                       : (sig == SIGTERM) ? "SIGTERM"
                       :                    "closing the terminal";
    }
    g_stop        = 1;
    g_interrupted = 1; /* unlike a test error: stops the ENTIRE run */
    printf("\n" COL_YELLOW "[!] Interrupted – finalising…" COL_RESET "\n");
}

#ifdef _WIN32
/* The CRT's signal(SIGINT) never sees a closed console window: Windows sends
 * CTRL_CLOSE_EVENT and ends the process once the handler returns, or after
 * about 5 s. The handler runs in its own thread, so it writes the ABORTED
 * line itself right away and then gives main() a moment to finish the log.
 * Ctrl+C and Ctrl+Break behave like sig_handler(): main() carries on. */
static BOOL WINAPI console_ctrl_handler(DWORD type)
{
    const char *reason;
    int         closing = 0;

    switch (type) {
    case CTRL_C_EVENT:        reason = "Ctrl+C";                     break;
    case CTRL_BREAK_EVENT:    reason = "Ctrl+Break";                 break;
    case CTRL_CLOSE_EVENT:    reason = "closing the console window"; closing = 1; break;
    case CTRL_LOGOFF_EVENT:   reason = "logoff";                     closing = 1; break;
    case CTRL_SHUTDOWN_EVENT: reason = "system shutdown";            closing = 1; break;
    default: return FALSE;
    }
    if (!g_abort_reason) g_abort_reason = reason;
    g_stop        = 1;
    g_interrupted = 1;
    if (!closing) {
        printf("\n" COL_YELLOW "[!] Interrupted – finalising…" COL_RESET "\n");
        return TRUE;
    }
    log_abort_line();
    for (int i = 0; i < 45 && !g_run_done; i++) Sleep(100);
    return TRUE;
}
#endif

/* =========================================================================
 * Stop key
 * ========================================================================= */
/* Q during a run stops all tests, the same way Ctrl+C does -- for users who
 * do not know Ctrl+C. main() polls it every 500 ms while a test runs and
 * once before each test; the abort then takes the same path as a signal
 * (ABORTED line, RESULTS "Aborted"). Only active when stdin is a terminal:
 * the regression runs pipe their menu input in, there is no keyboard behind
 * a pipe.
 * Linux puts the terminal into non-canonical mode without echo for the run
 * (ISIG stays, so Ctrl+C keeps working) and restores it afterwards; main()
 * does that after every run, atexit() covers exit(). A Q inside an escape sequence (F2 is
 * ESC O Q in xterm) or a Windows extended key (PageDown is 0xE0 'Q') must
 * not count, so those are skipped. */
#ifdef _WIN32
static int g_stop_key_on = 0;

static void stop_key_begin(void)
{
    DWORD mode;
    g_stop_key_on = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
}

/* keys pressed after the last poll must not answer the question after the
 * run, see ask_return_to_menu() */
static void stop_key_end(void)
{
    if (!g_stop_key_on) return;
    FlushConsoleInputBuffer(GetStdHandle(STD_INPUT_HANDLE));
    g_stop_key_on = 0;
}

static int stop_key_pressed(void)
{
    int hit = 0;
    if (!g_stop_key_on) return 0;
    while (_kbhit()) {
        int c = _getch();
        if (c == 0 || c == 0xE0) { _getch(); continue; }
        if (c == 'q' || c == 'Q') hit = 1;
    }
    return hit;
}
#else
static struct termios g_tty_saved;
static int            g_stop_key_on = 0;

static void stop_key_end(void)
{
    if (!g_stop_key_on) return;
    /* TCSAFLUSH: keys pressed after the last poll must not answer the
     * question after the run, see ask_return_to_menu() */
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_tty_saved);
    g_stop_key_on = 0;
}

static void stop_key_begin(void)
{
    static int hooked = 0;
    struct termios t;

    /* Not as a background job ("rampage --preset quick &"): tcsetattr() would
     * suspend the process there (SIGTTOU). */
    if (!isatty(STDIN_FILENO) || tcgetpgrp(STDIN_FILENO) != getpgrp() ||
        tcgetattr(STDIN_FILENO, &g_tty_saved) != 0)
        return;
    t = g_tty_saved;
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
    t.c_cc[VMIN]  = 0;   /* read() returns at once, also with nothing */
    t.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &t) != 0) return;
    g_stop_key_on = 1;
    if (!hooked) { atexit(stop_key_end); hooked = 1; }
}

static int stop_key_pressed(void)
{
    unsigned char b[64];
    ssize_t       n;
    int           hit = 0;

    if (!g_stop_key_on) return 0;
    while ((n = read(STDIN_FILENO, b, sizeof(b))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (b[i] == 0x1b) break;   /* rest of the chunk is a sequence */
            if (b[i] == 'q' || b[i] == 'Q') hit = 1;
        }
    }
    return hit;
}
#endif

static void stop_key_poll(void)
{
    if (g_interrupted || !stop_key_pressed()) return;
    if (!g_abort_reason) g_abort_reason = "the stop key (Q)";
    g_stop        = 1;
    g_interrupted = 1;
    pthread_mutex_lock(&g_mutex);
    printf("\n" COL_YELLOW "[!] Stopped by user – finalising…" COL_RESET "\n");
    fflush(stdout);
    pthread_mutex_unlock(&g_mutex);
}

/* =========================================================================
 * Help / main
 * ========================================================================= */
/* The command line options live in run_cli().
 * print_help() (formerly menu item [8] Help) was dropped completely in
 * v0.6.2 -- its content matched the README, the menu item was redundant, and
 * with the new [7] Edit RAM Frequency a number became free anyway. */

/* v5.5: the two helpers below center a title text dynamically (via strlen())
 * instead of with hand-counted spaces/"=" runs.
 * Background: the title lines now additionally carry the version number
 * (RAMPAGE_VERSION) - if the padding were still hard coded, it would have to
 * be recounted by hand on every version bump with a different digit count
 * (e.g. "5.5" -> "5.10"), exactly the recurring pattern behind the width
 * fixes in v4.7/v4.9/v4.11. Both helpers assume pure ASCII text (strlen ==
 * the number of visible characters); the fill character itself may be
 * multibyte (UTF-8 box drawing), since it is emitted character-wise (not
 * byte-wise).
 * ---------------------------------------------------------------------- */

/* Centers `text` inside a box with the fixed inner width `inner_w` (space
 * padding, an odd remainder goes to the right) and prints a complete
 * "| ... |\n" line. */
static void print_boxed_title(const char *text, int inner_w)
{
    int len = (int)strlen(text);
    int pad = inner_w - len;
    if (pad < 0) pad = 0;
    int left  = pad / 2;
    int right = pad - left;
    printf("║%*s%s%*s║\n", left, "", text, right, "");
}

/* Centers `text` between two fill runs at a total width of `total_w`
 * (including one space of distance to the text on each side) and prints the
 * line. */
static void print_centered_rule(const char *text, int total_w)
{
    int len = (int)strlen(text);
    int pad = total_w - len - 2; /* 1 space each left/right of the text */
    if (pad < 0) pad = 0;
    int left  = pad / 2;
    int right = pad - left;
    for (int i = 0; i < left; i++)  fputs("═", stdout);
    printf(" %s ", text);
    for (int i = 0; i < right; i++) fputs("═", stdout);
    putchar('\n');
}

/* A uniform line format for "Recommended Tests" -- always in the same order
 * (name, estimated total time, tests affected, time/test, iterations), so
 * that what each preset actually does and how long it takes is comparable at
 * a glance.
 *
 * v5.1: is_active marks the line of the currently selected preset in color
 * (COL_PRESET_HL) - by user request, so that it is clear at a glance what is
 * active instead of only reading it textually from the "Preset:" field
 * further up. Since v5.2 there is no background bar any more (see the
 * COL_PRESET_HL comment) - so there is also no need to pad to 100 characters
 * any more, only the text itself is colored. */
static void print_preset_line(const char *num, const char *name, int ntests,
                               const char *test_range, int secs, int passes,
                               int is_active)
{
    int  total_min = (secs * ntests * passes) / 60;
    char est[16];
    if (total_min < 60) snprintf(est, sizeof(est), "%dm", total_min);
    else                snprintf(est, sizeof(est), "%.1fh", total_min / 60.0);

    if (is_active) printf(COL_PRESET_HL);
    printf("  [%s] %-18s Est. Time: %-6s Tests %-21s  Time/Test: %3ds  Iterations: %d",
           num, name, est, test_range, secs, passes);
    if (is_active) printf(COL_RESET);
    printf("\n");
}

/* Builds from the current test selection either "all" (if all 29 are active)
 * or a comma list of the active indices -- as the default display in the
 * "Edit Settings" dialog, so that one can see what is being overwritten. */
static void format_test_mask(const int *mask, char *buf, size_t buflen)
{
    int all = 1;
    for (int i = 0; i < NUM_TESTS; i++) {
        if (!mask[i]) { all = 0; break; }
    }
    if (all) { snprintf(buf, buflen, "all"); return; }

    buf[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < NUM_TESTS; i++) {
        if (!mask[i]) continue;
        int n = snprintf(buf + used, buflen - used, used ? ",%d" : "%d", i);
        if (n < 0 || (size_t)n >= buflen - used) break;
        used += (size_t)n;
    }
}

/* FCLK test indices -- since the hardness resort (SharedChain/BidirectFabric/
 * FalseShare moved forward, FabricFlood/ProdCons as the weaker pure flood tests
 * behind them) no longer contiguous, hence an explicit list instead of a
 * range check. Has to match the actual positions in TESTS[]. */
static int is_fclk_test(int idx)
{
    /* v0.8.2: through the resort on a measured basis, from {11,12,13,15,16,17}
     * to {12,14,15,21,25,28}, and with the SameBankCycle insert of v0.9.1 to
     * {13,15,16,22,26,29}. The six tests themselves are unchanged, they are
     * only no longer next to each other -- the fabric tests share one
     * mechanism and therefore fall far apart in the coverage weighting. Still
     * deliberately an explicit list instead of a range check.
     * Quick & Dirty holds FalseShare (13) and, since v0.9.0, BidirectFabric (26)
     * -- the previously documented rule "exactly the 3 hardest FCLK tests"
     * has been dropped, it never said by what "hardest" is measured. New
     * requirement: at least two. */
    static const int fclk[] = { 13, 15, 16, 22, 26, 29 };
    for (size_t i = 0; i < sizeof(fclk) / sizeof(fclk[0]); i++)
        if (fclk[i] == idx) return 1;
    return 0;
}

/* Strict integer check for menu inputs. Unlike atoi(), this function NEVER
 * silently returns 0 on invalid input (letters, CLI flags like "-T 1,2,3", an
 * empty line) -- that would otherwise have triggered "Start Test"
 * unintentionally (a real bug: a user typed "-T 1, 2, 3" into the menu
 * expecting CLI syntax, atoi() interpreted that as 0 without complaint, and
 * the test run started unasked with the previously active configuration). */
static int parse_menu_choice(const char *line, int *out)
{
    while (*line == ' ' || *line == '\t') line++;
    if (*line == '\0' || *line == '\n' || *line == '\r') return 0;

    char *end;
    errno = 0;
    long long val = strtoll(line, &end, 10);
    if (end == line) return 0; /* not a single digit character recognized */
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
    if (*end != '\0') return 0; /* the rest of the line is not pure whitespace */
    /* Out of int range: (int)val would wrap, "4294967297" would pass as 1. */
    if (errno == ERANGE || val < INT_MIN || val > INT_MAX) return 0;

    *out = (int)val;
    return 1;
}

/* Test profiles ([11] save / [12] load). A profile is the part of
 * the configuration the presets set -- RAM%, Time/Test, Iterations, the test
 * selection and an explicit run order if one is active. NOT part of it: the
 * RAM frequency of [7] (a property of the current BIOS setup, not of
 * the test), the toggles [9]/[10] (independent of the preset by design) and
 * the name of a hidden preset. One plain-text file per profile in
 * PROFILE_DIR, "key=value" per line, so it can be handed to a tester and
 * read or edited by hand. Unknown keys are ignored on load. */
#define PROFILE_DIR   "Profiles"
#define PROFILE_EXT   ".profile"
#define PROFILE_MAGIC "rampage_profile=1"
#define PROFILE_NAME_MAX 32

/* Letters, digits, '_', '-' and '.' only: the name becomes a file name on
 * both platforms and, as "Profile: <name>", the Mode field of log and CSV
 * (';' is the CSV separator). No leading '.', so no hidden files and no "..". */
static int profile_name_ok(const char *name)
{
    size_t len = strlen(name);
    if (len == 0 || len > PROFILE_NAME_MAX || name[0] == '.') return 0;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return 0;
    }
    return 1;
}

/* Strips surrounding blanks and the line end in place, returns the start. */
static char *trim_line(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                       s[len - 1] == ' '  || s[len - 1] == '\t'))
        s[--len] = '\0';
    return s;
}

static void profile_path(char *out, size_t outlen, const char *name)
{
    snprintf(out, outlen, PROFILE_DIR "/%s" PROFILE_EXT, name);
}

/* Parses a comma separated index list into out[] (at most max entries, every
 * index range-checked, no duplicates). Returns the count, -1 on any bad
 * token. */
static int profile_parse_list(char *s, int *out, int max)
{
    int n = 0;
    int seen[NUM_TESTS] = { 0 };
    for (char *tok = strtok(s, ","); tok; tok = strtok(NULL, ",")) {
        char *end;
        long  v = strtol(tok, &end, 10);
        if (end == tok) return -1;
        while (*end == ' ' || *end == '\t') end++;
        if (*end != '\0' || v < 0 || v >= NUM_TESTS || seen[v] || n >= max)
            return -1;
        seen[v] = 1;
        out[n++] = (int)v;
    }
    return n;
}

/* 1 = written, 0 = failed (the reason is in errno). */
static int profile_save(const char *name, int mem_pct, int passes,
                        int test_secs, const int *test_mask)
{
    if (!ram_ensure_dir(PROFILE_DIR)) return 0;
    char path[160];
    profile_path(path, sizeof(path), name);
    FILE *f = fopen(path, "w");
    if (!f) return 0;

    fprintf(f, "%s\n", PROFILE_MAGIC);
    fprintf(f, "# RAMpage v%s test profile\n", RAMPAGE_VERSION);
    fprintf(f, "mem_pct=%d\n", mem_pct);
    fprintf(f, "test_secs=%d\n", test_secs);
    fprintf(f, "passes=%d\n", passes);
    fputs("tests=", f);
    for (int i = 0, first = 1; i < NUM_TESTS; i++) {
        if (!test_mask[i]) continue;
        fprintf(f, first ? "%d" : ",%d", i);
        first = 0;
    }
    fputc('\n', f);
    if (g_run_order_n > 0) {
        fputs("order=", f);
        for (int i = 0; i < g_run_order_n; i++)
            fprintf(f, i ? ",%d" : "%d", g_run_order[i]);
        fputc('\n', f);
    }
    /* A short write (full disk) only shows at fclose(). */
    int ok = (fflush(f) == 0) & !ferror(f);
    if (fclose(f) != 0) ok = 0;
    return ok;
}

/* Result of profile_load(). */
enum { PROFILE_OK = 0, PROFILE_MISSING, PROFILE_INVALID };

/* Reads a profile into the four outputs. Nothing is touched unless the whole
 * file is valid. The explicit run order is only taken over if it lists
 * exactly the selected tests (the contract of set_run_order()); otherwise it
 * is dropped and the index order applies. */
static int profile_load(const char *name, int *mem_pct, int *passes,
                        int *test_secs, int *test_mask)
{
    char path[160];
    profile_path(path, sizeof(path), name);
    FILE *f = fopen(path, "r");
    if (!f) return PROFILE_MISSING;

    int  v_mem = 0, v_secs = 0, v_passes = 0;
    int  mask[NUM_TESTS] = { 0 };
    int  have_tests = 0;
    int  order[NUM_TESTS], order_n = 0;
    int  magic = 0, bad = 0;
    char line[512];

    while (fgets(line, sizeof(line), f)) {
        char *s = trim_line(line);
        if (*s == '\0' || *s == '#') continue;
        if (strcmp(s, PROFILE_MAGIC) == 0) { magic = 1; continue; }
        char *eq = strchr(s, '=');
        if (!eq) { bad = 1; break; }
        *eq = '\0';
        char *key = trim_line(s), *val = trim_line(eq + 1);

        if (!strcmp(key, "mem_pct") || !strcmp(key, "test_secs") ||
            !strcmp(key, "passes")) {
            char *end;
            long  v = strtol(val, &end, 10);
            if (end == val || *end != '\0') { bad = 1; break; }
            if (!strcmp(key, "mem_pct")) {
                if (v < 1 || v > 100) { bad = 1; break; }
                v_mem = (int)v;
            } else {
                if (v < 1 || v > 1000000) { bad = 1; break; }
                if (!strcmp(key, "test_secs")) v_secs = (int)v;
                else                           v_passes = (int)v;
            }
        } else if (!strcmp(key, "tests")) {
            int idx[NUM_TESTS];
            int n = profile_parse_list(val, idx, NUM_TESTS);
            if (n <= 0) { bad = 1; break; }
            for (int i = 0; i < n; i++) mask[idx[i]] = 1;
            have_tests = 1;
        } else if (!strcmp(key, "order")) {
            order_n = profile_parse_list(val, order, NUM_TESTS);
            if (order_n < 0) { bad = 1; break; }
        }
    }
    if (ferror(f)) bad = 1;
    fclose(f);
    if (bad || !magic || !v_mem || !v_secs || !v_passes || !have_tests)
        return PROFILE_INVALID;

    int order_ok = (order_n > 0);
    int in_order[NUM_TESTS] = { 0 };
    for (int i = 0; i < order_n; i++) in_order[order[i]] = 1;
    for (int i = 0; i < NUM_TESTS && order_ok; i++)
        if (in_order[i] != mask[i]) order_ok = 0;

    *mem_pct   = v_mem;
    *test_secs = v_secs;
    *passes    = v_passes;
    for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = mask[i];
    if (order_ok) set_run_order(order, order_n);
    else          set_run_order(NULL, 0);
    return PROFILE_OK;
}

/* Sets the configuration of the listed presets [1]-[5] and returns the name
 * for the Mode field, NULL for any other number. The single place that holds
 * these values: the menu and --preset both come through here. The unlisted
 * presets stay in run_interactive_menu(). */
static const char *preset_apply(int preset, int *mem_pct, int *passes,
                                int *test_secs, int *test_mask)
{
    switch (preset) {
    case 1: /* Quick & Dirty: 15 tests, 120 s, 2 passes = exactly 60 minutes.
             * The 15 places and the 2 x 120 s budget are unchanged since
             * v0.8.1; v0.9.0 changed which tests hold them and in what
             * order they run.
             *
             * NO LONGER the index range 0-14 (v0.8.2 to v0.8.16), hence
             * an explicit list -- same reason as is_fclk_test(). The
             * indices below are the ones of v0.9.1, which sorted SameBankCycle
             * in at 11 and moved everything from the former 11 on up by
             * one; SameBankCycle itself is NOT part of the preset (one hit in
             * 33 full-suite passes is too thin). Two
             * swaps, both from the errorlog evaluation over 62 runs on
             * five machines (points 2 and 4 of that evaluation):
             *   TLBWalk (5)  -> WriteFlood (21)
             *   ProdCons  (15) -> BidirectFabric  (26)
             * TLBWalk produced 0 errors in 85 passes across every
             * machine, mode and version, ProdCons 0 in 43 full-suite
             * passes -- and ProdCons needs a median of 170 s to its find,
             * more than the entire 120 s window, so it cannot contribute
             * to a screening preset at all. BidirectFabric is the strongest
             * detector of the suite on equal exposure, WriteFlood the
             * fastest. Modelled detection on a faulty machine rises from
             * 84 % to 91 % at an unchanged 60 minutes.
             *
             * The requirements still hold: two FCLK tests (FalseShare 13,
             * BidirectFabric 26) and one tREFI test (HotRetain 14).
             * CCDCross (16) deliberately stays OUT -- on single-CCD CPUs
             * a "quick" preset would otherwise carry a test that only
             * reports itself unavailable.
             *
             * DELIBERATELY still 15 tests and not the 10 best detectors,
             * although 10 x 3 passes would model better (93 %): the
             * corpus holds five machines, and they rank the tests almost
             * independently of each other (Spearman +0.01). The set of
             * the 10 best pooled detectors loses 7 of 18 error runs of
             * the Quick & Dirty corpus, because those machines are found
             * by exactly the low-rate tests -- RdRdStress, FalseShare,
             * AddrBitReverse and PartialWrite hold 6 sole finds there. Breadth is
             * the hedge against that; a narrower set would be fitted to
             * the two machines that happen to dominate the corpus.
             *
             * RUN ORDER by measured detection rate instead of by index
             * (see g_run_order). Rates pooled over the Quick & Dirty AND
             * the full-suite runs of every faulty machine, counting only
             * finds within 120 s -- pooling matters, the full-suite runs
             * alone would sort RdRdStress and PartialWrite to the back although
             * they are the fastest first detectors of the Q&D corpus.
             * Costs nothing and does not change what runs: it only brings
             * the first FAIL forward, from a median of 17 min to 3 min.
             * That is what matters for the preset users abort.
             *
             * 2 passes of 120 s and NOT 1 pass of 240 s -- both give
             * exactly 60 minutes, so it is decided by coverage.
             * Measured (9800X3D, buffers of 19.3 and 7.3 GiB, extrapolated
             * from those to 55 GiB):
             * - Full sweep tests cover the chunk completely per iteration
             *   anyway, FalseShare works in a fixed arena.
             * - The window tests (PartialWrite, RowActSweep, RandomRowMix)
             *   gain a second window placement with the second pass. That
             *   only takes effect, however, since the placement is
             *   determined via mix64(seed) instead of seed % span (see
             *   mix64()).
             * - A test that fails in pass 1 aborts its remaining time and
             *   only gets another, differently seeded attempt with a
             *   second pass. Measured across the corpus, a test that can
             *   fire at all fires in only 42 % of its passes, so the
             *   second attempt is worth a lot.
             * - After 30 minutes there is a verdict on ALL 15 tests, with
             *   1 x 240 s only on the first seven. Q&D is the preset that
             *   gets aborted.
             * The only thing against it is that every pass costs one
             * started, unverified final iteration. At 2x32 GiB that
             * measurably affects only AddrBitReverse and RandomRowMix and changes
             * exactly one completed iteration over the whole run. */
        *mem_pct   = DEFAULT_MEM_PERCENT;
        *passes    = 2;
        *test_secs = 120;
        for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = 0;
        for (int i = 0; i < QD_COUNT; i++)  test_mask[QD_ORDER[i]] = 1;
        set_run_order(QD_ORDER, QD_COUNT);
        return "Quick & Dirty";
    case 2: /* Standard Test: all 30 tests, 3 passes of 150 s = 3.75 h.
             * Previously 2 x 300 s (4.8 h). The same set of tests, only
             * distributed differently: the coverage of the window tests
             * depends on the PASS COUNT (every pass a new window
             * placement), the duration per invocation only on the
             * repetition rate - and that is long since saturated at
             * thousands of iterations per invocation.
             * Measured at 2x32 GiB: coverage 20.1 % -> 28.1 % with a
             * runtime 1.2 h shorter at the same time. The lower bound for
             * test_secs is around 122 s (below that AddrBitReverse, with 24 s
             * per iteration, falls under a fifth of the window); this
             * only became possible once RandomRowMix was windowed, before that
             * the bound was 283 s.
             * DEFAULT_PASSES/DEFAULT_TEST_SECS carry these values because
             * the start configuration of the menu is exactly this preset
             * (see run_interactive_menu()). The FCLK/non-FCLK presets (case 4/5) therefore
             * carry their 2 x 300 s hard coded since v0.8.4. */
        *mem_pct   = DEFAULT_MEM_PERCENT;
        *passes    = DEFAULT_PASSES;
        *test_secs = DEFAULT_TEST_SECS;
        for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = 1;
        set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */
        return "Standard Test";
    case 3: /* Overnight Burn-In: all 30 tests, 6 passes of 180 s = 9.0 h.
             * Previously 3 x 600 s (14.5 h) - the same consideration as
             * in case 2, even more pronounced here: coverage 28.1 % ->
             * 47.7 % with 5.5 h less runtime. */
        *mem_pct   = DEFAULT_MEM_PERCENT;
        *passes    = 6;
        *test_secs = 180;
        for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = 1;
        set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */
        return "Overnight Burn-In";
    case 4: /* The 6 FCLK tests (index 13,15,16,22,26,29, see
             * is_fclk_test() -- no longer contiguous since the v0.8.2
             * resort), 2 passes.
             * v0.8.1: CCDCross was added as the sixth and reports SKIP on
             * single-CCD CPUs. */
        *mem_pct   = DEFAULT_MEM_PERCENT;
        *passes    = 2;
        /* v0.8.4 fixed instead of DEFAULT_TEST_SECS: that now follows the
         * Standard preset (150 s), this preset stays at 300 s. */
        *test_secs = 300;
        for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = is_fclk_test(i);
        set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */
        return "FCLK Tests";
    case 5: /* All tests EXCEPT the FCLK tests, since v0.8.5 3 passes of
             * 150 s instead of 2 x 300 s -- the same consideration as
             * with Standard/Overnight in v0.8.4: the coverage of the
             * window tests depends on the pass count, not on test_secs.
             * 24 x 150 x 3 = 10800 s (3.0 h) instead of the previous
             * 23 x 300 x 2 = 13800 s (3.8 h) -- shorter and with a third
             * window placement on top. [4] FCLK Tests deliberately stays
             * at 2 x 300 s. */
        *mem_pct   = DEFAULT_MEM_PERCENT;
        *passes    = 3;
        *test_secs = 150;
        for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = !is_fclk_test(i);
        set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */
        return "Non-FCLK Tests";
    }
    return NULL;
}

static void print_test_list(void)
{
    for (int i = 0; i < NUM_TESTS; i++)
        printf("  %2d  %-15s  %s\n", i, TESTS[i].name, TESTS[i].desc);
}

/* "Profile: <name>" for the Mode field. Static, run_tests() logs it. */
static const char *profile_mode(const char *name)
{
    static char label[16 + PROFILE_NAME_MAX];
    snprintf(label, sizeof(label), "Profile: %s", name);
    return label;
}

/* Entered when the program is started without arguments, see main().
 *
 * Presets [1]-[5] only set the configuration (switchable several times before
 * starting) - [0] starts the test run with the configuration selected last,
 * [9] toggles the error sound (until v0.9.6: exit without testing). */
static int run_interactive_menu(int *mem_pct, int *passes,
                                 int *test_secs, int *test_mask,
                                 int *ram_speed_mts_out,
                                 const char **preset_name_out)
{
    char cpu_model[256];
    ram_get_cpu_model(cpu_model, sizeof(cpu_model));
    int    ncpus  = ram_get_ncpus();
    size_t total  = ram_get_total_bytes();
    size_t freeb  = ram_get_free_bytes();
    char   line[256];

    /* v0.6.2: RAM speed, entered via [7]. v0.8.5: the SMBIOS/DMI auto
     * detection formerly called here has been removed -- it delivered wrong
     * values on both platforms (Windows sometimes >1 million MT/s, Linux
     * consistently a fixed value regardless of the real setting). 0 = not
     * set. v0.11.1: only documentation for the log header -- HotRetain takes
     * the upper bound of tREFW (see refresh_trefw_secs()), the tREFI entry
     * of v0.7.3 is gone. */
    static int ram_speed_mts = 0;

    /* Start configuration = the "Standard Test" preset (default behavior,
     * identical to the previous program start without a menu).
     * v0.10.5: only on the first call. Back from a run, the menu keeps the
     * settings of that run (main() holds them, the rest is static here). */
    static const char *active_preset  = "Standard Test";
    static int         show_recovered = 1;   /* v0.9.4: first menu only, see recover_dq_analysis() */
    static int         first_call     = 1;
    if (first_call) {
        *mem_pct   = DEFAULT_MEM_PERCENT;
        *passes    = DEFAULT_PASSES;
        *test_secs = DEFAULT_TEST_SECS;
        for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = 1;
        set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */
        first_call = 0;
    }

    for (;;) {
        int ntests = 0;
        for (int i = 0; i < NUM_TESTS; i++) ntests += test_mask[i];
        /* v0.10.0: size scale from the same formula main() uses (free RAM x
         * RAM%, rounded to 2 MiB, over the thread count) -- an estimate, the
         * free RAM can move until the start. */
        size_t est_buf   = (size_t)((double)freeb * *mem_pct / 100.0)
                         & ~((size_t)(2 * 1024 * 1024 - 1));
        int    est_scale = (freeb > 0) ? size_scale_for(est_buf, ncpus) : 1;
        int    n_scaled  = 0;
        for (int i = 0; i < NUM_TESTS; i++)
            if (test_mask[i] && test_is_size_scaled(i)) n_scaled++;
        int total_mins = (int)(planned_run_secs(test_mask, *test_secs, *passes,
                                                est_scale) / 60.0);

        char menu_title[80];
        snprintf(menu_title, sizeof(menu_title),
                 "RAMpage Memory Stress Test  v%s", RAMPAGE_VERSION);

        print_logo();
        printf("\n" COL_BOLD COL_CYAN);
        print_centered_rule(menu_title, 100);
        printf(COL_RESET);
        {
            static const char copyright[] = "Copyright (c) 2026 Jaffech";
            int pad = (100 - (int)strlen(copyright)) / 2;
            printf("%*s%s\n\n", pad, "", copyright);
        }

        printf(COL_BOLD "System\n" COL_RESET
               "────────────────────────────────────────────────────────────────────────────────────────────────────\n\n");
        printf("  CPU            : %s\n", cpu_model);
        printf("  Logical CPUs   : %d\n", ncpus);
        if (total > 0)
            printf("  Installed RAM  : %.1f GiB\n",
                   (double)total / (1024.0 * 1024 * 1024));
        else
            printf("  Installed RAM  : unknown\n");
        if (freeb > 0)
            printf("  Free RAM       : %.1f GiB\n",
                   (double)freeb / (1024.0 * 1024 * 1024));
        else
            printf("  Free RAM       : unknown\n");
        if (ram_speed_mts > 0)
            printf("  Memory Speed   : %d MT/s\n", ram_speed_mts);
        else
            printf("  Memory Speed   : not set ([7], for the log header)\n");
        printf("\n");

        printf(COL_BOLD "Actual Testsettings\n" COL_RESET
               "────────────────────────────────────────────────────────────────────────────────────────────────────\n\n");
        printf("  Preset         : %s\n", active_preset);
        printf("  RAM Usage      : %d%%\n", *mem_pct);
        printf("  Time/Test      : %ds\n", *test_secs);
        if (est_scale > 1 && n_scaled > 0)
            printf("  Size scale     : x%d for %d tests (%.1f GiB per thread)\n",
                   est_scale, n_scaled,
                   (double)thread_chunk_bytes(est_buf, ncpus)
                   / (1024.0 * 1024 * 1024));
        printf("  Iterations     : %d\n", *passes);
        printf("  Tests selected : %d / %d\n", ntests, NUM_TESTS);
        printf("  Est. total     : ~%d min\n\n", total_mins);

        printf(COL_BOLD "Recommended Tests\n" COL_RESET
               "────────────────────────────────────────────────────────────────────────────────────────────────────\n\n");
        print_preset_line("1", "Quick & Dirty",     15, "0-4,6-10,12-14,21,26", 120,   2, strcmp(active_preset, "Quick & Dirty") == 0);
        print_preset_line("2", "Standard Test",     30, "0-29",     DEFAULT_TEST_SECS, DEFAULT_PASSES, strcmp(active_preset, "Standard Test") == 0);
        print_preset_line("3", "Overnight Burn-In", 30, "0-29",     180,               6, strcmp(active_preset, "Overnight Burn-In") == 0);
        print_preset_line("4", "FCLK Tests",         6, "13,15-16,22,26,29", 300,               2, strcmp(active_preset, "FCLK Tests") == 0);
        print_preset_line("5", "Non-FCLK Tests",    24, "all except FCLK",150,               3, strcmp(active_preset, "Non-FCLK Tests") == 0);
        /* v0.10.0: the preset lines keep their reference estimate; with a
         * size scale above 1 the real one is Est. total above. */
        if (est_scale > 1)
            printf("  Est. Time for up to 3.5 GiB per thread; here x%d for the "
                   "windowed tests, see Est. total.\n", est_scale);
        printf("\n");

        printf(COL_BOLD "Tools\n" COL_RESET
               "────────────────────────────────────────────────────────────────────────────────────────────────────\n\n");
        printf("  [6] List available tests\n");
        printf("  [7] Edit RAM frequency (for the log header)\n");
        printf("  [8] Edit settings (RAM%%/Time per Test/Iterations/Tests)\n");
        if (g_sound_alerts)
            printf("  [9] Sound: ON (%s)\n", g_sound_desc);
        else
            printf("  [9] Sound: OFF\n");
        printf("  [10] Full coverage: %s (check README for details)\n",
               g_full_coverage ? "ON (windows walk the whole buffer)" : "OFF");
        printf("  [11] Save current test profile\n");
        printf("  [12] Load test profile\n\n");
        printf("  [0] Start Test\n\n");
        printf("────────────────────────────────────────────────────────────────────────────────────────────────────\n\n");
        if (show_recovered) {
            recover_dq_analysis();
            show_recovered = 0;
        }
        printf("Selection: ");
        fflush(stdout);

        if (!fgets(line, sizeof(line), stdin)) return 0;
        int choice;
        if (!parse_menu_choice(line, &choice)) choice = -1; /* -1 = invalid */
        /* v0.10.5: the timing note belongs to the Timing Sweep and must not
         * outlive it into a later run of another preset ([8] keeps it, a
         * sweep with edited settings is still a sweep). */
        if (choice >= 1 && choice <= 5) g_timing_note[0] = '\0';

        switch (choice) {
        case 1: case 2: case 3: case 4: case 5:
            active_preset = preset_apply(choice, mem_pct, passes, test_secs,
                                         test_mask);
            continue;
        case 50: { /* not listed in the menu, personal preset: Timing Sweep.
                    * All 30 tests, 2 passes of 150 s (2.5 h, between Q&D's
                    * 60 min and Standard's 3.75 h) -- for characterizing
                    * which test(s) a single timing pushed to a critical
                    * level actually triggers, across several machines. Asks
                    * once which timing is under test; the answer is a free
                    * text note (g_timing_note), not parsed. Produces only
                    * "timing_<stamp>.log" (see main()) -- no errorlog_*.log,
                    * no CSV -- with system info and the timing note both in
                    * its header, so this one file is everything needed to
                    * tell which test(s) that timing triggered. */
            printf("\n" COL_BOLD "Timing Sweep" COL_RESET
                   " -- which timing are you testing? (e.g. \"tCL\", "
                   "\"tRCD +2\")\n> ");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            {
                char *p = line;
                while (*p == ' ' || *p == '\t') p++;
                size_t len = strlen(p);
                while (len > 0 &&
                       (p[len - 1] == '\n' || p[len - 1] == '\r' || p[len - 1] == ' '))
                    p[--len] = '\0';
                snprintf(g_timing_note, sizeof(g_timing_note), "%s", p);
            }
            *mem_pct   = DEFAULT_MEM_PERCENT;
            *passes    = 2;
            *test_secs = 150;
            for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = 1;
            set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */
            active_preset = "Timing Sweep";
            continue;
        }
        case 1337: /* not listed in the menu: expert mode on/off, shows
                    * offset/expected/got again (see log_error()) */
            g_expert_mode = !g_expert_mode;
            printf(COL_BOLD "\nExpert Mode: %s\n\n" COL_RESET,
                   g_expert_mode ? "ON" : "OFF");
            continue;
        case 6:
            printf("\n" COL_BOLD "Available tests:\n" COL_RESET);
            print_test_list();
            printf("\nPress Enter to return to menu...");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            continue;
        case 7: { /* v0.6.2: manual RAM frequency entry/correction.
                   * v0.8.5: the only source for ram_speed_mts (auto detection
                   * removed, see the comment at the declaration above).
                   * v0.11.1: log header only, the tREFI prompt is gone. */
            printf("\n" COL_BOLD "Edit RAM Frequency" COL_RESET
                   " (Enter = keep current value)\n\n");
            if (ram_speed_mts > 0)
                printf("  Memory Speed (MT/s) [%d]: ", ram_speed_mts);
            else
                printf("  Memory Speed (MT/s) [not set]: ");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            {
                int v;
                if (parse_menu_choice(line, &v) && v > 0)
                    ram_speed_mts = v;
            }
            printf("\nPress Enter to return to menu...");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            continue;
        }
        case 8: { /* Edit Settings: RAM%, time/test, iterations, tests -- Enter
                   * keeps the current value in each case. Replaces the
                   * previous pure "custom test selection", since until then
                   * only the test selection was adjustable while
                   * RAM%/time/test/iterations were fixed by the presets --
                   * a gap closed by user request. */
            char cur_tests[256];
            format_test_mask(test_mask, cur_tests, sizeof(cur_tests));

            printf("\n" COL_BOLD "Edit Settings" COL_RESET
                   " (Enter = keep current value)\n\n");

            printf("  RAM Usage [%d%%]: ", *mem_pct);
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            { int v; if (parse_menu_choice(line, &v) && v >= 1 && v <= 100) *mem_pct = v; }

            printf("  Time/Test (s) [%d]: ", *test_secs);
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            { int v; if (parse_menu_choice(line, &v) && v > 0) *test_secs = v; }

            printf("  Iterations [%d]: ", *passes);
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            { int v; if (parse_menu_choice(line, &v) && v > 0) *passes = v; }

            printf("\n" COL_BOLD "Available tests:\n" COL_RESET);
            print_test_list();

            printf("\n  Test indices (comma, 'all') [%s]: ", cur_tests);
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            {
                char *p = line;
                while (*p == ' ' || *p == '\t') p++;
                size_t len = strlen(p);
                while (len > 0 &&
                       (p[len - 1] == '\n' || p[len - 1] == '\r' || p[len - 1] == ' '))
                    p[--len] = '\0';

                if (len == 0) {
                    /* nothing entered -> the test selection stays unchanged */
                } else if (strcmp(p, "all") == 0) {
                    for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = 1;
                    set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */
                } else {
                    int new_mask[NUM_TESTS];
                    for (int i = 0; i < NUM_TESTS; i++) new_mask[i] = 0;
                    int any = 0;
                    char *tok = strtok(p, ",");
                    while (tok) {
                        while (*tok == ' ' || *tok == '\t') tok++;
                        char *tend;
                        long idx = strtol(tok, &tend, 10);
                        if (tend != tok && idx >= 0 && idx < NUM_TESTS) {
                            new_mask[idx] = 1;
                            any = 1;
                        }
                        tok = strtok(NULL, ",");
                    }
                    if (any) {
                        for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = new_mask[i];
                        set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */
                    } else {
                        printf(COL_YELLOW "\n  No valid test indices recognized "
                               "-- selection unchanged.\n" COL_RESET);
                    }
                }
            }

            active_preset = "Custom";
            printf("\nPress Enter to return to menu...");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            continue;
        }
        case 0:
            *ram_speed_mts_out = ram_speed_mts;
            *preset_name_out   = active_preset;
            return 1;
        case 9: /* v0.9.7: error sound on/off. Replaces the former
                 * [9] Exit -- the window is closed via its X anyway. */
            g_sound_alerts = !g_sound_alerts;
            if (g_sound_alerts) {  /* test tones: audible right away */
                ram_sound_test();
            }
            continue;
        case 10: /* v0.10.0: full coverage mode on/off, see g_full_coverage.
                  * Independent of the preset, like [9]. */
            g_full_coverage = !g_full_coverage;
            continue;
        case 11: { /* save the current test profile, see profile_save() */
            printf("\n" COL_BOLD "Save current test profile" COL_RESET "\n\n");
            printf("  Save current test profile? (y/n): ");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            {
                char *a = trim_line(line);
                if (a[0] != 'y' && a[0] != 'Y') {
                    printf("\n  Not saved.\n\n");
                    continue;
                }
            }
            printf("  Save under which name? (e.g. Setting1): ");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            char *typed = trim_line(line);
            if (!profile_name_ok(typed)) {
                printf(COL_YELLOW "\n  Invalid name -- use 1-%d letters, digits, "
                       "'_', '-' or '.' (no spaces, no leading '.').\n\n"
                       COL_RESET, PROFILE_NAME_MAX);
                continue;
            }
            /* own copy: the overwrite question below reuses line[] */
            char name[PROFILE_NAME_MAX + 1];
            snprintf(name, sizeof(name), "%s", typed);
            char path[160];
            profile_path(path, sizeof(path), name);
            FILE *exists = fopen(path, "r");
            if (exists) {
                fclose(exists);
                printf("  Profile '%s' already exists. Overwrite? (y/n): ", name);
                fflush(stdout);
                if (!fgets(line, sizeof(line), stdin)) return 0;
                char *a = trim_line(line);
                if (a[0] != 'y' && a[0] != 'Y') {
                    printf("\n  Not saved.\n\n");
                    continue;
                }
            }
            if (profile_save(name, *mem_pct, *passes, *test_secs, test_mask))
                printf("\n  Saved profile '%s' to %s\n\n", name, path);
            else
                printf(COL_RED "\n  Could not write %s: %s\n\n" COL_RESET,
                       path, strerror(errno));
            continue;
        }
        case 12: { /* load a test profile, see profile_load() */
            printf("\n" COL_BOLD "Load test profile" COL_RESET "\n\n");
            printf("  Which profile to load? Name it: ");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) return 0;
            char *name = trim_line(line);
            if (!profile_name_ok(name)) {
                printf(COL_YELLOW "\n  Invalid name.\n\n" COL_RESET);
                continue;
            }
            int rc = profile_load(name, mem_pct, passes, test_secs, test_mask);
            if (rc == PROFILE_MISSING) {
                printf(COL_YELLOW "\n  Profile '%s' not found in %s/.\n\n"
                       COL_RESET, name, PROFILE_DIR);
            } else if (rc == PROFILE_INVALID) {
                printf(COL_RED "\n  Profile '%s' is not a valid RAMpage "
                       "profile -- nothing changed.\n\n" COL_RESET, name);
            } else {
                active_preset = profile_mode(name);
                g_timing_note[0] = '\0';   /* see above the switch */
                printf("\n  Loaded profile '%s'.\n\n", name);
            }
            continue;
        }
        default:
            printf(COL_YELLOW "\nInvalid selection.\n\n" COL_RESET);
            continue;
        }
    }
}

/* v0.10.5: asked after every run, finished, failed or stopped. y goes back
 * to the menu with the settings of that run, n (or a closed stdin) ends the
 * program, which also closes a window opened by a double click. Replaces
 * the silent wait for Enter that kept that window open on Windows. */
static int ask_return_to_menu(void)
{
    char line[64];

    for (;;) {
        printf("\n  Return to menu [y/n]? ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) return 0;
        const char *a = trim_line(line);
        if (a[0] == 'y' || a[0] == 'Y') return 1;
        if (a[0] == 'n' || a[0] == 'N') return 0;
    }
}

static int file_exists(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    fclose(f);
    return 1;
}

/* v0.10.5: one run, from the settings the menu returned to the RESULTS --
 * split out of main() so the program can go back to the menu afterwards.
 * Returns the run's exit code. Everything a run accumulates is reset at the
 * top. The SharedChain chain is deliberately NOT reset: it is fixed for the
 * whole process lifetime (see sharedchain_ensure_shared()). */
/* v0.12.1: "2 - Standard Test" for the listed presets, the plain name for
 * Custom, profiles and the unlisted presets -- whose menu codes must not
 * show up in any output. For the RESULTS box: the duration alone does not
 * tell which run it was, least of all for a custom selection. */
static void format_mode(const char *preset, char *buf, size_t sz)
{
    static const char *const listed[] = {
        "Quick & Dirty", "Standard Test", "Overnight Burn-In",
        "FCLK Tests", "Non-FCLK Tests",
    };

    for (int i = 0; i < (int)(sizeof(listed) / sizeof(listed[0])); i++) {
        if (strcmp(preset, listed[i]) == 0) {
            snprintf(buf, sz, "%d - %s", i + 1, preset);
            return;
        }
    }
    snprintf(buf, sz, "%s", preset);
}

static int run_tests(int mem_pct, int nthreads, int passes, int test_secs,
                     int *test_mask, int ram_speed_mts,
                     const char *active_preset)
{
    g_stop         = 0;
    g_interrupted  = 0;
    g_errors       = 0;
    g_errlog_idx   = 0;
    g_abort_reason = NULL;
    g_abort_logged = 0;
    g_run_active   = 0;
    g_run_done     = 0;
    g_cur_pass     = 0;
    g_cur_test     = -1;
    memset(g_summary, 0, sizeof(g_summary));

    g_passes    = passes;
    g_test_secs = test_secs;

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);
#ifdef _WIN32
    /* registered after signal(), so it runs before the CRT's own handler */
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#else
    signal(SIGHUP,  sig_handler);
#endif

    /* v5.6: a file name with a timestamp instead of a fixed
     * "rampage_errors.log" - format "errorlog_DDMMYY_HHMM.log" (day/month/
     * year, then hour/minute, each 2 digits). Falls back to the default
     * preset in g_logpath if strftime() returns 0 for any reason (e.g. a
     * broken locale setup).
     * v5.8: the file now lives in the ERRORLOG_DIR subfolder instead of
     * loose in the working directory (user request). ram_ensure_dir()
     * creates the folder if it does not exist yet (EEXIST/
     * ERROR_ALREADY_EXISTS is not an error there, see the comment). If the
     * creation fails for another reason (e.g. missing write permissions),
     * the program deliberately falls back to the working directory instead
     * of ending up with no log at all - a warning informs about it in that
     * case. */
    int errorlog_dir_ok = ram_ensure_dir(ERRORLOG_DIR);
    if (!errorlog_dir_ok) {
        fprintf(stderr, COL_YELLOW
                "[!] Could not create '%s' directory: %s -- logging to the "
                "current directory instead\n" COL_RESET,
                ERRORLOG_DIR, strerror(errno));
    }
    {
        time_t    now = time(NULL);
        struct tm tm_info;
        ram_localtime(&now, &tm_info);
        char stamp[32];
        if (strftime(stamp, sizeof(stamp), "%d%m%y_%H%M", &tm_info) > 0) {
            /* Timing Sweep preset (menu code 50): a single "timing_" file
             * instead of the errorlog_*.log/.csv pair -- no CSV at all (see
             * the fopen(g_csvpath) call below, skipped for this preset), the
             * system info that would otherwise only live in the errorlog
             * goes straight into this file's own header instead (see the
             * g_logfile header block below, "Timing:" line). The normal
             * errorlog_*.log/.csv naming and content stay untouched for
             * every other preset. */
            const int   timing = strcmp(active_preset, "Timing Sweep") == 0;
            const char *dir    = errorlog_dir_ok ? ERRORLOG_DIR "/" : "";
            /* v0.10.5: with the way back to the menu, a second run within
             * the same minute is easy, and it would truncate the first
             * run's files. It gets "_2", "_3", ... instead
             * (errorlog_name_key() knows the suffix). */
            for (int n = 1; n < 100; n++) {
                char sfx[8] = "";
                if (n > 1) snprintf(sfx, sizeof(sfx), "_%d", n);
                if (timing) {
                    snprintf(g_logpath, sizeof(g_logpath), "%stiming_%s%s.log",
                             dir, stamp, sfx);
                } else {
                    snprintf(g_logpath, sizeof(g_logpath), "%serrorlog_%s%s.log",
                             dir, stamp, sfx);
                    snprintf(g_csvpath, sizeof(g_csvpath), "%serrorlog_%s%s.csv",
                             dir, stamp, sfx);
                }
                if (!file_exists(g_logpath) && (timing || !file_exists(g_csvpath)))
                    break;
            }
        }
    }

    if (nthreads <= 0) {
        nthreads = ram_get_ncpus();
        if (nthreads <= 0) nthreads = 1;
    }
    g_nthreads = nthreads; /* v0.7.3: only here, after DEFAULT_THREADS has been
                             * resolved -- see g_nthreads above. */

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
    /* v0.10.0: size scale from the real buffer and thread count, see
     * g_size_scale. The menu showed the same value from its own estimate. */
    g_size_scale = size_scale_for(bufsize, nthreads);
    int n_scaled = 0;
    for (int i = 0; i < NUM_TESTS; i++)
        if (test_mask[i] && test_is_size_scaled(i)) n_scaled++;
    double chunk_gib = (double)thread_chunk_bytes(bufsize, nthreads)
                     / (1024.0 * 1024 * 1024);
    /* v0.8.5: planned time in seconds for the run ETA (Est. finish below,
     * Run remaining after every test) -- the same formula as total_mins, only
     * without the rounding to whole minutes. v0.10.0: per test, the size
     * scale lengthens some of them. */
    double planned_total_secs = planned_run_secs(test_mask, test_secs, passes,
                                                 g_size_scale);
    int total_mins = (int)(planned_total_secs / 60.0);

    /* v0.8.14: log and CSV are only opened HERE, after the run configuration
     * is fully resolved -- nthreads and bufsize do not exist earlier, and the
     * header carries them now. Side effect, and a welcome one: a run that
     * aborts above on missing RAM no longer leaves an empty log behind.
     *
     * Why the header grew: error logs from several machines and versions get
     * pooled for the detection statistics, and without these lines a log
     * cannot be attributed. The test order changed with v0.8.2, RowHopping and
     * FullRowConflict changed their verification with v0.8.8, and a detection rate
     * per test only means something together with passes, seconds per test
     * and buffer size -- the exposure is the denominator of every rate. */
    {
        time_t    now = time(NULL);
        struct tm tm_started;
        char      started_iso[32] = "unknown";
        char      log_cpu[256], log_ram[32], log_l3[32];
        char      log_tests[256], log_dram[64];
        size_t    log_ram_bytes = ram_get_total_bytes();
        size_t    log_l3_bytes  = ram_get_l3_cache_bytes();
        double    buf_gib       = (double)bufsize / (1024.0 * 1024 * 1024);

        ram_localtime(&now, &tm_started);
        strftime(started_iso, sizeof(started_iso), "%Y-%m-%d %H:%M:%S",
                 &tm_started);

        /* v5.6: system info (CPU/RAM/cache) at the start of the log - the
         * same values that are shown in the interactive menu under "System",
         * so that a log file looked at later shows on which hardware an
         * error occurred, even without a screenshot of the menu. Missing
         * values (e.g. the cache on exotic systems without a readable sysfs
         * cache topology) are printed as "unknown" instead of a
         * wrong/guessed value. */
        ram_get_cpu_model(log_cpu, sizeof(log_cpu));
        if (log_ram_bytes > 0)
            snprintf(log_ram, sizeof(log_ram), "%.1f GiB",
                     (double)log_ram_bytes / (1024.0 * 1024 * 1024));
        else
            snprintf(log_ram, sizeof(log_ram), "unknown");
        if (log_l3_bytes > 0)
            snprintf(log_l3, sizeof(log_l3), "%.1f MB L3",
                     (double)log_l3_bytes / (1024.0 * 1024));
        else
            snprintf(log_l3, sizeof(log_l3), "unknown");

        format_test_mask(test_mask, log_tests, sizeof(log_tests));

        /* The frequency from menu [7]. It is user input, not measured -
         * "not specified" therefore stays visible instead of a guessed
         * default, so that a later evaluation does not read an assumption as
         * a fact. Up to v0.11.0 the line could also carry a tREFI value. */
        if (ram_speed_mts > 0)
            snprintf(log_dram, sizeof(log_dram), "%d MT/s", ram_speed_mts);
        else
            snprintf(log_dram, sizeof(log_dram), "not specified");

        /* Result CSV: its own file next to the .log (same timestamp/folder, see
         * g_csvpath above). CRLF line endings, since Excel recognizes those
         * reliably on all platforms (plain '\n' occasionally leads to a single
         * line without breaks in Windows Excel). "wb" instead of "w": in text
         * mode the Windows CRT additionally translates every '\n' in the output
         * into '\r\n' - the "\r\n" written explicitly here would thereby become
         * "\r\r\n" (a double CR, verified under Wine). In binary mode the output
         * stays identical on both platforms.
         *
         * The metadata goes in as '#' comment rows ABOVE the actual header
         * row, so that "Test;Errors;Speed (GB/s)" stays where every existing
         * import expects it and a parser can drop the block by its prefix.
         *
         * Timing Sweep preset (menu code 50): no CSV at all -- g_csvfile
         * stays NULL, and every write site below is already guarded with
         * "if (g_csvfile)" for the case where opening it failed, so skipping
         * it here needs no further changes. */
        if (strcmp(active_preset, "Timing Sweep") != 0) {
            g_csvfile = fopen(g_csvpath, "wb");
            if (!g_csvfile) {
                fprintf(stderr, COL_YELLOW "[!] Cannot open %s: %s\n" COL_RESET,
                        g_csvpath, strerror(errno));
            } else {
                fprintf(g_csvfile, "# RAMpage;v%s;%s\r\n",
                        RAMPAGE_VERSION, RAMPAGE_PLATFORM);
                fprintf(g_csvfile, "# Mode;%s\r\n", active_preset);
                fprintf(g_csvfile, "# Started;%s\r\n", started_iso);
                fprintf(g_csvfile, "# CPU;%s\r\n", log_cpu);
                fprintf(g_csvfile, "# RAM;%s;%s\r\n", log_ram, log_l3);
                fprintf(g_csvfile, "# DRAM;%s\r\n", log_dram);
                fprintf(g_csvfile, "# Buffer;%.1f GiB;%d%% of free RAM\r\n",
                        buf_gib, mem_pct);
                fprintf(g_csvfile, "# Threads;%d\r\n", nthreads);
                fprintf(g_csvfile, "# Passes;%d\r\n", passes);
                fprintf(g_csvfile, "# Seconds per test;%d\r\n", test_secs);
                if (g_size_scale > 1 && n_scaled > 0)
                    fprintf(g_csvfile, "# Size scale;x%d;%d tests;%.1f GiB per thread\r\n",
                            g_size_scale, n_scaled, chunk_gib);
                fprintf(g_csvfile, "# Tests;%s;%d of %d\r\n",
                        log_tests, ntests, NUM_TESTS);
                if (g_full_coverage)
                    fprintf(g_csvfile, "# Coverage;full\r\n");
                fprintf(g_csvfile, "Test;Errors;Speed (GB/s)\r\n");
                fflush(g_csvfile);
            }
        }

        g_logfile = fopen(g_logpath, "w");
        if (!g_logfile) {
            fprintf(stderr, COL_YELLOW "[!] Cannot open %s: %s\n" COL_RESET,
                    g_logpath, strerror(errno));
        } else {
            fprintf(g_logfile, "RAMpage: v%s (%s)\n",
                    RAMPAGE_VERSION, RAMPAGE_PLATFORM);
            /* v0.7.5: the preset/mode (e.g. "Quick & Dirty") -- a log looked
             * at later cannot otherwise be attributed to a test run without
             * extra knowledge if several logs with different presets are
             * present. */
            fprintf(g_logfile, "Mode: %s\n", active_preset);
            if (g_timing_note[0] != '\0')
                fprintf(g_logfile, "Timing: %s\n", g_timing_note);
            fprintf(g_logfile, "RAMpage started: %s", ctime(&now));
            fprintf(g_logfile, "CPU : %s\n", log_cpu);
            fprintf(g_logfile, "RAM : %s\n", log_ram);
            fprintf(g_logfile, "Cache: %s\n", log_l3);
            fprintf(g_logfile, "DRAM : %s\n", log_dram);
            fprintf(g_logfile,
                    "Config: %d threads, %.1f GiB buffer (%d%% of free RAM), "
                    "%d pass%s, %d s/test\n",
                    nthreads, buf_gib, mem_pct, passes,
                    passes == 1 ? "" : "es", test_secs);
            fprintf(g_logfile, "Tests : %s  (%d of %d)\n",
                    log_tests, ntests, NUM_TESTS);
            if (g_size_scale > 1 && n_scaled > 0)
                fprintf(g_logfile, "Scale : x%d time and window positions for %d tests "
                        "(%.1f GiB per thread)\n", g_size_scale, n_scaled, chunk_gib);
            if (g_full_coverage)
                fprintf(g_logfile, "Coverage: full (windows walk the whole buffer)\n");
            fprintf(g_logfile, "\n");

            fprintf(g_logfile, "%-6s  %-4s  %-15s  %-18s  %-18s  %-18s\n",
                    "STATUS", "T#", "Test", "Offset", "Expected", "Got");
            log_sync();
        }
    }

    char banner_title[64];
    snprintf(banner_title, sizeof(banner_title),
             "RAMpage - RAM Stability Tester  v%s", RAMPAGE_VERSION);
    printf(COL_BOLD COL_CYAN
           "╔══════════════════════════════════════════════════╗\n");
    print_boxed_title(banner_title, 50);
    printf("╚══════════════════════════════════════════════════╝\n"
           COL_RESET);
    printf("  Threads    : %d\n", nthreads);
    printf("  Buffer     : %.1f GiB  (%d%% of free RAM)\n",
           (double)bufsize / (1024.0*1024*1024), mem_pct);
    printf("  Passes     : %d\n", passes);
    printf("  Time/test  : %d s\n", test_secs);
    if (g_size_scale > 1 && n_scaled > 0)
        printf("  Scale      : x%d for %d tests (%.1f GiB per thread)\n",
               g_size_scale, n_scaled, chunk_gib);
    if (g_full_coverage)
        printf("  Coverage   : full (windows walk the whole buffer)\n");
    printf("  Est. total : ~%d min\n", total_mins);
    {
        char eta_buf[8];
        format_clock_eta(planned_total_secs, eta_buf, sizeof(eta_buf));
        printf("  Est. finish: ~%s\n", eta_buf);
    }
    printf("  Tests      : ");
    /* v0.9.0: in run order, so the list reads the way the tests actually
     * execute (relevant for Quick & Dirty, identical everywhere else). */
    for (int oi = 0; oi < (g_run_order_n ? g_run_order_n : NUM_TESTS); oi++) {
        const int i = g_run_order_n ? g_run_order[oi] : oi;
        if (test_mask[i]) printf("%s ", TESTS[i].name);
    }
    printf("\n");
    stop_key_begin();
    if (g_stop_key_on)
        printf("\n\n  Stop       : press " COL_BOLD "Q" COL_RESET
               " to stop all tests\n");
    printf("\n");

    uint8_t *buf = ram_alloc_buffer(bufsize);
    if (!buf) { perror("alloc"); return 1; }
    g_buf     = buf;   /* v0.7.3, see the comment at g_buf */
    g_bufsize = bufsize;

    size_t    chunk  = thread_chunk_bytes(bufsize, nthreads);
    ThreadCtx *ctxs  = calloc(nthreads, sizeof(ThreadCtx));
    pthread_t *tids  = calloc(nthreads, sizeof(pthread_t));
    WorkItem  *works = calloc(nthreads, sizeof(WorkItem));

    double ts_start = now_secs();

    /* v5.7: hide the cursor for the entire test run (all passes/tests use
     * the same \r-updating progress line) - see COL_HIDE_CURSOR comment
     * above. Restored right after this loop, which is reached both on
     * normal completion and on an interrupted run (g_interrupted breaks
     * out of both loops and falls through here), so the shell prompt
     * always gets a visible cursor back. */
    printf(COL_HIDE_CURSOR);
    fflush(stdout);

    g_run_t0     = ts_start;
    g_run_active = 1;
    for (int pass = 1; pass <= passes && !g_interrupted; pass++) {
        g_cur_pass = pass;
        printf(COL_BOLD "  Pass %d / %d\n" COL_RESET, pass, passes);

        /* v0.8.6: remaining time/ETA for the ENTIRE run, once per pass
         * instead of (as in v0.8.5) once per test -- with many tests per pass
         * there was a remaining-time line below every test, which was too
         * much output for little new information between two tests per user
         * feedback. Based on the wall clock at pass start, hence identical
         * for all tests of this pass. A known approximation:
         * planned_total_secs assumes ALL selected tests, even when e.g.
         * CCDCross skips every pass on single-CCD CPUs -- the run therefore
         * finishes somewhat earlier than displayed here. */
        {
            double planned_remaining =
                planned_total_secs - (now_secs() - ts_start);
            if (planned_remaining < 0) planned_remaining = 0;
            char remain_buf[16], eta_buf[8];
            format_duration_hm(planned_remaining, remain_buf, sizeof(remain_buf));
            format_clock_eta(planned_remaining, eta_buf, sizeof(eta_buf));
            printf("  Remaining        : %s  (ETA %s)%s\n", remain_buf, eta_buf,
                   g_stop_key_on ? "   [Q] stop all tests" : "");
        }

        /* v0.9.0: iterate over the run order instead of the raw index. With
         * g_run_order_n == 0 (every preset but Quick & Dirty) the two are the
         * same thing. */
        const int order_n = g_run_order_n ? g_run_order_n : NUM_TESTS;
        for (int oi = 0; oi < order_n && !g_interrupted; oi++) {
            const int ti = g_run_order_n ? g_run_order[oi] : oi;
            if (!test_mask[ti]) continue;
            /* a Q pressed during the previous join must not start this test */
            stop_key_poll();
            if (g_interrupted) break;
            g_cur_test = ti;

            /* v5.4: reset g_stop before EVERY test -- an error in the previous
             * test must not abort the next one immediately (the test
             * functions would not even enter their loop with g_stop==1). On a
             * genuine user abort (g_interrupted) this line is no longer
             * reached anyway, since the loop condition above already takes
             * effect. */
            g_stop = 0;

            /* v0.8.1: availability check BEFORE the thread start. The progress
             * loop further below runs on the wall clock until test_secs has
             * elapsed, regardless of whether the test threads have already
             * returned -- a test that only reports itself unavailable inside
             * its own function would burn the full test duration idling (so
             * several minutes for CCDCross on a 1-CCD CPU on every single
             * run). See TestAvailFn. */
            if (TESTS[ti].avail) {
                const char *why = TESTS[ti].avail();
                if (why) {
                    printf("  %-15s  " COL_YELLOW "SKIP" COL_RESET "  (%s)\n",
                           TESTS[ti].name, why);
                    fflush(stdout);
                    g_summary[ti].skipped     = 1;
                    g_summary[ti].skip_reason = why;
                    if (g_logfile) {
                        fprintf(g_logfile, "SKIP   --    %-15s  %s\n",
                                TESTS[ti].name, why);
                        fflush(g_logfile);
                    }
                    continue;
                }
            }

            /* v0.10.0: this test's own length, see test_run_secs(). */
            const int run_secs = test_run_secs(ti, test_secs, g_size_scale);
            struct timespec deadline;
            make_deadline(&deadline, run_secs);

            for (int t = 0; t < nthreads; t++) {
                ctxs[t].buf          = buf + t * chunk;
                ctxs[t].size         = (t == nthreads-1)
                                       ? (bufsize - t * chunk) : chunk;
                ctxs[t].thread_id    = t;
                ctxs[t].cpu_id       = ram_cpu_id_at(t);
                ctxs[t].seed         = 0x123456789ABCDEFULL
                                       ^ ((uint64_t)t  << 32)
                                       ^ ((uint64_t)pass << 16)
                                       ^ (uint64_t)ti;
                ctxs[t].pass         = pass;
                ctxs[t].deadline     = deadline;
                ctxs[t].use_deadline = 1;
                ctxs[t].errors       = 0;
                ctxs[t].cov_bytes    = 0;
                ctxs[t].cov_used     = 0;
                ctxs[t].run_secs     = run_secs;
                works[t].ctx         = &ctxs[t];
                works[t].test_idx    = ti;
            }

            __atomic_store_n(&g_iter_done, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_bytes_done, 0, __ATOMIC_RELAXED);
            /* QueueOverflow's measurement gate, see g_bankset_gate */
            __atomic_store_n(&g_bankset_gate, 0, __ATOMIC_RELAXED);
            uint64_t errors_before_test = g_errors;

            double   t0            = now_secs();
            double   last_sample_t = t0;
            uint64_t last_bytes    = 0;

            /* Moving average of the last GBPS_WINDOW samples (one every
             * ~500ms) - smooths the strongly fluctuating instantaneous
             * measurement for the live display. */
            #define GBPS_WINDOW 10
            double gbps_hist[GBPS_WINDOW] = {0};
            int    gbps_hist_n   = 0;
            int    gbps_hist_pos = 0;

            /* v0.12.1: a synced START line per test, so that a log cut off
             * by a freeze or reboot still tells which test was running and
             * since when (recover_dq_analysis(), RunTrace). */
            if (g_logfile) {
                time_t    now = time(NULL);
                struct tm tm_info;
                char      ts[32];

                ram_localtime(&now, &tm_info);
                strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_info);
                fprintf(g_logfile, START_LINE_FMT,
                        TESTS[ti].name, pass, passes, ts);
                log_sync();
            }

            print_progress(pass, passes, TESTS[ti].name, 0, run_secs, 0.0, 0,
                           g_errors - errors_before_test);

            for (int t = 0; t < nthreads; t++)
                pthread_create(&tids[t], NULL, thread_worker, &works[t]);

            while (!g_stop) {
                usleep(500000);
                stop_key_poll();
                if (g_stop) break;
                double elapsed = now_secs() - t0;
                if (elapsed >= run_secs) break;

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
                               elapsed, (double)run_secs, smoothed_gbps, 0,
                               g_errors - errors_before_test);
            }

            /* v0.10.1: before the join, which can take a while */
            if (g_interrupted) log_abort_line();

            for (int t = 0; t < nthreads; t++)
                pthread_join(tids[t], NULL);

            /* True average over the ENTIRE test runtime (not just the last 10
             * samples) - precise, since computed from total bytes / total
             * time, not a moving average. */
            double now_final       = now_secs();
            uint64_t bytes_final   = __atomic_load_n(&g_bytes_done, __ATOMIC_RELAXED);
            double   total_elapsed_test = now_final - t0;
            double   avg_gbps      = (total_elapsed_test > 0)
                ? (double)bytes_final / total_elapsed_test / 1e9 : 0.0;

            /* v5.4: accumulate the result of this test run into the per-test
             * summary (across all passes) -- the basis for the final
             * test/errors/speed table at the end of the program. */
            g_summary[ti].total_duration += total_elapsed_test;
            g_summary[ti].total_bytes    += (double)bytes_final;
            g_summary[ti].errors         += (g_errors - errors_before_test);
            g_summary[ti].ran             = 1;

            /* v0.10.0: share of the buffer this invocation verified, summed
             * over the threads that reported one (see g_full_coverage). */
            double cov_pct = -1.0;
            if (g_full_coverage) {
                uint64_t cov_done = 0, cov_size = 0;
                for (int t = 0; t < nthreads; t++) {
                    if (!ctxs[t].cov_used) continue;
                    cov_done += ctxs[t].cov_bytes;
                    cov_size += ctxs[t].size;
                }
                if (cov_size > 0) {
                    cov_pct = 100.0 * (double)cov_done / (double)cov_size;
                    if (!g_summary[ti].cov_seen || cov_pct < g_summary[ti].cov_min)
                        g_summary[ti].cov_min = cov_pct;
                    g_summary[ti].cov_seen = 1;
                }
            }

            /* v5.5: at this point g_stop is ONLY still set if log_error()
             * actually reported an error during this test (a test that ran
             * normally until test_secs never sets g_stop - see the test
             * functions, whose do-while loop simply ends cleanly once
             * deadline_passed() is reached). This makes it reliably
             * detectable here whether this test run was aborted early. */
            int stopped_early = g_stop;

            print_progress(pass, passes, TESTS[ti].name,
                           total_elapsed_test, (double)run_secs, avg_gbps,
                           stopped_early, g_errors - errors_before_test);
            /* v5.1: the former extra line "avg X.X GB/s over Ys" was removed
             * by user request (a two-line look per test, see the
             * screenshot) - a plain \n closes the \r-based progress line
             * cleanly without the next test overwriting it.
             * avg_gbps/total_elapsed_test still land in full in the per-test
             * log block directly below.
             * v5.5: in the ABORTED case print_progress() already brings the
             * closing \n itself (see there) - hence only needed here in the
             * regular case, otherwise there would be an extra empty line. */
            if (!stopped_early) printf("\n");

            /* v0.9.7: sound per failed test, see g_sound_alerts. The
             * workers are joined, the next test's clock has not started.
             * A short two-beep melody, distinct from the run-end ones. */
            /* Only for a test that actually logged an error: a user abort
             * also leaves g_stop set and is not a failed test. */
            if (stopped_early && g_errors > errors_before_test && g_sound_alerts)
                ram_sound_test_fail();

            /* The per-test block into the log, by user/tester request:
             * previously the log held ONLY the STATUS table (filled only on
             * errors) plus the closing RESULT line -- the GB/s reached per
             * test went into the file nowhere, neither on Linux nor on
             * Windows (not a Windows-specific bug, the logging was always
             * platform-neutral and knew no bandwidth). The format follows a
             * tester's suggestion so that the log can be processed
             * directly in spreadsheets.*/
            if (g_logfile) {
                fprintf(g_logfile,
                        "==================================================\n"
                        "Test       : %s\n"
                        "Duration   : %.0f s\n"
                        "Throughput : %.2f GB/s\n"
                        "Errors     : %" PRIu64 "\n",
                        TESTS[ti].name, total_elapsed_test, avg_gbps,
                        g_errors - errors_before_test);
                if (cov_pct >= 0.0)
                    fprintf(g_logfile, "Coverage   : %.1f %%\n", cov_pct);
                fprintf(g_logfile,
                        "==================================================\n");
                log_sync();
            }
            #undef GBPS_WINDOW
        }
    }
    /* an abort between two tests never reached the line above */
    if (g_interrupted) log_abort_line();
    g_run_active = 0;
    stop_key_end();

    printf(COL_SHOW_CURSOR);
    fflush(stdout);

    double total_elapsed = now_secs() - ts_start;

    /* v5.4: the RESULTS overview (duration/total errors/PASS-FAIL) now
     * stands as a HEADING at the very top, followed by the new per-test
     * table (test/errors/speed) and only after that -- if present -- the
     * detailed error log. Previously the RESULTS box stood at the end, which
     * with many tests/errors was only visible after a lot of scrolling. */
    char mode_line[96], setup_line[96];
    format_mode(active_preset, mode_line, sizeof(mode_line));
    snprintf(setup_line, sizeof(setup_line), "%d test%s, %d pass%s x %d s%s%s",
             ntests, ntests == 1 ? "" : "s", passes, passes == 1 ? "" : "es",
             test_secs,
             (g_size_scale > 1 && n_scaled > 0) ? ", size scale" : "",
             g_full_coverage ? ", full coverage" : "");

    printf("\n");
    printf(COL_BOLD "══════════════════════ RESULTS ════════════════════════\n"
           COL_RESET);
    printf("  Mode        : %s\n", mode_line);
    printf("  Setup       : %s\n", setup_line);
    printf("  Duration    : %.1f min  (%.0f s)\n",
           total_elapsed/60.0, total_elapsed);
    printf("  Total errors: ");
    if (g_errors == 0)
        printf(COL_GREEN "0  – PASS\n" COL_RESET);
    else
        printf(COL_RED "%" PRIu64 "  – FAIL\n" COL_RESET, g_errors);
    if (g_abort_logged)
        printf(COL_YELLOW "  Aborted     : by %s – run incomplete\n" COL_RESET,
               g_abort_reason);
    printf(COL_BOLD "═══════════════════════════════════════════════════════\n"
           COL_RESET);
    fflush(stdout);
    /* v0.9.7: the failure melody three times at the end of a failed run, for
     * whoever was not at the machine when the per-test sound went off. */
    if (g_errors > 0 && g_sound_alerts) ram_sound_run_fail();
    /* Clean and complete run: rising arpeggio. An aborted run is not a pass,
     * even with 0 errors. */
    if (g_errors == 0 && !g_abort_logged && g_sound_alerts) ram_sound_run_ok();

    /* v0.8.6: the same RESULTS box + per-test table additionally at the end
     * of the log file -- previously only the terse RESULT: PASS/FAIL line
     * stood there, the complete overview existed only in the terminal.
     * Without ANSI color codes, otherwise textually identical. */
    if (g_logfile) {
        fprintf(g_logfile, "\n══════════════════════ RESULTS ════════════════════════\n");
        fprintf(g_logfile, "  Mode        : %s\n", mode_line);
        fprintf(g_logfile, "  Setup       : %s\n", setup_line);
        fprintf(g_logfile, "  Duration    : %.1f min  (%.0f s)\n",
                total_elapsed/60.0, total_elapsed);
        fprintf(g_logfile, "  Total errors: %" PRIu64 "  %s\n",
                g_errors, g_errors == 0 ? "– PASS" : "– FAIL");
        if (g_abort_logged)
            fprintf(g_logfile, "  Aborted     : by %s – run incomplete\n",
                    g_abort_reason);
        fprintf(g_logfile, "═══════════════════════════════════════════════════════\n");
    }

    /* Per-test summary: list only tests that actually ran (test_mask may
     * have excluded individual tests). Throughput = total bytes / total time
     * across all passes (a true average, not an instantaneous
     * measurement). */
    const char *cov_head = g_full_coverage ? "    Coverage" : "";
    printf("\n  %-15s  %8s  %12s%s\n", "Test", "Errors", "Throughput", cov_head);
    if (g_logfile)
        fprintf(g_logfile, "\n  %-15s  %8s  %12s%s\n", "Test", "Errors",
                "Throughput", cov_head);
    for (int i = 0; i < NUM_TESTS; i++) {
        /* v0.8.1: list skipped tests with a stated reason instead of
         * omitting them. A missing entry would be indistinguishable from
         * "not selected" and would pretend the full test scope had run. The
         * line deliberately goes into the CSV as well -- an evaluation
         * should see that nothing was checked here instead of having to
         * interpret a gap. */
        if (g_summary[i].skipped && !g_summary[i].ran) {
            printf("  %-15s  %s%8s%s  %14s\n",
                   TESTS[i].name, COL_YELLOW, "skip", COL_RESET,
                   g_summary[i].skip_reason ? g_summary[i].skip_reason : "");
            if (g_csvfile)
                fprintf(g_csvfile, "%s;skip;%s\r\n", TESTS[i].name,
                        g_summary[i].skip_reason ? g_summary[i].skip_reason : "");
            if (g_logfile)
                fprintf(g_logfile, "  %-15s  %8s  %14s\n",
                        TESTS[i].name, "skip",
                        g_summary[i].skip_reason ? g_summary[i].skip_reason : "");
            continue;
        }
        if (!g_summary[i].ran) continue;
        double gbps = (g_summary[i].total_duration > 0)
            ? g_summary[i].total_bytes / g_summary[i].total_duration / 1e9
            : 0.0;
        /* v0.10.0: lowest coverage of any pass, only in full coverage mode
         * and only for the tests that report one (the sweep tests cover
         * their whole chunk by construction). Not in the CSV, its columns
         * stay what existing imports expect. */
        char cov_str[24] = "";
        if (g_summary[i].cov_seen)
            snprintf(cov_str, sizeof(cov_str), "  %6.1f %%",
                     g_summary[i].cov_min);
        printf("  %-15s  %s%8" PRIu64 "%s  %9.1f GB/s%s\n",
               TESTS[i].name,
               g_summary[i].errors ? COL_RED : COL_GREEN,
               g_summary[i].errors, COL_RESET,
               gbps, cov_str);
        if (g_csvfile) {
            char speed_str[32];
            format_speed_de_csv(gbps, speed_str, sizeof(speed_str));
            fprintf(g_csvfile, "%s;%" PRIu64 ";%s\r\n",
                    TESTS[i].name, g_summary[i].errors, speed_str);
        }
        if (g_logfile)
            fprintf(g_logfile, "  %-15s  %8" PRIu64 "  %9.1f GB/s%s\n",
                    TESTS[i].name, g_summary[i].errors, gbps, cov_str);
    }
    if (g_csvfile) {
        fflush(g_csvfile);
        fclose(g_csvfile);
        g_csvfile = NULL;
        printf("  Results CSV : %s\n", g_csvpath);
    }

    if (g_errors > 0) {
        printf("\n  Error log (first %u):\n", g_errlog_idx);
        /* v5.13: offset/expected/got are hidden by default (raw data
         * unnecessary for the average user) - can be shown again via the
         * hidden menu code "1337" (expert mode, see g_expert_mode). The log
         * file always stays complete regardless. */
        if (g_expert_mode) {
            printf("  %-4s  %-15s  %-18s  %-18s  %-18s\n",
                   "T#", "Test", "Offset", "Expected", "Got");
            for (unsigned i = 0; i < g_errlog_idx; i++) {
                printf("  %-4d  %-15s  0x%016" PRIx64 "  0x%016" PRIx64
                       "  0x%016" PRIx64 "\n",
                       g_errlog[i].thread_id, g_errlog[i].test_name,
                       g_errlog[i].address_offset,
                       g_errlog[i].expected, g_errlog[i].actual);
            }
        } else {
            printf("  %-4s  %-15s\n", "T#", "Test");
            for (unsigned i = 0; i < g_errlog_idx; i++) {
                printf("  %-4d  %-15s\n",
                       g_errlog[i].thread_id, g_errlog[i].test_name);
            }
        }

        /* v0.8.15: aggregate only, no raw addresses or values - therefore
         * shown outside expert mode as well, and this is the part of the
         * error output an OC user can actually act on. */
        print_dq_analysis(g_errlog, g_errlog_idx, g_logfile);
    }

    if (g_logfile) {
        /* v0.10.1: ", aborted" inside the brackets keeps the RESULT: PASS/
         * FAIL prefix that the recovery check and log readers look for. */
        const char *ab = g_abort_logged ? ", aborted" : "";
        if (g_errors == 0)
            fprintf(g_logfile, "\nRESULT: PASS  (0 errors, %.0f s%s)\n",
                    total_elapsed, ab);
        else
            fprintf(g_logfile, "\nRESULT: FAIL  (%" PRIu64 " error(s), %.0f s%s)\n",
                    g_errors, total_elapsed, ab);
        pthread_mutex_lock(&g_mutex);   /* see log_abort_line() */
        fclose(g_logfile);
        g_logfile = NULL;
        pthread_mutex_unlock(&g_mutex);
        if (g_errors > 0)
            printf("  Log file    : %s\n", g_logpath);
    }
    g_run_done = 1;   /* releases a waiting console_ctrl_handler() */

    ram_free_buffer(buf, bufsize);
    free(ctxs); free(tids); free(works);

    return (g_errors > 0) ? 2 : 0;
}

/* After every run, also for the early returns of run_tests() (no RAM, failed
 * allocation): terminal back to normal, files closed, and the default signal
 * handlers again -- Ctrl+C or closing the window at the question after the
 * run or in the menu ends the program, as it did before the first run. */
static void run_cleanup(void)
{
    stop_key_end();
    if (g_csvfile) { fclose(g_csvfile); g_csvfile = NULL; }
    if (g_logfile) { fclose(g_logfile); g_logfile = NULL; }
    signal(SIGINT,  SIG_DFL);
    signal(SIGTERM, SIG_DFL);
#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
#else
    signal(SIGHUP,  SIG_DFL);
#endif
    printf(COL_SHOW_CURSOR);
}

/* =========================================================================
 * Command line
 * ========================================================================= */
/* Any option skips the menu and starts one run right away, without questions
 * before or after it, so scripts can evaluate the exit code. Everything else
 * is shared with the menu: preset_apply(), profile_load(), run_tests().
 *
 * Parsed by hand instead of getopt_long(): no hidden global state for the
 * unit tests, and no further runtime code in the .exe that needs its own
 * license text. The unlisted presets are deliberately not offered here. */
enum { CLI_RUN = 0, CLI_HELP, CLI_LIST, CLI_VERSION };

/* Exit codes 0-2 are those of run_tests(). */
#define CLI_EXIT_USAGE   1
#define CLI_EXIT_ABORTED 3

typedef struct {
    int         action;              /* CLI_RUN, ... */
    int         mem_pct;             /* 0 = not given, as the next three */
    int         test_secs;
    int         passes;
    int         ram_speed_mts;
    int         have_tests;
    int         tests[NUM_TESTS];    /* mask, only with have_tests */
    int         preset;              /* 1-5, 0 = not given */
    const char *profile;             /* NULL = not given */
    int         full_coverage;
    int         sound;
} CliOptions;

/* Index = preset number - 1, as in the menu. */
static const char *const CLI_PRESETS[] = {
    "quick", "standard", "overnight", "fclk", "non-fclk"
};
#define CLI_PRESET_COUNT ((int)(sizeof(CLI_PRESETS) / sizeof(CLI_PRESETS[0])))

static const struct {
    const char *sh, *lg;
    char        id;
    int         has_value;
} CLI_OPTS[] = {
    { "-m", "--mem",           'm', 1 },
    { "-d", "--duration",      'd', 1 },
    { "-p", "--passes",        'p', 1 },
    { "-T", "--tests",         'T', 1 },
    { NULL, "--preset",        'P', 1 },
    { NULL, "--profile",       'L', 1 },
    { NULL, "--ram-speed",     'r', 1 },
    { NULL, "--full-coverage", 'c', 0 },
    { NULL, "--sound",         's', 0 },
    { "-l", "--list",          'l', 0 },
    { "-h", "--help",          'h', 0 },
    { NULL, "--version",       'V', 0 },
};

static void cli_print_help(void)
{
    printf(
"RAMpage v%s - RAM stability tester\n"
"\n"
"Usage: rampage [options]\n"
"\n"
"Without options the interactive menu opens. With any option a single run\n"
"starts right away, without a question before or after it.\n"
"\n"
"Base configuration (one of them, default: --preset standard)\n"
"  --preset NAME       quick, standard, overnight, fclk, non-fclk (or 1-5)\n"
"  --profile NAME      Profiles/NAME.profile, saved with [11] in the menu\n"
"\n"
"Changes to it\n"
"  -m, --mem PCT       share of the free RAM in percent, 1-100\n"
"  -d, --duration SEC  seconds per test\n"
"  -p, --passes N      number of passes (Iterations in the menu)\n"
"  -T, --tests LIST    test names, indices and ranges separated by commas,\n"
"                      e.g. 0-4,13,HotRetain, or 'all'\n"
"\n"
"Independent of it\n"
"  --full-coverage     windowed tests walk through the whole buffer\n"
"  --sound             sound on a failed test and at the end of the run\n"
"  --ram-speed MTS     RAM frequency for the log header\n"
"\n"
"Information\n"
"  -l, --list          list the tests with index and name\n"
"  -h, --help          this text\n"
"  --version           program version\n"
"\n"
"Exit code: 0 = no errors, 1 = not started (options, RAM), 2 = memory errors\n"
"found, 3 = stopped early without an error so far.\n"
"Errorlogs/ and Profiles/ are relative to the current directory.\n",
        RAMPAGE_VERSION);
#ifdef _WIN32
    printf(
"Start it from a terminal with administrator rights, otherwise Windows opens a\n"
"separate window that closes at the end of the run.\n");
#endif
}

/* 1 = val is an integer in [lo, hi]. */
static int cli_parse_int(const char *val, int lo, int hi, int *out)
{
    int v;
    if (!parse_menu_choice(val, &v) || v < lo || v > hi) return 0;
    *out = v;
    return 1;
}

/* Test name -> index, upper/lower case ignored, -1 = unknown. */
static int cli_test_by_name(const char *name)
{
    for (int i = 0; i < NUM_TESTS; i++) {
        const char *a = name, *b = TESTS[i].name;
        while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0') return i;
    }
    return -1;
}

/* "all" or a comma list of names, indices and ranges into mask[]. Names,
 * because an index can move between versions and a name in a script then
 * still means the same test. Strict, unlike [8] in the menu: a script does
 * not see a warning, so one bad entry rejects the whole list.
 * Returns 1, or 0 with the reason in err. */
static int cli_parse_tests(const char *list, int *mask, char *err, size_t errsz)
{
    char buf[1024];

    for (int i = 0; i < NUM_TESTS; i++) mask[i] = 0;
    if (strlen(list) >= sizeof(buf)) {
        snprintf(err, errsz, "the test list is too long");
        return 0;
    }
    snprintf(buf, sizeof(buf), "%s", list);
    if (strcmp(trim_line(buf), "all") == 0) {
        for (int i = 0; i < NUM_TESTS; i++) mask[i] = 1;
        return 1;
    }

    for (char *next = buf; next; ) {
        char *tok = next;
        char *comma = strchr(tok, ',');
        next = comma ? comma + 1 : NULL;
        if (comma) *comma = '\0';
        tok = trim_line(tok);

        int from, to;
        char *dash = strchr(tok, '-');
        if (dash) {
            *dash = '\0';
            int ok = cli_parse_int(tok, 0, NUM_TESTS - 1, &from) &&
                     cli_parse_int(dash + 1, 0, NUM_TESTS - 1, &to) &&
                     from <= to;
            *dash = '-';
            if (!ok) {
                snprintf(err, errsz, "invalid test range '%.40s'", tok);
                return 0;
            }
        } else if (cli_parse_int(tok, 0, NUM_TESTS - 1, &from)) {
            to = from;
        } else {
            from = to = cli_test_by_name(tok);
            if (from < 0) {
                snprintf(err, errsz, "unknown test '%.40s' (see --list)", tok);
                return 0;
            }
        }
        for (int i = from; i <= to; i++) mask[i] = 1;
    }
    return 1;
}

/* Reads the arguments into *o. Returns 1, or 0 with the reason in err.
 * --help, --list and --version win over whatever follows them. */
static int cli_parse(int argc, char **argv, CliOptions *o, char *err, size_t errsz)
{
    const int nopts = (int)(sizeof(CLI_OPTS) / sizeof(CLI_OPTS[0]));

    memset(o, 0, sizeof(*o));
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *eq  = (strncmp(arg, "--", 2) == 0) ? strchr(arg, '=') : NULL;
        size_t      len = eq ? (size_t)(eq - arg) : strlen(arg);
        const char *val = "";
        int         k;

        for (k = 0; k < nopts; k++) {
            if (CLI_OPTS[k].sh && strcmp(arg, CLI_OPTS[k].sh) == 0) break;
            if (strlen(CLI_OPTS[k].lg) == len &&
                strncmp(arg, CLI_OPTS[k].lg, len) == 0) break;
        }
        if (k == nopts) {
            snprintf(err, errsz, "unknown option '%.40s'", arg);
            return 0;
        }
        if (CLI_OPTS[k].has_value) {
            if (eq) {
                val = eq + 1;
            } else if (i + 1 < argc) {
                val = argv[++i];
            } else {
                snprintf(err, errsz, "%s needs a value", CLI_OPTS[k].lg);
                return 0;
            }
        } else if (eq) {
            snprintf(err, errsz, "%s takes no value", CLI_OPTS[k].lg);
            return 0;
        }

        int ok = 1;
        switch (CLI_OPTS[k].id) {
        case 'h': o->action = CLI_HELP;    return 1;
        case 'l': o->action = CLI_LIST;    return 1;
        case 'V': o->action = CLI_VERSION; return 1;
        case 'c': o->full_coverage = 1;    break;
        case 's': o->sound = 1;            break;
        /* same limits as profile_load() */
        case 'm': ok = cli_parse_int(val, 1, 100, &o->mem_pct);           break;
        case 'd': ok = cli_parse_int(val, 1, 1000000, &o->test_secs);     break;
        case 'p': ok = cli_parse_int(val, 1, 1000000, &o->passes);        break;
        case 'r': ok = cli_parse_int(val, 1, 1000000, &o->ram_speed_mts); break;
        case 'L': o->profile = val; ok = profile_name_ok(val);            break;
        case 'T':
            if (!cli_parse_tests(val, o->tests, err, errsz)) return 0;
            o->have_tests = 1;
            break;
        case 'P':
            ok = cli_parse_int(val, 1, CLI_PRESET_COUNT, &o->preset);
            for (int n = 0; n < CLI_PRESET_COUNT && !ok; n++)
                if (strcmp(val, CLI_PRESETS[n]) == 0) { o->preset = n + 1; ok = 1; }
            break;
        }
        if (!ok) {
            snprintf(err, errsz, "invalid value '%.40s' for %s", val,
                     CLI_OPTS[k].lg);
            return 0;
        }
    }
    if (o->preset && o->profile) {
        snprintf(err, errsz, "--preset and --profile exclude each other");
        return 0;
    }
    return 1;
}

/* Resolves the options into a run configuration: preset or profile first, the
 * single values on top, regardless of their order on the command line. As
 * with [8] in the menu a changed value turns the Mode into "Custom".
 * Returns the Mode name, or NULL with the reason in err. */
static const char *cli_config(const CliOptions *o, int *mem_pct, int *passes,
                              int *test_secs, int *test_mask,
                              char *err, size_t errsz)
{
    const char *mode;

    if (o->profile) {
        int rc = profile_load(o->profile, mem_pct, passes, test_secs, test_mask);
        if (rc != PROFILE_OK) {
            snprintf(err, errsz, rc == PROFILE_MISSING
                     ? "profile '%s' not found in " PROFILE_DIR "/"
                     : "profile '%s' is not a valid RAMpage profile", o->profile);
            return NULL;
        }
        mode = profile_mode(o->profile);
    } else {
        mode = preset_apply(o->preset ? o->preset : 2, mem_pct, passes,
                            test_secs, test_mask);
    }

    if (o->mem_pct)   { *mem_pct   = o->mem_pct;   mode = "Custom"; }
    if (o->test_secs) { *test_secs = o->test_secs; mode = "Custom"; }
    if (o->passes)    { *passes    = o->passes;    mode = "Custom"; }
    if (o->have_tests) {
        for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = o->tests[i];
        set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */
        mode = "Custom";
    }
    return mode;
}

static int run_cli(int argc, char **argv)
{
    CliOptions  o;
    char        err[160] = "";
    const char *mode = NULL;
    int         mem_pct = 0, passes = 0, test_secs = 0;
    int         test_mask[NUM_TESTS] = { 0 };

    if (cli_parse(argc, argv, &o, err, sizeof(err))) {
        switch (o.action) {
        case CLI_HELP:    cli_print_help();                         return 0;
        case CLI_LIST:    print_test_list();                        return 0;
        case CLI_VERSION: printf("RAMpage v%s (%s)\n", RAMPAGE_VERSION,
                                 RAMPAGE_PLATFORM);                 return 0;
        }
        mode = cli_config(&o, &mem_pct, &passes, &test_secs, test_mask,
                          err, sizeof(err));
    }
    if (!mode) {
        fprintf(stderr, "rampage: %s\nSee --help for the options.\n", err);
        return CLI_EXIT_USAGE;
    }

    g_full_coverage = o.full_coverage;
    g_sound_alerts  = o.sound;
    /* Before the run, as in the menu: only the newest log is looked at, and
     * after this run that would no longer be the one of a crashed run. */
    recover_dq_analysis();

    int rc = run_tests(mem_pct, DEFAULT_THREADS, passes, test_secs, test_mask,
                       o.ram_speed_mts, mode);
    run_cleanup();
    /* A stopped run is not a pass, a script must be able to tell. */
    return (rc == 0 && g_interrupted) ? CLI_EXIT_ABORTED : rc;
}

int main(int argc, char **argv)
{
    ram_enable_ansi_console();
    if (argc > 1) return run_cli(argc, argv);

    int mem_pct       = DEFAULT_MEM_PERCENT;
    int nthreads      = DEFAULT_THREADS;
    int passes        = DEFAULT_PASSES;
    int test_secs     = DEFAULT_TEST_SECS;
    int ram_speed_mts = 0; /* 0 = unknown, otherwise edited manually in
                               run_interactive_menu() ([7]) */
    int test_mask[NUM_TESTS];
    const char *active_preset = "Standard Test"; /* v0.7.5: for the log header,
                                                      see the assignment below */

    for (int i = 0; i < NUM_TESTS; i++) test_mask[i] = 1;
    set_run_order(NULL, 0);   /* v0.9.0: index order, see g_run_order */

    int rc = 0;
    for (;;) {
        if (!run_interactive_menu(&mem_pct, &passes, &test_secs, test_mask,
                                   &ram_speed_mts, &active_preset))
            return rc;

        rc = run_tests(mem_pct, nthreads, passes, test_secs, test_mask,
                       ram_speed_mts, active_preset);

        run_cleanup();
        if (!ask_return_to_menu()) return rc;
    }
}
