/*
 * Unit tests for the pure logic in rampage.c ("make check").
 *
 * rampage.c is included as a whole (main renamed), so the static functions
 * are reachable without splitting the single-file program. Nothing here
 * touches RAM or starts a test: a call, a known answer, a verdict. This does
 * not replace the 30-test regression run -- that one shows whether the
 * program still works, these show whether the building blocks still compute
 * correctly (coverage, patterns, parsers, tables).
 *
 * Linux only. File tests run in a fresh temporary directory; the error log
 * corpus (Errorlogs/, optional) is only read.
 */
#define main rampage_main
#include "../rampage.c"
#undef main

#include <sys/types.h>

/* ---------------------------------------------------------------------- */
static int  g_checks = 0;
static int  g_fail   = 0;
static char g_root[512];   /* cwd at start = repo root */
static char g_tmp[600];    /* scratch directory of the file tests */

#define CHECK(cond) do {                                                   \
        g_checks++;                                                        \
        if (!(cond)) {                                                     \
            g_fail++;                                                      \
            printf("FAIL  %s:%d  %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                  \
    } while (0)

#define CHECK_INT(got, want) do {                                          \
        long long g_ = (long long)(got), w_ = (long long)(want);           \
        g_checks++;                                                        \
        if (g_ != w_) {                                                    \
            g_fail++;                                                      \
            printf("FAIL  %s:%d  %s = %lld, expected %lld\n",              \
                   __FILE__, __LINE__, #got, g_, w_);                      \
        }                                                                  \
    } while (0)

#define CHECK_STR(got, want) do {                                          \
        const char *g_ = (got), *w_ = (want);                              \
        g_checks++;                                                        \
        if (strcmp(g_, w_) != 0) {                                         \
            g_fail++;                                                      \
            printf("FAIL  %s:%d  %s = \"%s\", expected \"%s\"\n",          \
                   __FILE__, __LINE__, #got, g_, w_);                      \
        }                                                                  \
    } while (0)

static void write_profile(const char *name, const char *text);

static int test_index(const char *name)
{
    for (int i = 0; i < NUM_TESTS; i++)
        if (strcmp(TESTS[i].name, name) == 0) return i;
    return -1;
}

static int in_list(const char *name, const char *const *list)
{
    for (; *list; list++)
        if (strcmp(name, *list) == 0) return 1;
    return 0;
}

/* ---------------------------------------------------------------------- */
/* TESTS[] / DIAGNOSIS[] / presets: the rules that otherwise live in prose   */
/* ---------------------------------------------------------------------- */
static const char *const PHASE_NAMES[] = {
    "SSOSolid", "SSOFullSwing", "SSOVictim", "SSOCheck",
    "SubChPairHi", "SubChPairLo", "SubChPairSwHi", "SubChPairSwLo",
    "NTBurstFlushInv", "ActBurstAgg", NULL
};
/* Tests that log under a phase name instead of their own. */
static const char *const PHASE_TESTS[] = { "SSOToggle", "SubChannelPair", NULL };
/* Kept in DIAGNOSIS[] for older logs. */
static const char *const LEGACY_DIAG[] = { "REFIBoundary", "SSOSolidInv", NULL };

static void test_tests_table(void)
{
    CHECK_INT(NUM_TESTS, 30);
    for (int i = 0; i < NUM_TESTS; i++) {
        size_t len = strlen(TESTS[i].name);
        /* recover_dq_analysis() reads %15s into names[][16] */
        CHECK(len >= 1 && len <= 15);
        CHECK(TESTS[i].desc && TESTS[i].desc[0]);
        CHECK(TESTS[i].fn != NULL);
        for (int j = i + 1; j < NUM_TESTS; j++)
            CHECK(strcmp(TESTS[i].name, TESTS[j].name) != 0);
    }
}

static void test_diagnosis_table(void)
{
    /* every test is diagnosable under the name it logs */
    for (int i = 0; i < NUM_TESTS; i++) {
        if (in_list(TESTS[i].name, PHASE_TESTS)) continue;
        if (!diagnose_lookup(TESTS[i].name))
            printf("      no DIAGNOSIS[] entry for %s\n", TESTS[i].name);
        CHECK(diagnose_lookup(TESTS[i].name) != NULL);
    }
    for (int i = 0; PHASE_NAMES[i]; i++) {
        if (!diagnose_lookup(PHASE_NAMES[i]))
            printf("      no DIAGNOSIS[] entry for %s\n", PHASE_NAMES[i]);
        CHECK(diagnose_lookup(PHASE_NAMES[i]) != NULL);
        CHECK(strlen(PHASE_NAMES[i]) <= 15);
    }
    for (int i = 0; LEGACY_DIAG[i]; i++)
        CHECK(diagnose_lookup(LEGACY_DIAG[i]) != NULL);

    /* the SSOToggle phases are what sso_phase_name() really logs */
    for (int ph = 0; ph < 4; ph++)
        CHECK(diagnose_lookup(sso_phase_name(ph)) != NULL);

    /* no orphan entries (typo in a name = diagnosis never found) and no
     * duplicates */
    for (size_t i = 0; i < NUM_DIAGNOSIS; i++) {
        const char *n = DIAGNOSIS[i].name;
        int known = test_index(n) >= 0 || in_list(n, PHASE_NAMES) ||
                    in_list(n, LEGACY_DIAG);
        if (!known) printf("      unknown DIAGNOSIS[] name %s\n", n);
        CHECK(known);
        CHECK(strlen(n) <= 15);
        CHECK(DIAGNOSIS[i].cause && DIAGNOSIS[i].cause[0]);
        for (size_t j = i + 1; j < NUM_DIAGNOSIS; j++)
            CHECK(strcmp(n, DIAGNOSIS[j].name) != 0);
    }
}

static void test_families(void)
{
    CHECK_STR(dq_test_family("SSOSolid"),      "SSOToggle");
    CHECK_STR(dq_test_family("SSOFullSwing"),  "SSOToggle");
    CHECK_STR(dq_test_family("SSOVictim"),     "SSOToggle");
    CHECK_STR(dq_test_family("SSOCheck"),      "SSOToggle");
    CHECK_STR(dq_test_family("SubChPairHi"),   "SubChannelPair");
    CHECK_STR(dq_test_family("SubChPairSwLo"), "SubChannelPair");
    CHECK_STR(dq_test_family("TwoLaneSwLo"),   "SubChannelPair");
    CHECK_STR(dq_test_family("NTBurstFlushInv"), "NTBurstFlush");
    CHECK_STR(dq_test_family("SeqStormInv"),   "NTBurstFlush");
    CHECK_STR(dq_test_family("ActBurstAgg"),   "ActBurst");
    CHECK_STR(dq_test_family("ActBurst"),      "ActBurst");
    CHECK_STR(dq_test_family("RMWStorm"),      "RMWStorm");
    CHECK_STR(dq_test_family(NULL),            "?");
    /* every phase name resolves to a real test */
    for (int i = 0; PHASE_NAMES[i]; i++)
        CHECK(test_index(dq_test_family(PHASE_NAMES[i])) >= 0);
    /* HotRetain is not REFIBoundary: no mapping between the two */
    CHECK_STR(dq_test_family("REFIBoundary"), "REFIBoundary");
}

static void test_presets(void)
{
    static const char *const qd_want[] = {
        "BidirectFabric", "WriteFlood", "RMWStorm", "RandomRowMix",
        "SubChannelPair", "RowActSweep", "FalseShare", "LLCEvict",
        "AddrBitReverse", "HotRetain", "DependentChain", "RdRdStress",
        "SSOToggle", "PointerChase", "PartialWrite", NULL
    };
    static const char *const qd_not[] = {
        "TLBWalk", "SameBankCycle", "ProdCons", NULL
    };
    static const char *const fclk_want[] = {
        "FalseShare", "ProdCons", "CCDCross", "FabricFlood",
        "BidirectFabric", "SharedChain", NULL
    };
    static const char *const scaled_want[] = {
        "PartialWrite", "DependentChain", "PointerChase", "AddrBitReverse",
        "RandomRowMix", "RowActSweep", "FullRowConflict", "PMICLoadStep",
        "RowHopping", "ActBurst", "RdRdStress", NULL
    };

    /* Quick & Dirty: 15 distinct tests, exactly this set */
    CHECK_INT(QD_COUNT, 15);
    int seen[NUM_TESTS] = { 0 };
    int fclk_in_qd = 0, has_trefi = 0;
    for (int i = 0; i < QD_COUNT; i++) {
        int idx = QD_ORDER[i];
        CHECK(idx >= 0 && idx < NUM_TESTS);
        if (idx < 0 || idx >= NUM_TESTS) continue;
        CHECK(!seen[idx]);
        seen[idx] = 1;
        CHECK(in_list(TESTS[idx].name, qd_want));
        CHECK(!in_list(TESTS[idx].name, qd_not));
        fclk_in_qd += is_fclk_test(idx);
        if (strcmp(TESTS[idx].name, "HotRetain") == 0) has_trefi = 1;
    }
    for (int i = 0; qd_want[i]; i++)
        CHECK(test_index(qd_want[i]) >= 0 && seen[test_index(qd_want[i])]);
    CHECK(fclk_in_qd >= 2);   /* minimum: two FCLK tests ... */
    CHECK(has_trefi);         /* ... plus one tREFI test */

    /* the FCLK list follows the tests by name, not by a stale index */
    int nfclk = 0;
    for (int i = 0; i < NUM_TESTS; i++) {
        CHECK_INT(is_fclk_test(i), in_list(TESTS[i].name, fclk_want));
        nfclk += is_fclk_test(i);
    }
    CHECK_INT(nfclk, 6);

    /* size-scaled tests: the windowed ones plus AddrBitReverse/RdRdStress */
    int nscaled = 0;
    for (int i = 0; i < NUM_TESTS; i++) {
        CHECK_INT(test_is_size_scaled(i), in_list(TESTS[i].name, scaled_want));
        nscaled += test_is_size_scaled(i);
    }
    CHECK_INT(nscaled, 11);
}

static void test_run_order(void)
{
    static const int ok[] = { 5, 3, 9 };
    static const int bad[] = { 5, NUM_TESTS, 9 };

    set_run_order(ok, 3);
    CHECK_INT(g_run_order_n, 3);
    CHECK_INT(g_run_order[0], 5);
    CHECK_INT(g_run_order[2], 9);
    set_run_order(NULL, 0);
    CHECK_INT(g_run_order_n, 0);
    set_run_order(ok, 3);
    set_run_order(bad, 3);          /* out of range: cleared, not half-set */
    CHECK_INT(g_run_order_n, 0);
    set_run_order(ok, NUM_TESTS + 1);
    CHECK_INT(g_run_order_n, 0);
    set_run_order(ok, 0);
    CHECK_INT(g_run_order_n, 0);
}

/* The values of the listed presets, shared by the menu and --preset. */
static void test_preset_apply(void)
{
    static const struct {
        const char *mode;
        int secs, passes, ntests;
    } want[] = {
        { "Quick & Dirty",     120, 2, 15 },
        { "Standard Test",     150, 3, 30 },
        { "Overnight Burn-In", 180, 6, 30 },
        { "FCLK Tests",        300, 2,  6 },
        { "Non-FCLK Tests",    150, 3, 24 },
    };
    int mem, passes, secs, mask[NUM_TESTS];

    CHECK_INT(CLI_PRESET_COUNT, 5);
    for (int p = 1; p <= 5; p++) {
        mem = passes = secs = 0;
        for (int i = 0; i < NUM_TESTS; i++) mask[i] = 7;
        const char *mode = preset_apply(p, &mem, &passes, &secs, mask);
        CHECK(mode != NULL);
        if (!mode) continue;
        CHECK_STR(mode, want[p - 1].mode);
        CHECK_INT(mem, 90);
        CHECK_INT(secs, want[p - 1].secs);
        CHECK_INT(passes, want[p - 1].passes);
        int n = 0;
        for (int i = 0; i < NUM_TESTS; i++) {
            CHECK(mask[i] == 0 || mask[i] == 1);
            n += mask[i];
        }
        CHECK_INT(n, want[p - 1].ntests);
        /* only Quick & Dirty brings its own order, all others clear it */
        CHECK_INT(g_run_order_n, p == 1 ? QD_COUNT : 0);
    }
    CHECK(preset_apply(0, &mem, &passes, &secs, mask) == NULL);
    CHECK(preset_apply(6, &mem, &passes, &secs, mask) == NULL);
    CHECK(preset_apply(50, &mem, &passes, &secs, mask) == NULL);
}

/* ---------------------------------------------------------------------- */
/* Command line                                                             */
/* ---------------------------------------------------------------------- */
/* Splits a command line at blanks and parses it. */
static int cli(const char *cmd, CliOptions *o, char *err, size_t errsz)
{
    static char buf[512];
    char *argv[32];
    int   argc = 0;

    snprintf(buf, sizeof(buf), "rampage %s", cmd);
    for (char *t = strtok(buf, " "); t && argc < 32; t = strtok(NULL, " "))
        argv[argc++] = t;
    err[0] = '\0';
    return cli_parse(argc, argv, o, err, errsz);
}

static void test_cli_tests(void)
{
    int  mask[NUM_TESTS];
    char err[160], buf[128];

#define SEL(list, want) do {                                               \
        CHECK(cli_parse_tests(list, mask, err, sizeof(err)));              \
        format_test_mask(mask, buf, sizeof(buf));                          \
        CHECK_STR(buf, want);                                              \
    } while (0)
    SEL("all", "all");
    SEL("0-29", "all");
    SEL("0", "0");
    SEL("2,5,7", "2,5,7");
    SEL("7, 5 ,2", "2,5,7");
    SEL("0-4,13,26", "0,1,2,3,4,13,26");
    SEL("3-3", "3");
    SEL("2,2,1-3", "1,2,3");
    SEL("LLCEvict,sharedchain", "0,29");
    SEL("HotRetain,0-1", "0,1,14");
#undef SEL
    for (int i = 0; i < NUM_TESTS; i++) {
        CHECK_INT(cli_test_by_name(TESTS[i].name), i);
        CHECK(strchr(TESTS[i].name, '-') == NULL);   /* '-' marks a range */
    }

    static const char *const bad[] = {
        "", ",", "1,", ",1", "1,,2", "30", "-1", "4-0", "0-30", "1-", "1-2-3",
        "abc", "LLC", "LLCEvictX", "1 2", "all,1", "4294967297", NULL
    };
    for (int i = 0; bad[i]; i++) {
        err[0] = '\0';
        CHECK(!cli_parse_tests(bad[i], mask, err, sizeof(err)));
        CHECK(err[0] != '\0');
    }
    static char lng[2000];
    memset(lng, '1', sizeof(lng) - 1);
    CHECK(!cli_parse_tests(lng, mask, err, sizeof(err)));
}

static void test_cli_parse(void)
{
    CliOptions o;
    char       err[160];

    CHECK(cli("-m 80 -d 60 -p 4 -T 1,2", &o, err, sizeof(err)));
    CHECK_INT(o.action, CLI_RUN);
    CHECK_INT(o.mem_pct, 80);
    CHECK_INT(o.test_secs, 60);
    CHECK_INT(o.passes, 4);
    CHECK(o.have_tests && !o.tests[0] && o.tests[1] && o.tests[2]);
    CHECK_INT(o.preset, 0);
    CHECK(!o.full_coverage && !o.sound && !o.profile);

    CHECK(cli("--mem=70 --duration 90 --passes=2 --tests=all --full-coverage "
              "--sound --ram-speed 6000", &o, err, sizeof(err)));
    CHECK_INT(o.mem_pct, 70);
    CHECK_INT(o.test_secs, 90);
    CHECK_INT(o.passes, 2);
    CHECK_INT(o.ram_speed_mts, 6000);
    CHECK(o.have_tests && o.full_coverage && o.sound);

    static const char *const names[] = {
        "quick", "standard", "overnight", "fclk", "non-fclk"
    };
    for (int i = 0; i < 5; i++) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "--preset %s", names[i]);
        CHECK(cli(cmd, &o, err, sizeof(err)) && o.preset == i + 1);
        snprintf(cmd, sizeof(cmd), "--preset=%d", i + 1);
        CHECK(cli(cmd, &o, err, sizeof(err)) && o.preset == i + 1);
    }
    CHECK(cli("--profile My_1.x", &o, err, sizeof(err)));
    CHECK(o.profile && strcmp(o.profile, "My_1.x") == 0);

    CHECK(cli("--help", &o, err, sizeof(err)) && o.action == CLI_HELP);
    CHECK(cli("-m 5 -h --nope", &o, err, sizeof(err)) && o.action == CLI_HELP);
    CHECK(cli("-l", &o, err, sizeof(err)) && o.action == CLI_LIST);
    CHECK(cli("--version", &o, err, sizeof(err)) && o.action == CLI_VERSION);

    static const char *const bad[] = {
        "-x", "--nope", "quick", "-", "--", "--me 5", "--memory 5", "-m",
        "--mem", "-m 0", "-m 101", "-m abc", "-m 5x", "-m=5", "--mem=", "-d 0",
        "-d -5", "-p 0", "-p 1000001", "-T 30", "-T", "--preset 0",
        "--preset 6", "--preset 50", "--preset fast", "--preset",
        "--profile ../x", "--profile .x", "--ram-speed 0", "--sound=1",
        "--full-coverage=on", "--preset quick --profile a", NULL
    };
    for (int i = 0; bad[i]; i++) {
        int ok = cli(bad[i], &o, err, sizeof(err));
        if (ok) printf("      accepted: %s\n", bad[i]);
        CHECK(!ok);
        CHECK(err[0] != '\0');
    }
}

/* Runs in the scratch directory (profiles). */
static void test_cli_config(void)
{
    CliOptions  o;
    char        err[160], buf[128];
    int         mem, passes, secs, mask[NUM_TESTS];
    const char *mode;

#define CFG(cmd) (cli(cmd, &o, err, sizeof(err)) ?                         \
        cli_config(&o, &mem, &passes, &secs, mask, err, sizeof(err)) : NULL)
    /* no base given: the start configuration of the menu */
    mode = CFG("--sound");
    CHECK(mode && strcmp(mode, "Standard Test") == 0);
    CHECK(mem == 90 && secs == 150 && passes == 3);

    /* single values on top of the preset, in either order; the run order of
     * Quick & Dirty stays as long as the selection does */
    for (int k = 0; k < 2; k++) {
        mode = CFG(k ? "-p 5 --preset quick" : "--preset quick -p 5");
        CHECK(mode && strcmp(mode, "Custom") == 0);
        CHECK(mem == 90 && secs == 120 && passes == 5);
        CHECK_INT(g_run_order_n, QD_COUNT);
    }
    mode = CFG("--preset quick --full-coverage --ram-speed 6000");
    CHECK(mode && strcmp(mode, "Quick & Dirty") == 0);
    mode = CFG("--preset quick -T 0,29");
    CHECK(mode && strcmp(mode, "Custom") == 0);
    CHECK_INT(g_run_order_n, 0);
    format_test_mask(mask, buf, sizeof(buf));
    CHECK_STR(buf, "0,29");

    for (int i = 0; i < NUM_TESTS; i++) mask[i] = (i == 3 || i == 8);
    set_run_order(NULL, 0);
    CHECK(profile_save("cli", 44, 7, 33, mask));
    mode = CFG("--profile cli");
    CHECK(mode && strcmp(mode, "Profile: cli") == 0);
    CHECK(mem == 44 && secs == 33 && passes == 7);
    format_test_mask(mask, buf, sizeof(buf));
    CHECK_STR(buf, "3,8");
    mode = CFG("--profile cli -m 50");
    CHECK(mode && strcmp(mode, "Custom") == 0);
    CHECK(mem == 50 && secs == 33 && passes == 7);

    CHECK(CFG("--profile missing") == NULL);
    CHECK(strstr(err, "not found") != NULL);
    write_profile("broken", "nonsense\n");
    CHECK(CFG("--profile broken") == NULL);
    CHECK(strstr(err, "not a valid") != NULL);
#undef CFG
}

/* ---------------------------------------------------------------------- */
/* Small helpers                                                            */
/* ---------------------------------------------------------------------- */
static void test_parse_menu_choice(void)
{
    int v = 99;

    CHECK(parse_menu_choice("5", &v) && v == 5);
    CHECK(parse_menu_choice("  12  \n", &v) && v == 12);
    CHECK(parse_menu_choice("-3", &v) && v == -3);
    CHECK(parse_menu_choice("1337\r\n", &v) && v == 1337);
    v = 99;
    CHECK(!parse_menu_choice("", &v));
    CHECK(!parse_menu_choice("\n", &v));
    CHECK(!parse_menu_choice("   ", &v));
    CHECK(!parse_menu_choice("abc", &v));
    CHECK(!parse_menu_choice("-T 1,2,3", &v));   /* the CLI-syntax case */
    CHECK(!parse_menu_choice("1 2", &v));
    CHECK(!parse_menu_choice("4x", &v));
    CHECK(!parse_menu_choice("4294967297", &v)); /* must not wrap to 1 */
    CHECK(!parse_menu_choice("2147483648", &v));
    CHECK(!parse_menu_choice("-2147483649", &v));
    CHECK(!parse_menu_choice("99999999999999999999", &v));
    CHECK_INT(v, 99);                            /* untouched on failure */
    CHECK(parse_menu_choice("2147483647", &v) && v == INT_MAX);
    CHECK(parse_menu_choice("-2147483648", &v) && v == INT_MIN);
}

static void test_size_scale(void)
{
    const size_t ref = SIZE_SCALE_REF_BYTES;
    const size_t GiB = (size_t)1 << 30;

    CHECK_INT(size_scale_for(0, 1), 1);
    CHECK_INT(size_scale_for(ref, 1), 1);
    /* ceil(chunk / ref - 15 %): k = 1 up to 1.15 x ref, 2 up to 2.15 x ref */
    CHECK_INT(size_scale_for(ref + SIZE_SCALE_TOL_BYTES, 1), 1);
    CHECK_INT(size_scale_for(ref + SIZE_SCALE_TOL_BYTES + 1, 1), 2);
    CHECK_INT(size_scale_for(2 * ref, 1), 2);
    CHECK_INT(size_scale_for(2 * ref + SIZE_SCALE_TOL_BYTES, 1), 2);
    CHECK_INT(size_scale_for(2 * ref + SIZE_SCALE_TOL_BYTES + 1, 1), 3);
    CHECK_INT(size_scale_for(55 * GiB, 16), 1);           /* reference, 3.44 GiB / thread */
    CHECK_INT(size_scale_for(64 * GiB, 16), 1);           /* 4 GiB / thread, inside tol. */
    CHECK_INT(size_scale_for(167 * GiB, 32), 2);          /* 7950X, 192 GiB: 5.2 GiB / thread */
    CHECK_INT(size_scale_for(112 * GiB, 16), 2);          /* 7 GiB / thread */
    CHECK_INT(size_scale_for(128 * GiB, 16), 3);          /* 8 GiB / thread */
    CHECK_INT(size_scale_for(128 * GiB, 32), 1);          /* per thread, not per machine */
    CHECK_INT(size_scale_for(ref * 4, 0), 4);             /* 0 threads = 1 */
    CHECK_INT(size_scale_for(ref * 4, -3), 4);
    CHECK_INT(size_scale_for((size_t)-1, 1), INT_MAX);    /* no wrap */

    CHECK_INT(test_run_secs(test_index("LLCEvict"), 100, 3), 100);
    CHECK_INT(test_run_secs(test_index("PartialWrite"), 100, 3), 300);
    int mask[NUM_TESTS] = { 0 };
    mask[test_index("LLCEvict")] = mask[test_index("PartialWrite")] = 1;
    CHECK(planned_run_secs(mask, 100, 2, 3) == (100.0 + 300.0) * 2);
}

/* v0.11.4: thread regions start on a DRAM_ROW boundary at every thread
 * count, cover the whole buffer, and stay bit-identical to the old
 * bufsize / nthreads at power-of-two counts (comparability of older runs). */
static void test_thread_chunk(void)
{
    const size_t MiB2 = (size_t)2 << 20;
    int bad_align = 0, bad_cover = 0, bad_pow2 = 0;

    for (int n = 1; n <= 64; n++) {
        for (size_t k = 32; k < 32 + 3000; k++) {       /* 64 MiB ... ~6 GiB */
            size_t buf   = k * MiB2;
            size_t chunk = thread_chunk_bytes(buf, n);
            size_t last  = buf - (size_t)(n - 1) * chunk;
            if (chunk % DRAM_ROW) bad_align++;
            if (chunk > buf / (size_t)n || last < chunk ||
                last - chunk >= (size_t)n * DRAM_ROW) bad_cover++;
            if ((n & (n - 1)) == 0 && chunk != buf / (size_t)n) bad_pow2++;
        }
    }
    CHECK_INT(bad_align, 0);
    CHECK_INT(bad_cover, 0);
    CHECK_INT(bad_pow2, 0);
    /* 12 threads, 32 GiB: the old split gave 0xaaaaaaaa (682 mod 1024) */
    CHECK(thread_chunk_bytes((size_t)32 << 30, 12) == 0xaaaaa000);
    CHECK(thread_chunk_bytes(4096, 3) == 4096 / 3);    /* tiny: unrounded */
    CHECK(thread_chunk_bytes(1 << 20, 0) == 1 << 20);  /* 0 threads = 1 */
}

static void test_formatters(void)
{
    char buf[64];

    format_duration_hm(0, buf, sizeof(buf));       CHECK_STR(buf, "0m");
    format_duration_hm(-5, buf, sizeof(buf));      CHECK_STR(buf, "0m");
    format_duration_hm(29.9, buf, sizeof(buf));    CHECK_STR(buf, "0m");
    format_duration_hm(30, buf, sizeof(buf));      CHECK_STR(buf, "1m");
    format_duration_hm(59 * 60, buf, sizeof(buf)); CHECK_STR(buf, "59m");
    format_duration_hm(3600, buf, sizeof(buf));    CHECK_STR(buf, "1h 00m");
    format_duration_hm(5400, buf, sizeof(buf));    CHECK_STR(buf, "1h 30m");
    format_duration_hm(3.75 * 3600, buf, sizeof(buf)); CHECK_STR(buf, "3h 45m");

    format_speed_de_csv(12.34, buf, sizeof(buf));  CHECK_STR(buf, "12,3");
    format_speed_de_csv(0, buf, sizeof(buf));      CHECK_STR(buf, "0,0");
    format_speed_de_csv(1234.56, buf, sizeof(buf)); CHECK_STR(buf, "1234,6");

    int mask[NUM_TESTS];
    for (int i = 0; i < NUM_TESTS; i++) mask[i] = 1;
    format_test_mask(mask, buf, sizeof(buf));      CHECK_STR(buf, "all");
    for (int i = 0; i < NUM_TESTS; i++) mask[i] = 0;
    format_test_mask(mask, buf, sizeof(buf));      CHECK_STR(buf, "");
    mask[2] = mask[5] = mask[7] = 1;
    format_test_mask(mask, buf, sizeof(buf));      CHECK_STR(buf, "2,5,7");
    mask[29] = 1;
    format_test_mask(mask, buf, sizeof(buf));      CHECK_STR(buf, "2,5,7,29");
    for (int i = 0; i < NUM_TESTS; i++) mask[i] = 1;
    mask[0] = 0;                                   /* all but one */
    format_test_mask(mask, buf, sizeof(buf));
    CHECK(strncmp(buf, "1,2,3,", 6) == 0);
    for (size_t sz = 1; sz < 12; sz++) {           /* truncation stays inside */
        char small[16];
        memset(small, 'X', sizeof(small));
        format_test_mask(mask, small, sz);
        CHECK(memchr(small, '\0', sz) != NULL);
        CHECK(small[sz] == 'X' || sz >= sizeof(small));
    }
}

/* ---------------------------------------------------------------------- */
/* Address / pattern math                                                   */
/* ---------------------------------------------------------------------- */
static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void test_mix64(void)
{
    /* splitmix64 finalizer: a bijection, so consecutive seeds never collide */
    enum { N = 200000 };
    uint64_t *v = (uint64_t *)malloc(N * sizeof(uint64_t));
    CHECK(v != NULL);
    if (!v) return;
    for (int i = 0; i < N; i++) v[i] = mix64((uint64_t)i);
    int dup = 0;
    qsort(v, N, sizeof(uint64_t), cmp_u64);
    for (int i = 1; i < N; i++) dup += (v[i] == v[i - 1]);
    CHECK_INT(dup, 0);
    free(v);

    /* seed carries the pass in bit 16 and the test index in the low bits:
     * such seeds must not give window starts that overlap by 99.9 % */
    uint64_t span = 1000003;
    int same = 0;
    for (uint64_t t = 0; t < 30; t++)
        same += (mix64((1ULL << 16) | t) % span == mix64(t) % span);
    CHECK(same <= 1);
}

static void check_feistel_domain(uint64_t domain, uint64_t key)
{
    int      hb   = feistel_half_bits_for(domain);
    uint8_t *seen = (uint8_t *)calloc((size_t)domain, 1);
    int      ok   = 1;

    CHECK(seen != NULL);
    if (!seen) return;
    CHECK(hb >= 1);
    CHECK(((uint64_t)1 << (2 * hb)) >= domain);          /* range covers it */
    if (hb > 1) CHECK(((uint64_t)1 << (2 * (hb - 1))) < domain || domain < 4);
    for (uint64_t x = 0; x < domain; x++) {
        uint64_t y = feistel_permute(x, key, hb, domain);
        if (y >= domain || seen[y]) { ok = 0; break; }
        seen[y] = 1;
    }
    if (!ok) printf("      domain %" PRIu64 " key 0x%" PRIx64 "\n", domain, key);
    CHECK(ok);
    free(seen);
}

static void test_feistel(void)
{
    static const uint64_t domains[] = {
        1, 2, 3, 4, 5, 15, 16, 17, 63, 64, 65, 255, 256, 257, 1000, 4096,
        4097, 5000, 65535, 65536, 65537, 1048579
    };
    static const uint64_t keys[] = {
        0, 1, 0xDEADBEEFULL, 0x9E3779B97F4A7C15ULL, ~0ULL
    };

    /* permutation of exactly [0, domain), for every domain shape (odd,
     * power of two, power of two +/- 1) and key */
    for (size_t d = 0; d < sizeof(domains) / sizeof(domains[0]); d++)
        for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++)
            check_feistel_domain(domains[d], keys[k]);

    /* the bare network is a bijection on its full range */
    for (int hb = 1; hb <= 6; hb++) {
        uint64_t range = (uint64_t)1 << (2 * hb);
        uint8_t *seen  = (uint8_t *)calloc((size_t)range, 1);
        int      ok    = 1;
        CHECK(seen != NULL);
        if (!seen) continue;
        for (uint64_t x = 0; x < range; x++) {
            uint64_t y = feistel_encrypt(x, 0x1234ABCDULL, hb);
            if (y >= range || seen[y]) { ok = 0; break; }
            seen[y] = 1;
        }
        CHECK(ok);
        free(seen);
    }

    /* the key matters: different keys give different permutations */
    int hb = feistel_half_bits_for(1000), diff = 0;
    for (uint64_t x = 0; x < 1000; x++)
        diff += (feistel_permute(x, 1, hb, 1000) !=
                 feistel_permute(x, 2, hb, 1000));
    CHECK(diff > 900);
    /* ... and it is not the identity */
    int fixed = 0;
    for (uint64_t x = 0; x < 1000; x++)
        fixed += (feistel_permute(x, 7, hb, 1000) == x);
    CHECK(fixed < 50);

    CHECK_INT(feistel_half_bits_for(1), 1);
    CHECK_INT(feistel_half_bits_for(4), 1);
    CHECK_INT(feistel_half_bits_for(5), 2);
    CHECK_INT(feistel_half_bits_for(16), 2);
    CHECK_INT(feistel_half_bits_for(17), 3);

    /* DependentChain/PointerChase window (2^26 words): domain == window,
     * i.e. zero cycle-walking rejection. 48M would land in the same
     * domain with 25 % rejection. */
    CHECK_INT(feistel_half_bits_for((uint64_t)1 << 26), 13);
    CHECK_INT(feistel_half_bits_for(48ULL << 20), 13);
    /* PointerChase/DependentChain line domain (2^23 lines): 2^24, i.e.
     * 50 % rejection, accepted (cross-checked at timing edges, v0.12.0). */
    CHECK_INT(feistel_half_bits_for((uint64_t)1 << 23), 12);
}

static void test_bit_reverse(void)
{
    CHECK_INT(bit_reverse(1, 3), 4);
    CHECK_INT(bit_reverse(6, 3), 3);
    CHECK_INT(bit_reverse(0, 10), 0);
    CHECK_INT(bit_reverse(1, 1), 1);
    CHECK_INT(rampage_rev64(1), (long long)0x8000000000000000ULL);
    for (int bits = 1; bits <= 16; bits++) {
        size_t range = (size_t)1 << bits;
        uint8_t *seen = (uint8_t *)calloc(range, 1);
        int ok = 1;
        CHECK(seen != NULL);
        if (!seen) continue;
        for (size_t x = 0; x < range; x++) {
            size_t y = bit_reverse(x, bits);
            if (y >= range || seen[y] || bit_reverse(y, bits) != x) {
                ok = 0;
                break;
            }
            seen[y] = 1;
        }
        CHECK(ok);
        free(seen);
    }
}

/* Independent model of what the RMW loops do to a word. phase 0: XOR,
 * 1: ADD, 2: AND ~key then XOR key, 3: XOR then XOR. */
static uint64_t rmw_apply(int phase, int sub, uint64_t v, uint64_t key)
{
    switch (phase) {
    case 0: return v ^ key;
    case 1: return v + key;
    case 2: return sub == 0 ? (v & ~key) : (v ^ key);
    default: return v ^ key;
    }
}

/* v0.12.1: SoakRetain. A thread soaks when (thread_id + iter) is even;
 * over its next four soaks it rests with all four patterns, whatever the
 * parity of its id and wherever it starts. */
static void test_soak_phase(void)
{
    for (int tid = 0; tid < 2; tid++) {
        for (uint64_t start = 0; start < 16; start++) {
            int seen = 0, soaks = 0;
            for (uint64_t it = start; soaks < 4; it++) {
                if (((tid + (int)it) & 1) != 0) continue;
                seen |= 1 << soakretain_phase(it);
                soaks++;
            }
            CHECK(seen == 0xF);
        }
    }
}

/* v0.12.1: RowHopping. Both parities within 32 iterations, 16 in a row,
 * and the second pass starts with the other one. */
static void test_rowhopping_parity(void)
{
    for (int pass = 0; pass < 4; pass++) {
        int seen = 0;
        for (uint64_t it = 0; it < 32; it++) {
            size_t par = rowhopping_parity(it, pass);
            CHECK(par <= 1);
            CHECK(par == rowhopping_parity(it & ~(uint64_t)15, pass));
            seen |= 1 << par;
        }
        CHECK(seen == 3);
        CHECK(rowhopping_parity(0, pass) != rowhopping_parity(0, pass + 1));
    }
}

/* v0.12.1: ProdCons/CCDCross pre-check. pc_expect() accepts every valid
 * payload and rejects single bit flips in either half. */
static void test_pc_expect(void)
{
    uint64_t key = 0xCAFEBABE12345678ULL;
    for (uint64_t idx = 0; idx < 64; idx++)
        for (uint64_t seq = 0; seq < 64; seq++) {
            uint64_t v = pc_payload(seq * 977, idx, key);
            CHECK(pc_expect(v, idx, key) == v);
            for (int b = 0; b < 64; b += 7)
                CHECK(pc_expect(v ^ (1ULL << b), idx, key) != (v ^ (1ULL << b)));
        }
}

/* v0.12.0: SSOVictim rotation. The victim is the one bit that is set in
 * both beats of a word (the dropped neighbour is low in both). */
static uint32_t sso_victim_of(size_t word, uint32_t rot)
{
    uint64_t w = sso_word(2, word, rot);
    uint32_t both = (uint32_t)w & (uint32_t)(w >> 32);
    return (uint32_t)__builtin_ctz(both) | (__builtin_popcount(both) == 1 ? 0u : 64u);
}

static void test_sso_victim(void)
{
    /* rot 0 is the old assignment: victim = line index & 31 */
    for (size_t line = 0; line < 64; line++)
        CHECK_INT(sso_victim_of(line * 8, 0), (int)(line & 31));

    /* 8 visits x 4 passes hit all 32 rotations exactly once */
    uint32_t seen = 0;
    for (int pass = 1; pass <= 4; pass++)
        for (uint64_t v = 0; v < 8; v++)
            seen |= 1u << sso_victim_rot(v, pass);
    CHECK(seen == 0xFFFFFFFFu);

    /* address bit 8 (index bit 2, the AM5 channel) flips on the second
     * visit of the first pass: both channels see both halves at once */
    CHECK((sso_victim_rot(0, 1) ^ sso_victim_rot(1, 1)) & 4u);

    /* the first eight visits of a pass cover index bits 2..4 completely */
    for (int pass = 1; pass <= 4; pass++) {
        uint32_t hi = 0;
        for (uint64_t v = 0; v < 8; v++)
            hi |= 1u << (sso_victim_rot(v, pass) >> 2);
        CHECK(hi == 0xFFu);
    }

    /* every line sees all 32 victims over 4 passes, inside one burst the
     * eight words keep the same victim, and the other phases ignore rot */
    for (size_t line = 0; line < 32; line++) {
        uint32_t lines_seen = 0;
        for (int pass = 1; pass <= 4; pass++)
            for (uint64_t v = 0; v < 8; v++) {
                uint32_t rot = sso_victim_rot(v, pass);
                uint32_t vic = sso_victim_of(line * 8, rot);
                CHECK(vic < 32);
                lines_seen |= 1u << (vic & 31);
                CHECK_INT(sso_victim_of(line * 8 + 7, rot), (int)vic);
            }
        CHECK(lines_seen == 0xFFFFFFFFu);
    }
    for (int ph = 0; ph < 4; ph++) {
        if (ph == 2) continue;
        for (size_t w = 0; w < 16; w++)
            CHECK(sso_word(ph, w, 0) == sso_word(ph, w, 21));
    }
}

static void test_rmwstorm_expected(void)
{
    const uint64_t init = 0x0123456789ABCDEFULL, key = 0xF0F0F0F00FF0FF00ULL;
    const size_t   n    = 6;

    for (int phase = 0; phase < 4; phase++) {
        int nsub = (phase >= 2) ? 2 : 1;
        for (int stage = 0; stage <= nsub; stage++) {
            for (size_t done = 0; done <= n; done++) {
                for (size_t i = 0; i < n; i++) {
                    uint64_t v = init;
                    /* completed sub-loops hit every word, the entered one
                     * only the first `done` words */
                    for (int s = 1; s <= stage; s++)
                        if (s < stage || i < done)
                            v = rmw_apply(phase, s - 1, v, key);
                    uint64_t got = rmwstorm_expected(phase, stage, done, i,
                                                     init, key);
                    if (got != v)
                        printf("      phase %d stage %d done %zu i %zu\n",
                               phase, stage, done, i);
                    CHECK(got == v);
                }
            }
        }
    }
    /* a completed iteration */
    CHECK(rmwstorm_expected(0, 1, n, 0, init, key) == (init ^ key));
    CHECK(rmwstorm_expected(1, 1, n, 0, init, key) == init + key);
    CHECK(rmwstorm_expected(2, 2, n, 0, init, key) == ((init & ~key) | key));
    CHECK(rmwstorm_expected(3, 2, n, 0, init, key) == init);   /* XOR twice */
    /* nothing entered yet: untouched */
    CHECK(rmwstorm_expected(2, 0, 0, 3, init, key) == init);
}

static void test_binom_tail(void)
{
    CHECK(dq_binom_tail(10, 0, 0.5) == 1.0);
    CHECK(dq_binom_tail(10, 11, 0.5) == 0.0);
    CHECK(dq_binom_tail(10, 3, 1.0) == 1.0);
    CHECK(dq_binom_tail(10, 3, 0.0) == 0.0);
    CHECK(fabs(dq_binom_tail(10, 10, 0.5) - 1.0 / 1024) < 1e-12);
    CHECK(fabs(dq_binom_tail(10, 5, 0.5) - 0.623046875) < 1e-12);
    CHECK(fabs(dq_binom_tail(1, 1, 0.3) - 0.3) < 1e-12);
    CHECK(fabs(dq_binom_tail(20, 1, 0.1) - (1 - pow(0.9, 20))) < 1e-12);
    double prev = 2.0;
    for (unsigned k = 0; k <= 30; k++) {          /* monotone in k */
        double t = dq_binom_tail(30, k, 0.4);
        CHECK(t <= prev && t >= 0.0 && t <= 1.0);
        prev = t;
    }
}

/* ---------------------------------------------------------------------- */
/* Error log: file name key and ERROR line                                  */
/* ---------------------------------------------------------------------- */
static void test_errorlog_name_key(void)
{
    CHECK(errorlog_name_key("errorlog_171026_2259.log") == 261017225901ULL);
    CHECK(errorlog_name_key("errorlog_171026_2259_2.log") == 261017225902ULL);
    CHECK(errorlog_name_key("errorlog_171026_2259_99.log") == 261017225999ULL);
    CHECK(errorlog_name_key("errorlog_171026_2259_1.log") == 0);
    CHECK(errorlog_name_key("errorlog_171026_2259_100.log") == 0);
    CHECK(errorlog_name_key("errorlog_171026_2259.csv") == 0);
    CHECK(errorlog_name_key("errorlog_171026_2259.log.bak") == 0);
    CHECK(errorlog_name_key("xerrorlog_171026_2259.log") == 0);
    CHECK(errorlog_name_key("timing_171026_2259.log") == 0);
    CHECK(errorlog_name_key("errorlog_17_2259.log") == 0);
    CHECK(errorlog_name_key("") == 0);
    /* sorts by date, not by the day-first spelling in the name */
    CHECK(errorlog_name_key("errorlog_010127_0000.log") >
          errorlog_name_key("errorlog_311226_2359.log"));
    CHECK(errorlog_name_key("errorlog_010626_0000.log") >
          errorlog_name_key("errorlog_020526_0000.log"));
    CHECK(errorlog_name_key("errorlog_171026_2300.log") >
          errorlog_name_key("errorlog_171026_2259_9.log"));
    CHECK(errorlog_name_key("errorlog_171026_2259_3.log") >
          errorlog_name_key("errorlog_171026_2259.log"));
}

/* v0.12.1: which logs still need ProdCons/CCDCross caught by name. */
static void test_errorlog_legacy(void)
{
    int l = 1;
    errorlog_legacy_recon("Mode: Quick & Dirty\n", &l);   CHECK_INT(l, 1);
    errorlog_legacy_recon("RAMpage: v0.9.8 (Linux)\n", &l); CHECK_INT(l, 1);
    errorlog_legacy_recon("RAMpage: v0.8.15 (Linux)\n", &l); CHECK_INT(l, 1);
    errorlog_legacy_recon("RAMpage: v0.9.9 (Linux)\n", &l); CHECK_INT(l, 0);
    errorlog_legacy_recon("RAMpage: v0.12.1 (Windows)\n", &l); CHECK_INT(l, 0);
    errorlog_legacy_recon("RAMpage: v0.10.0 (Linux)\n", &l); CHECK_INT(l, 0);
}

/* v0.12.1: pc_recover() pins down the original slot word for every
 * corruption inside one byte lane, in either half, and refuses a
 * corruption across lanes instead of guessing. */
static void test_pc_recover(void)
{
    uint64_t x = 0x243F6A8885A308D3ULL, out;
    int ok_lane = 1, ok_cross = 1;
    for (int k = 0; k < 4000; k++) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        uint64_t key = x ^ 0xCAFEBABE00000000ULL;
        uint64_t idx = (x >> 20) % 3000000;
        uint64_t w   = pc_payload(x >> 7, idx, key);
        int      lane = (int)(x >> 61) & 7;            /* 0-3 low, 4-7 high */
        uint64_t v    = ((x >> 40) & 0xFF) | 1;        /* nonzero */
        uint64_t bad  = w ^ (v << (8 * lane));
        if (!pc_recover(bad, idx, key, &out) || out != w) ok_lane = 0;
        /* two lanes of the sequence half: refused or, if ever, right */
        uint64_t bad2 = w ^ 0x0101ULL ^ (v << 16);
        if (pc_recover(bad2, idx, key, &out) && out != w) ok_cross = 0;
    }
    CHECK(ok_lane);
    CHECK(ok_cross);
    /* the 3-bit lane-1 flip of the 21.12. package (DQ8, DQ14, DQ15) */
    {
        uint64_t key = 0x5555AAAA12345678ULL, w = pc_payload(1344, 77, key);
        CHECK(pc_recover(w ^ 0xC100ULL, 77, key, &out) && out == w);
    }
}

static void test_parse_error_line(void)
{
    Error e;
    char  name[16];

    /* plain line with re-read result */
    CHECK(parse_error_line(
        "ERROR  T7   RMWStorm        offset=0x0000000010b98ea0  "
        "exp=0x321b00969a58d20d  got=0x321b00969858d20d  rr=3/1/0\n", &e, name, 0));
    CHECK_STR(e.test_name, "RMWStorm");
    CHECK_INT(e.thread_id, 7);
    CHECK(e.address_offset == 0x10b98ea0ULL);
    CHECK(e.expected == 0x321b00969a58d20dULL);
    CHECK(e.actual == 0x321b00969858d20dULL);
    CHECK_INT(e.exp_reconstructed, 0);
    CHECK_INT(e.rr_n, 4);
    CHECK_INT(e.rr_ok, 3);
    CHECK_INT(e.rr_same, 1);
    CHECK(dq_usable(&e));

    /* old log without re-read field */
    CHECK(parse_error_line(
        "ERROR  T0   TwoLaneSwLo     offset=0x0000000000000040  "
        "exp=0x0000000000000000  got=0x0000000000000100\n", &e, name, 0));
    CHECK_STR(e.test_name, "TwoLaneSwLo");
    CHECK_INT(e.rr_n, 0);

    /* reconstructed expectation, two spellings */
    CHECK(parse_error_line(
        "ERROR  T12  FalseShare      offset=0x0000000000001000  "
        "exp~=0x00000000000000ff  got=0x00000000000000fe\n", &e, name, 0));
    CHECK_INT(e.exp_reconstructed, 1);
    CHECK(e.expected == 0xffULL);
    CHECK(!dq_usable(&e));
    CHECK(parse_error_line(
        "ERROR  T1   ProdCons        offset=0x0000000000000008  "
        "exp=0x0000000000000001  got=0x0000000000000003\n", &e, name, 1));
    CHECK_INT(e.exp_reconstructed, 1);   /* pre-v0.9.9 logs, by name */
    CHECK(parse_error_line(
        "ERROR  T1   CCDCross        offset=0x0000000000000008  "
        "exp=0x0000000000000001  got=0x0000000000000003\n", &e, name, 1));
    CHECK_INT(e.exp_reconstructed, 1);
    /* since v0.12.1 an exact value (pc_recover()) carries no `~` */
    CHECK(parse_error_line(
        "ERROR  T1   ProdCons        offset=0x0000000000000008  "
        "exp=0x0000000000000001  got=0x0000000000000003\n", &e, name, 0));
    CHECK_INT(e.exp_reconstructed, 0);
    CHECK(dq_usable(&e));
    CHECK(parse_error_line(
        "ERROR  T1   ProdCons        offset=0x0000000000000008  "
        "exp~=0x0000000000000001  got=0x0000000000000003\n", &e, name, 0));
    CHECK_INT(e.exp_reconstructed, 1);

    /* identical values are not usable */
    CHECK(parse_error_line(
        "ERROR  T2   LLCEvict        offset=0x0000000000000000  "
        "exp=0x00000000000000aa  got=0x00000000000000aa\n", &e, name, 0));
    CHECK(!dq_usable(&e));

    /* implausible re-read counts are dropped, the line stays valid */
    CHECK(parse_error_line(
        "ERROR  T2   LLCEvict        offset=0x0000000000000000  "
        "exp=0x1  got=0x2  rr=200/100/10\n", &e, name, 0));
    CHECK_INT(e.rr_n, 0);

    /* longest name that fits */
    CHECK(parse_error_line(
        "ERROR  T3   NTBurstFlushInv offset=0x0000000000000000  "
        "exp=0x1  got=0x2\n", &e, name, 0));
    CHECK_STR(e.test_name, "NTBurstFlushInv");

    /* damaged lines */
    CHECK(!parse_error_line("ERROR  T3   RMWStorm\n", &e, name, 0));
    CHECK(!parse_error_line(
        "ERROR  T3   RMWStorm offset=0x0  exp=0x1\n", &e, name, 0));     /* no got */
    CHECK(!parse_error_line(
        "ERROR  T3   RMWStorm offset=0x0  got=0x2\n", &e, name, 0));     /* no exp */
    CHECK(!parse_error_line(
        "ERROR  T3   RMWStorm offset=0x0  exp=1  got=0x2\n", &e, name, 0)); /* no 0x */
    CHECK(!parse_error_line(
        "ERROR  Tx   RMWStorm offset=0x0  exp=0x1  got=0x2\n", &e, name, 0));
    CHECK(!parse_error_line(
        "ERROR  T3   AVeryLongTestNameOver15 offset=0x0  exp=0x1  got=0x2\n",
        &e, name, 0));
    CHECK(!parse_error_line("", &e, name, 0));
    CHECK(!parse_error_line("RESULT: FAIL\n", &e, name, 0));
}

/* v0.12.1: where an unfinished run stood (START lines + per-test blocks). The
 * START line is built with the writer's own format, so the two cannot drift
 * apart unnoticed. */
static void trace_lines(RunTrace *rt, const char *const *lines)
{
    memset(rt, 0, sizeof(*rt));
    for (; *lines; lines++) run_trace_line(rt, *lines);
}

static void test_run_trace(void)
{
    RunTrace rt;
    char     a[128], b[128], txt[160];

    snprintf(a, sizeof(a), START_LINE_FMT, "FabricFlood", 2, 3,
             "2026-12-05 14:03:12");
    snprintf(b, sizeof(b), START_LINE_FMT, "BidirectFabric", 2, 3,
             "2026-12-05 14:05:44");

    /* no START line (log before 0.12.1): nothing to say */
    {
        const char *l[] = { "RAMpage: v0.12.0 (Linux)\n",
                            "Test       : FabricFlood\n", NULL };
        trace_lines(&rt, l);
        run_trace_text(&rt, txt, sizeof(txt));
        CHECK_STR(txt, "");
    }
    /* cut off inside a test */
    {
        const char *l[] = { a, NULL };
        trace_lines(&rt, l);
        CHECK_STR(rt.name, "FabricFlood");
        CHECK_STR(rt.started, "2026-12-05 14:03:12");
        CHECK_INT(rt.pass, 2);
        CHECK_INT(rt.passes, 3);
        CHECK_INT(rt.finished, 0);
        run_trace_text(&rt, txt, sizeof(txt));
        CHECK_STR(txt, "Last test: FabricFlood, pass 2/3, started "
                       "2026-12-05 14:03:12 - it did not finish.");
    }
    /* cut off between two tests: the block of the started test followed */
    {
        const char *l[] = {
            a, "ERROR  T3   FabricFlood      offset=0x0  exp=0x1  got=0x2\n",
            "==================================================\n",
            "Test       : FabricFlood\n", "Duration   : 150 s\n", NULL };
        trace_lines(&rt, l);
        CHECK_INT(rt.finished, 1);
        run_trace_text(&rt, txt, sizeof(txt));
        CHECK_STR(txt, "Last test: FabricFlood, pass 2/3, started "
                       "2026-12-05 14:03:12 - it finished, the next one "
                       "never started.");
    }
    /* a newer START resets the finished flag; a block of another test or a
     * SKIP line does not set it */
    {
        const char *l[] = { a, "Test       : FabricFlood\n", b,
                            "SKIP   --    CCDCross         single CCD\n",
                            "Test       : FabricFlood\n", NULL };
        trace_lines(&rt, l);
        CHECK_STR(rt.name, "BidirectFabric");
        CHECK_INT(rt.finished, 0);
    }
    /* the column header and the results table do not count as a block */
    {
        const char *l[] = { a,
            "STATUS  T#    Test             Offset\n",
            "  Test             Errors\n", NULL };
        trace_lines(&rt, l);
        CHECK_INT(rt.finished, 0);
    }
    /* longest test name, two-digit passes */
    {
        snprintf(a, sizeof(a), START_LINE_FMT, "NTBurstFlushInv", 10, 12,
                 "2026-12-31 23:59:59");
        const char *l[] = { a, NULL };
        trace_lines(&rt, l);
        CHECK_STR(rt.name, "NTBurstFlushInv");
        CHECK_INT(rt.pass, 10);
        CHECK_INT(rt.passes, 12);
        CHECK_STR(rt.started, "2026-12-31 23:59:59");
    }
}

/* v0.12.1: mode line of the RESULTS box. The listed presets carry their menu
 * number; Custom, profiles and the unlisted Timing Sweep never a number. */
static void test_format_mode(void)
{
    char m[96];

    format_mode("Quick & Dirty", m, sizeof(m));     CHECK_STR(m, "1 - Quick & Dirty");
    format_mode("Standard Test", m, sizeof(m));     CHECK_STR(m, "2 - Standard Test");
    format_mode("Overnight Burn-In", m, sizeof(m)); CHECK_STR(m, "3 - Overnight Burn-In");
    format_mode("FCLK Tests", m, sizeof(m));        CHECK_STR(m, "4 - FCLK Tests");
    format_mode("Non-FCLK Tests", m, sizeof(m));    CHECK_STR(m, "5 - Non-FCLK Tests");
    format_mode("Custom", m, sizeof(m));            CHECK_STR(m, "Custom");
    format_mode("Timing Sweep", m, sizeof(m));      CHECK_STR(m, "Timing Sweep");
    format_mode("Profile: tRFC", m, sizeof(m));     CHECK_STR(m, "Profile: tRFC");
}

/* Every ERROR line of the local error log corpus must parse. Errorlogs/ is
 * not in the repo; without it this does nothing. */
static int g_corpus_lines, g_corpus_bad, g_corpus_files;

static void scan_corpus(const char *dir, int depth)
{
    DIR           *d = opendir(dir);
    struct dirent *e;

    if (!d) return;
    while ((e = readdir(d)) != NULL) {
        char        path[1024];
        struct stat st;
        size_t      len = strlen(e->d_name);

        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 4) scan_corpus(path, depth + 1);
        } else if (len > 4 && strcmp(e->d_name + len - 4, ".log") == 0) {
            FILE *f = fopen(path, "r");
            char  line[512];
            int   legacy = 1;
            if (!f) continue;
            g_corpus_files++;
            while (fgets(line, sizeof(line), f)) {
                Error ev;
                char  nm[16];
                errorlog_legacy_recon(line, &legacy);
                if (strncmp(line, "ERROR ", 6) != 0) continue;
                g_corpus_lines++;
                if (!parse_error_line(line, &ev, nm, legacy)) {
                    g_corpus_bad++;
                    if (g_corpus_bad <= 5) printf("      %s\n      %s", path, line);
                }
            }
            fclose(f);
        }
    }
    closedir(d);
}

static void test_corpus(void)
{
    char dir[600];

    snprintf(dir, sizeof(dir), "%s/Errorlogs", g_root);
    scan_corpus(dir, 0);
    if (g_corpus_files == 0) {
        printf("      (no Errorlogs/ corpus here, skipped)\n");
        return;
    }
    printf("      corpus: %d logs, %d ERROR lines\n", g_corpus_files,
           g_corpus_lines);
    CHECK_INT(g_corpus_bad, 0);
}

/* ---------------------------------------------------------------------- */
/* Profiles                                                                 */
/* ---------------------------------------------------------------------- */
static void test_profile_helpers(void)
{
    char line[64];
    int  out[NUM_TESTS];

    CHECK(profile_name_ok("quick"));
    CHECK(profile_name_ok("Over-night_2.v1"));
    CHECK(profile_name_ok("a"));
    CHECK(!profile_name_ok(""));
    CHECK(!profile_name_ok(".hidden"));
    CHECK(!profile_name_ok(".."));
    CHECK(!profile_name_ok("a/b"));
    CHECK(!profile_name_ok("a\\b"));
    CHECK(!profile_name_ok("a b"));
    CHECK(!profile_name_ok("a;b"));          /* CSV separator */
    CHECK(!profile_name_ok("Profil\xC3\xA4"));
    CHECK(profile_name_ok("12345678901234567890123456789012"));   /* 32 */
    CHECK(!profile_name_ok("123456789012345678901234567890123")); /* 33 */

    snprintf(line, sizeof(line), "  \t abc def \r\n");
    CHECK_STR(trim_line(line), "abc def");
    snprintf(line, sizeof(line), "\n");
    CHECK_STR(trim_line(line), "");

    char list[64];
    snprintf(list, sizeof(list), "3,1,29");
    CHECK_INT(profile_parse_list(list, out, NUM_TESTS), 3);
    CHECK(out[0] == 3 && out[1] == 1 && out[2] == 29);
    snprintf(list, sizeof(list), "3, 1");            /* blank after comma */
    CHECK_INT(profile_parse_list(list, out, NUM_TESTS), 2);
    snprintf(list, sizeof(list), "3,3");             /* duplicate */
    CHECK_INT(profile_parse_list(list, out, NUM_TESTS), -1);
    snprintf(list, sizeof(list), "30");              /* out of range */
    CHECK_INT(profile_parse_list(list, out, NUM_TESTS), -1);
    snprintf(list, sizeof(list), "-1");
    CHECK_INT(profile_parse_list(list, out, NUM_TESTS), -1);
    snprintf(list, sizeof(list), "1,x");
    CHECK_INT(profile_parse_list(list, out, NUM_TESTS), -1);
    snprintf(list, sizeof(list), "1,2,3");           /* more than max */
    CHECK_INT(profile_parse_list(list, out, 2), -1);
    snprintf(list, sizeof(list), "1;2");
    CHECK_INT(profile_parse_list(list, out, NUM_TESTS), -1);

    profile_path(line, sizeof(line), "quick");
    CHECK_STR(line, "Profiles/quick.profile");
}

static void write_profile(const char *name, const char *text)
{
    char path[160];
    FILE *f;

    ram_ensure_dir(PROFILE_DIR);
    profile_path(path, sizeof(path), name);
    f = fopen(path, "w");
    CHECK(f != NULL);
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static void test_profile_roundtrip(void)
{
    int mem = 0, secs = 0, passes = 0;
    int mask_in[NUM_TESTS] = { 0 }, mask_out[NUM_TESTS];

    mask_in[0] = mask_in[7] = mask_in[14] = mask_in[29] = 1;
    set_run_order(NULL, 0);
    CHECK(profile_save("rt_plain", 85, 3, 150, mask_in));
    CHECK_INT(profile_load("rt_plain", &mem, &passes, &secs, mask_out),
              PROFILE_OK);
    CHECK_INT(mem, 85);
    CHECK_INT(passes, 3);
    CHECK_INT(secs, 150);
    CHECK(memcmp(mask_in, mask_out, sizeof(mask_in)) == 0);
    CHECK_INT(g_run_order_n, 0);

    /* with an explicit run order, the Quick & Dirty way */
    int qd_mask[NUM_TESTS] = { 0 };
    for (int i = 0; i < QD_COUNT; i++) qd_mask[QD_ORDER[i]] = 1;
    set_run_order(QD_ORDER, QD_COUNT);
    CHECK(profile_save("rt_qd", 90, 2, 120, qd_mask));
    set_run_order(NULL, 0);
    mem = secs = passes = 0;
    CHECK_INT(profile_load("rt_qd", &mem, &passes, &secs, mask_out), PROFILE_OK);
    CHECK_INT(g_run_order_n, QD_COUNT);
    for (int i = 0; i < QD_COUNT; i++) CHECK_INT(g_run_order[i], QD_ORDER[i]);
    CHECK(memcmp(qd_mask, mask_out, sizeof(qd_mask)) == 0);

    /* all 30 tests */
    int all[NUM_TESTS];
    for (int i = 0; i < NUM_TESTS; i++) all[i] = 1;
    set_run_order(NULL, 0);
    CHECK(profile_save("rt_all", 100, 1, 1000000, all));
    CHECK_INT(profile_load("rt_all", &mem, &passes, &secs, mask_out), PROFILE_OK);
    CHECK_INT(secs, 1000000);
    CHECK(memcmp(all, mask_out, sizeof(all)) == 0);

    CHECK_INT(profile_load("does_not_exist", &mem, &passes, &secs, mask_out),
              PROFILE_MISSING);
}

static void test_profile_parsing(void)
{
    const char *good =
        "rampage_profile=1\n# comment\n\nmem_pct=50\ntest_secs=60\n"
        "passes=2\ntests=1,2,3\n";
    int mem = -1, secs = -1, passes = -1;
    int mask[NUM_TESTS];

    /* unknown keys and CRLF are fine */
    write_profile("p_ok",
        "rampage_profile=1\r\nmem_pct=50\r\ntest_secs=60\r\npasses=2\r\n"
        "tests=1,2,3\r\nfuture_key=whatever\r\n");
    CHECK_INT(profile_load("p_ok", &mem, &passes, &secs, mask), PROFILE_OK);
    CHECK(mem == 50 && secs == 60 && passes == 2);
    CHECK(mask[1] && mask[2] && mask[3] && !mask[0] && !mask[4]);

    /* an order that does not list exactly the selected tests is dropped */
    char text[512];
    snprintf(text, sizeof(text), "%sorder=1,2\n", good);
    write_profile("p_order_short", text);
    set_run_order(QD_ORDER, QD_COUNT);
    CHECK_INT(profile_load("p_order_short", &mem, &passes, &secs, mask), PROFILE_OK);
    CHECK_INT(g_run_order_n, 0);
    snprintf(text, sizeof(text), "%sorder=3,1,2\n", good);
    write_profile("p_order_ok", text);
    CHECK_INT(profile_load("p_order_ok", &mem, &passes, &secs, mask), PROFILE_OK);
    CHECK_INT(g_run_order_n, 3);
    CHECK(g_run_order[0] == 3 && g_run_order[1] == 1 && g_run_order[2] == 2);
    snprintf(text, sizeof(text), "%sorder=3,1,4\n", good);   /* wrong member */
    write_profile("p_order_wrong", text);
    CHECK_INT(profile_load("p_order_wrong", &mem, &passes, &secs, mask), PROFILE_OK);
    CHECK_INT(g_run_order_n, 0);
    set_run_order(NULL, 0);

    /* anything invalid leaves the outputs alone */
    static const struct { const char *name, *text; } bad[] = {
        { "b_nomagic",  "mem_pct=50\ntest_secs=60\npasses=2\ntests=1\n" },
        { "b_empty",    "" },
        { "b_nomem",    "rampage_profile=1\ntest_secs=60\npasses=2\ntests=1\n" },
        { "b_nosecs",   "rampage_profile=1\nmem_pct=50\npasses=2\ntests=1\n" },
        { "b_nopasses", "rampage_profile=1\nmem_pct=50\ntest_secs=60\ntests=1\n" },
        { "b_notests",  "rampage_profile=1\nmem_pct=50\ntest_secs=60\npasses=2\n" },
        { "b_mem0",     "rampage_profile=1\nmem_pct=0\ntest_secs=60\npasses=2\ntests=1\n" },
        { "b_mem101",   "rampage_profile=1\nmem_pct=101\ntest_secs=60\npasses=2\ntests=1\n" },
        { "b_secs0",    "rampage_profile=1\nmem_pct=50\ntest_secs=0\npasses=2\ntests=1\n" },
        { "b_secsbig",  "rampage_profile=1\nmem_pct=50\ntest_secs=1000001\npasses=2\ntests=1\n" },
        { "b_passneg",  "rampage_profile=1\nmem_pct=50\ntest_secs=60\npasses=-1\ntests=1\n" },
        { "b_nonnum",   "rampage_profile=1\nmem_pct=5x\ntest_secs=60\npasses=2\ntests=1\n" },
        { "b_test30",   "rampage_profile=1\nmem_pct=50\ntest_secs=60\npasses=2\ntests=30\n" },
        { "b_testdup",  "rampage_profile=1\nmem_pct=50\ntest_secs=60\npasses=2\ntests=1,1\n" },
        { "b_testempty","rampage_profile=1\nmem_pct=50\ntest_secs=60\npasses=2\ntests=\n" },
        { "b_noeq",     "rampage_profile=1\nmem_pct=50\ntest_secs=60\npasses=2\ntests=1\ngarbage\n" },
        { "b_order",    "rampage_profile=1\nmem_pct=50\ntest_secs=60\npasses=2\ntests=1\norder=1,x\n" },
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        int m = 7, s = 8, p = 9, mk[NUM_TESTS];
        for (int k = 0; k < NUM_TESTS; k++) mk[k] = 5;
        write_profile(bad[i].name, bad[i].text);
        int rc = profile_load(bad[i].name, &m, &p, &s, mk);
        if (rc != PROFILE_INVALID) printf("      %s -> %d\n", bad[i].name, rc);
        CHECK_INT(rc, PROFILE_INVALID);
        CHECK(m == 7 && s == 8 && p == 9 && mk[0] == 5 && mk[1] == 5);
    }
}

/* ---------------------------------------------------------------------- */
/* Topology: made-up machines                                               */
/* ---------------------------------------------------------------------- */
static void test_topo_first_cpu(void)
{
    CHECK_INT(topo_first_cpu("0-7"), 0);
    CHECK_INT(topo_first_cpu("0-7,16-23\n"), 0);
    CHECK_INT(topo_first_cpu("8-15,24-31\n"), 8);
    CHECK_INT(topo_first_cpu("12"), 12);
    CHECK_INT(topo_first_cpu("  3,5"), 3);
    CHECK_INT(topo_first_cpu("4-7,12-15"), 4);
    CHECK_INT(topo_first_cpu(""), -1);
    CHECK_INT(topo_first_cpu("\n"), -1);
    CHECK_INT(topo_first_cpu("-1"), -1);
    CHECK_INT(topo_first_cpu("abc"), -1);
    CHECK_INT(topo_first_cpu(NULL), -1);
    CHECK_INT(topo_first_cpu("99999999999"), -1);
}

/* Properties every CPU order must have, whatever the machine looks like:
 * a permutation of the CPUs, and the first `ncores` entries on pairwise
 * different physical cores (ProdCons places its roles by these). */
static void check_order_properties(const RamCoreMap *m, const int *order,
                                   int count, int total_cpus)
{
    int  core_of[1024];
    int  used[1024] = { 0 };
    for (int i = 0; i < 1024; i++) core_of[i] = -1;
    for (int c = 0; c < m->ncores; c++)
        for (int k = 0; k < m->n[c]; k++) core_of[m->lp[c][k]] = c;

    CHECK_INT(count, total_cpus);
    for (int i = 0; i < count; i++) {
        CHECK(order[i] >= 0 && order[i] < 1024 && core_of[order[i]] >= 0);
        if (order[i] < 0 || order[i] >= 1024) continue;
        CHECK(!used[order[i]]);
        used[order[i]] = 1;
    }
    for (int i = 0; i + 1 < count && i + 1 < m->ncores; i++)
        CHECK(core_of[order[i]] != core_of[order[i + 1]]);
    for (int i = 0; i < m->ncores && i < count; i++)
        for (int j = i + 1; j < m->ncores && j < count; j++)
            CHECK(core_of[order[i]] != core_of[order[j]]);
}

static RamCoreMap g_cm;
static RamL3Map   g_l3;

static void test_topo_cores(void)
{
    int cpu[64], core[64], pkg[64], order[64], n;

    /* 9800X3D, Linux numbering: CPU c and c+8 are siblings */
    n = 16;
    for (int i = 0; i < n; i++) { cpu[i] = i; core[i] = i % 8; pkg[i] = 0; }
    CHECK(topo_group_cores(cpu, core, pkg, n, &g_cm));
    CHECK_INT(g_cm.ncores, 8);
    for (int c = 0; c < 8; c++) {
        CHECK_INT(g_cm.n[c], 2);
        CHECK(g_cm.lp[c][0] == c && g_cm.lp[c][1] == c + 8);
    }
    int cnt = topo_cpu_order(&g_cm, order, 64);
    check_order_properties(&g_cm, order, cnt, 16);
    for (int i = 0; i < 16; i++) CHECK_INT(order[i], i);

    /* Windows-style numbering: LP 2c and 2c+1 are siblings */
    for (int i = 0; i < n; i++) { cpu[i] = i; core[i] = i / 2; pkg[i] = 0; }
    CHECK(topo_group_cores(cpu, core, pkg, n, &g_cm));
    CHECK_INT(g_cm.ncores, 8);
    cnt = topo_cpu_order(&g_cm, order, 64);
    check_order_properties(&g_cm, order, cnt, 16);
    for (int i = 0; i < 8; i++) CHECK_INT(order[i], 2 * i);
    for (int i = 0; i < 8; i++) CHECK_INT(order[8 + i], 2 * i + 1);

    /* the taskset -c 4-7,12-15 case of the regression run */
    static const int allowed[] = { 4, 5, 6, 7, 12, 13, 14, 15 };
    n = 8;
    for (int i = 0; i < n; i++) {
        cpu[i] = allowed[i]; core[i] = allowed[i] % 8; pkg[i] = 0;
    }
    CHECK(topo_group_cores(cpu, core, pkg, n, &g_cm));
    CHECK_INT(g_cm.ncores, 4);
    cnt = topo_cpu_order(&g_cm, order, 64);
    check_order_properties(&g_cm, order, cnt, 8);
    CHECK(order[0] == 4 && order[1] == 5 && order[2] == 6 && order[3] == 7);
    CHECK(order[4] == 12 && order[5] == 13 && order[6] == 14 && order[7] == 15);

    /* two sockets: core_id repeats per package and must not merge cores */
    n = 8;
    for (int i = 0; i < n; i++) {
        cpu[i] = i; core[i] = i % 2; pkg[i] = i / 4;
    }
    CHECK(topo_group_cores(cpu, core, pkg, n, &g_cm));
    CHECK_INT(g_cm.ncores, 4);
    cnt = topo_cpu_order(&g_cm, order, 64);
    check_order_properties(&g_cm, order, cnt, 8);

    /* no SMT */
    n = 6;
    for (int i = 0; i < n; i++) { cpu[i] = i; core[i] = i; pkg[i] = 0; }
    CHECK(topo_group_cores(cpu, core, pkg, n, &g_cm));
    CHECK_INT(g_cm.ncores, 6);
    cnt = topo_cpu_order(&g_cm, order, 64);
    check_order_properties(&g_cm, order, cnt, 6);

    /* order is capped at max */
    for (int i = 0; i < 16; i++) { cpu[i] = i; core[i] = i % 8; pkg[i] = 0; }
    topo_group_cores(cpu, core, pkg, 16, &g_cm);
    CHECK_INT(topo_cpu_order(&g_cm, order, 5), 5);
    CHECK_INT(topo_cpu_order(&g_cm, order, 0), 0);

    /* more siblings than RAM_MAX_SMT: the surplus is dropped, not written
     * past the row */
    for (int i = 0; i < RAM_MAX_SMT + 2; i++) { cpu[i] = i; core[i] = 0; pkg[i] = 0; }
    CHECK(topo_group_cores(cpu, core, pkg, RAM_MAX_SMT + 2, &g_cm));
    CHECK_INT(g_cm.ncores, 1);
    CHECK_INT(g_cm.n[0], RAM_MAX_SMT);

    CHECK(!topo_group_cores(cpu, core, pkg, 0, &g_cm));
    CHECK_INT(g_cm.ncores, 0);
}

static void test_topo_sort(void)
{
    /* the OS may report the cores in any order (Windows does) */
    RamCoreMap m;
    int order[16];
    memset(&m, 0, sizeof(m));
    m.ncores = 4;
    int firsts[4] = { 6, 0, 4, 2 };
    for (int c = 0; c < 4; c++) {
        m.n[c] = 2;
        m.lp[c][0] = firsts[c];
        m.lp[c][1] = firsts[c] + 1;
    }
    int cnt = topo_cpu_order(&m, order, 16);
    CHECK_INT(cnt, 8);
    for (int i = 0; i < 4; i++) CHECK_INT(order[i], 2 * i);
    for (int i = 0; i < 4; i++) CHECK_INT(order[4 + i], 2 * i + 1);

    /* single and empty maps */
    m.ncores = 1;
    topo_sort_cores(&m);
    CHECK_INT(m.ncores, 1);
    m.ncores = 0;
    CHECK_INT(topo_cpu_order(&m, order, 16), 0);
}

static void test_topo_l3(void)
{
    int cpu[64], key[64];

    /* 9800X3D: one CCD, one domain */
    for (int i = 0; i < 16; i++) { cpu[i] = i; key[i] = 0; }
    CHECK(topo_group_l3(cpu, key, 16, &g_l3));
    CHECK_INT(g_l3.ndomains, 1);
    CHECK_INT(g_l3.n[0], 16);

    /* two CCDs, Linux numbering (cores 0-7 + siblings 16-23, then 8-15 +
     * 24-31): the key is the smallest CPU of each domain */
    int n = 32;
    for (int i = 0; i < n; i++) {
        cpu[i] = i;
        key[i] = ((i % 16) < 8) ? 0 : 8;
    }
    CHECK(topo_group_l3(cpu, key, n, &g_l3));
    CHECK_INT(g_l3.ndomains, 2);
    CHECK_INT(g_l3.n[0], 16);
    CHECK_INT(g_l3.n[1], 16);
    topo_sort_l3(&g_l3);
    CHECK_INT(g_l3.lp[0][0], 0);
    CHECK_INT(g_l3.lp[1][0], 8);

    /* the domains come in the wrong order: sorted by smallest CPU */
    RamL3Map m;
    memset(&m, 0, sizeof(m));
    m.ndomains = 3;
    int firsts[3] = { 16, 0, 8 };
    for (int d = 0; d < 3; d++) {
        m.n[d] = 2;
        m.lp[d][0] = firsts[d];
        m.lp[d][1] = firsts[d] + 1;
    }
    topo_sort_l3(&m);
    CHECK(m.lp[0][0] == 0 && m.lp[1][0] == 8 && m.lp[2][0] == 16);
    CHECK(m.lp[0][1] == 1 && m.lp[2][1] == 17);   /* rows moved whole */

    /* taskset to one CCD of a two-CCD part: a single domain remains */
    n = 8;
    for (int i = 0; i < n; i++) { cpu[i] = 8 + i; key[i] = 8; }
    CHECK(topo_group_l3(cpu, key, n, &g_l3));
    CHECK_INT(g_l3.ndomains, 1);

    /* more domains than the map holds: capped, no overrun */
    n = 40;
    for (int i = 0; i < n; i++) { cpu[i] = i; key[i] = i; }
    CHECK(topo_group_l3(cpu, key, n, &g_l3));
    CHECK_INT(g_l3.ndomains, RAM_MAX_L3);

    CHECK(!topo_group_l3(cpu, key, 0, &g_l3));
}

/* The real machine, read-only: whatever it is, the invariants hold. */
static void test_topo_this_machine(void)
{
    int order[RAM_MAX_CPUS];
    int cnt = ram_build_cpu_order(order, RAM_MAX_CPUS);
    int ncpus = ram_get_ncpus();
    CHECK(cnt > 0);
    if (ncpus > RAM_MAX_CPUS) ncpus = RAM_MAX_CPUS;
    CHECK_INT(cnt, ncpus);
    for (int i = 0; i < cnt; i++)
        for (int j = i + 1; j < cnt; j++)
            CHECK(order[i] != order[j]);

    static RamL3Map l3;
    int nd = ram_build_l3_map(&l3);
    if (nd > 0) {
        int total = 0;
        for (int d = 0; d < nd; d++) {
            total += l3.n[d];
            if (d > 0) CHECK(l3.lp[d - 1][0] < l3.lp[d][0]);
        }
        CHECK_INT(total, ncpus);
    }
}

/* ---------------------------------------------------------------------- */
static void run(const char *name, void (*fn)(void))
{
    int before = g_fail;
    fn();
    printf("%-4s  %s\n", g_fail == before ? "ok" : "FAIL", name);
}

/* A broken permutation makes the cycle walking in feistel_permute() spin
 * forever; fail with a message instead of hanging "make check". */
static void on_timeout(int sig)
{
    static const char msg[] =
        "\nFAIL  timeout (60 s): an endless loop in the code under test, "
        "most likely feistel_permute() on a non-bijective network\n";
    (void)sig;
    if (write(STDOUT_FILENO, msg, sizeof(msg) - 1) < 0) { /* nothing to do */ }
    rmdir(g_tmp);   /* still empty at this point: the file tests come last */
    _exit(3);
}

int main(void)
{
    char tmpl[600];
    const char *tmpdir = getenv("TMPDIR");

    signal(SIGALRM, on_timeout);
    alarm(60);

    if (!getcwd(g_root, sizeof(g_root))) {
        perror("getcwd");
        return 2;
    }
    snprintf(tmpl, sizeof(tmpl), "%s/rampage_check_XXXXXX",
             (tmpdir && tmpdir[0]) ? tmpdir : "/tmp");
    if (!mkdtemp(tmpl)) {
        perror("mkdtemp");
        return 2;
    }
    snprintf(g_tmp, sizeof(g_tmp), "%s", tmpl);

    run("TESTS[] table",           test_tests_table);
    run("DIAGNOSIS[] table",       test_diagnosis_table);
    run("test families",           test_families);
    run("presets (QD, FCLK, scaled)", test_presets);
    run("run order",               test_run_order);
    run("preset values",           test_preset_apply);
    run("CLI: test list",          test_cli_tests);
    run("CLI: options",            test_cli_parse);
    run("parse_menu_choice",       test_parse_menu_choice);
    run("size scale / run time",   test_size_scale);
    run("thread region alignment", test_thread_chunk);
    run("formatters",              test_formatters);
    run("mix64",                   test_mix64);
    run("Feistel permutation",     test_feistel);
    run("bit reverse",             test_bit_reverse);
    run("SSOVictim rotation",      test_sso_victim);
    run("SoakRetain patterns",     test_soak_phase);
    run("RowHopping row parity",   test_rowhopping_parity);
    run("ProdCons pre-check",      test_pc_expect);
    run("RMWStorm expectation",    test_rmwstorm_expected);
    run("binomial tail",           test_binom_tail);
    run("errorlog file name key",  test_errorlog_name_key);
    run("ERROR line parser",       test_parse_error_line);
    run("Log version legacy",      test_errorlog_legacy);
    run("ProdCons recover",        test_pc_recover);
    run("run trace (START lines)", test_run_trace);
    run("RESULTS mode line",       test_format_mode);
    run("error log corpus",        test_corpus);
    run("topology: cpulist",       test_topo_first_cpu);
    run("topology: cores / order", test_topo_cores);
    run("topology: core sort",     test_topo_sort);
    run("topology: L3 domains",    test_topo_l3);
    run("topology: this machine",  test_topo_this_machine);

    /* file tests: everything below happens in the scratch directory */
    if (chdir(g_tmp) == 0) {
        run("profile helpers",     test_profile_helpers);
        run("profile roundtrip",   test_profile_roundtrip);
        run("profile parsing",     test_profile_parsing);
        run("CLI: configuration",  test_cli_config);

        DIR *d = opendir(PROFILE_DIR);
        struct dirent *e;
        if (d) {
            while ((e = readdir(d)) != NULL) {
                char p[700];
                if (e->d_name[0] == '.') continue;
                snprintf(p, sizeof(p), "%s/%s", PROFILE_DIR, e->d_name);
                unlink(p);
            }
            closedir(d);
            rmdir(PROFILE_DIR);
        }
        if (chdir(g_root) != 0) perror("chdir");
    } else {
        perror("chdir");
        g_fail++;
    }
    rmdir(g_tmp);

    printf("\n%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
