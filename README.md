<p align="center">
  <img src="assets/RAMpage.png" alt="RAMpage Logo" width="500">
</p>

# RAMpage – RAM Stability Tester for Linux & Windows

Aggressive userspace RAM stability tester, inspired by the harshness of the
TestMem5 "DDR5 Ryzen3D" configuration. Aims for y-cruncher-level test depth
with dependent access patterns, FFT patterns, IMC stress, and Infinity-Fabric-
specific tests (FCLK). Runs natively on Linux and Windows (identical test
logic, identical results).

## Build

**Dev build (Linux):**
```bash
make
```
Builds `rampage` in the current directory with `-march=native` — fastest, but
tied to the machine it was built on. `make clean` cleans up.

**Distributable binaries** — fully static, stripped, single file, no runtime
dependencies. One per platform:

```bash
make static     # → rampage_<version>_linux
make windows    # → rampage_<version>_windows.exe
make dist       # both at once
```

Both are built with `-march=x86-64-v3` (AVX2/FMA/BMI): every Zen, every Intel
since Haswell (2013). That covers every DDR5 platform and every DDR4 Ryzen,
which is the entire audience for a RAM overclocking tool. A `-march=native`
build from a Zen 5 box would `SIGILL` elsewhere, which is why the
distributables never use it.

There is deliberately no separate AVX-512 build. All DRAM traffic goes through
hand-written SSE2 intrinsics (`_mm_stream_si64/si32`, `_mm_clflush`, fences)
that compile to the same instruction at every ISA level, and anything above
that stops at 64-byte cacheline granularity — the memory controller sees the
same line, the same activate, the same burst whether the CPU filled it with
8× `mov`, 2× `ymm` or 1× `zmm`. Measured across all 30 tests, an AVX-512 build
was indistinguishable from the AVX2 one.

```bash
make install      # → ~/.local  (no root)
make uninstall
```
Installs the static binary to `~/.local/bin/rampage`, the logo as a theme
icon, and a `.desktop` starter (absolute `Exec` path, `Terminal=true`) —
RAMpage then shows up in the application menu and launches in a terminal on
double-click. User-local only, no root. Override the location with `PREFIX=…`.
`make uninstall` removes exactly those three files.

**Windows cross-compile** needs MinGW-w64 (`sudo apt install
gcc-mingw-w64-x86-64`); `make windows` also builds the icon resource
(`rampage.rc`/`rampage.ico`). Equivalent manual steps if `make` isn't
available:
```bash
x86_64-w64-mingw32-windres rampage.rc -O coff -o rampage_res.o
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -std=c11 -static -s -march=x86-64-v3 -o rampage_windows.exe rampage.c rampage_res.o -lpthread -lm -ladvapi32
```
`-ladvapi32` is required for the interactive start menu (reads the CPU model
name from the registry). `-static` links `libwinpthread` statically so the
`.exe` needs no extra DLLs. Native builds directly on Windows work the same
way via MSYS2/MinGW-w64.

## Usage

```bash
./rampage_<version>_linux       (Linux)
rampage_<version>_windows.exe   (Windows)
```

One binary per platform, nothing to pick between. Both are built for **AVX2**
(`x86-64-v3`) — every AMD Zen (Ryzen 1000 and newer) and every Intel since
Haswell (2013). That is the only CPU requirement; on anything older the binary
dies with an illegal-instruction fault at startup. There is deliberately no
AVX-512 variant: measured across all 30 tests it made no difference (see
[Build](#build)).

No root/Administrator needed — RAMpage only uses normal `mmap`/`VirtualAlloc`
pages. Avoid running it under `sudo` on Linux: depending on your sudoers
config it can attach the process to a pseudo-terminal relay instead of the
real terminal, which under this tool's extreme load can garble the live
progress line.

RAM frequency is not auto-detected (removed in v0.8.5 — both the Windows
SMBIOS reader and the Linux DMI reader returned wrong values on some
systems, e.g. a fixed 5600 MT/s regardless of the actual setting).
`[7] Edit RAM Frequency + tREFI` lets you enter the frequency manually, plus
optionally your actual BIOS-programmed tREFI value (nCK) — with both known,
RefreshStr's tREFI probing hits exactly that one real interval; without
them it hedges across three common speeds/tREFI values instead.

The menu shows system info and the current test settings, switchable via
number keys to one of the predefined presets:

```
Actual Testsettings
  Preset         : Standard Test
  RAM Usage      : 90%
  Time/Test      : 150s
  Iterations     : 3
  Tests selected : 30 / 30
  Est. total     : ~225 min

[1] Quick & Dirty      Est. Time: 1.0h   Tests 0-4,6-10,12-14,21,26   Time/Test: 120s  Iterations: 2
[2] Standard Test      Est. Time: 3.8h   Tests 0-29                   Time/Test: 150s  Iterations: 3
[3] Overnight Burn-In  Est. Time: 9.0h   Tests 0-29                   Time/Test: 180s  Iterations: 6
[4] FCLK Tests         Est. Time: 1.0h   Tests 13,15-16,22,26,29      Time/Test: 300s  Iterations: 2
[5] Non-FCLK Tests     Est. Time: 3.0h   Tests all except FCLK        Time/Test: 150s  Iterations: 3
[6] List available tests
[7] Edit RAM frequency + tREFI (used by RefreshStr's tREFI probing)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[9] Error sound: OFF
[10] Full coverage: OFF
[11] Save current test profile
[12] Load test profile
[0] Start Test
```

`[9]` toggles an error sound (off by default): two tones per failed test, three
at the end of a failed run. On Windows it drives the mainboard buzzer when
`inpoutx64.dll` sits next to the `.exe` (not shipped; its driver needs admin
rights on first use and does not load with Memory Integrity on), otherwise it
plays the Windows error sound over the speakers. On Linux it uses the `pcspkr`
device if writable (root or `input` group), otherwise the terminal bell and
the system error sound. The menu line shows which path is active.

`[10]` toggles full coverage mode (off by default, works with any preset).
Normally each windowed test (see *Fixed stress windows* below) stays on one
window per invocation and reaches the rest of the buffer only through further
passes — about 10 % per test after an Overnight run. With the mode on, the
window walks through the whole thread buffer tile by tile within every
invocation, each tile getting an equal share of Time/Test, so a single pass
covers 100 %. The trade-off is fewer repetitions per row. The result table
gets a *Coverage* column (worst pass per test): a test that stays below 100 %
has iterations longer than its share per tile — raise Time/Test. HammerStorm
always shows 75 %, its aggressor zone is hammered but not verified. ActStorm
samples bank sets inside each tile rather than touching every line.

`[11]` saves the current test configuration (RAM %, Time/Test, Iterations, test
selection and run order) as a named profile, `[12]` loads one again. Profiles
are plain `key=value` text files in a `Profiles/` folder next to the program,
so they can be passed on to others. Names: letters, digits, `_`, `-`, `.`
(up to 32). RAM frequency/tREFI (`[7]`) and the toggles `[9]` and `[10]` are
not part of a profile. After loading, the menu and the log show
`Profile: <name>` as the preset.

**Size scale.** The presets are laid out for about 3.5 GiB of buffer per
thread (2×32 GiB, 16 threads). With much more per thread a window covers a
smaller share of it, so from about 5.25 GiB per thread the windowed tests
visit *k* window positions per invocation and run *k* × Time/Test — every
position keeps the full Time/Test, the hardness per row does not change, and
the coverage per pass stays that of the reference. *k* is the buffer per
thread divided by 3.5 GiB, rounded (2×64 GiB with 16 threads: ×2; the same RAM
over 32 threads: ×1). BitReversal and RdRdStr scale along because their
iteration time grows with the buffer; every other test keeps Time/Test. The
menu, banner and log show the factor, Est. total includes it — the preset
lines keep their reference estimate.

## Tests (Index 0–29, sorted by severity)

Since v0.8.2 the order is based on measurement rather than estimation: two full
passes of 90 s per test, using row-activate counters from the memory controller,
a loaded-latency probe, miss-queue occupancy, store-queue saturation and uncore
power. Tests are ranked by measured load weighted against how uniquely they
cover a failure mechanism — a test that is the only way to reach a given
mechanism ranks ahead of the fourth test of the same kind. Three tests
(SSOStorm, LoadStep, ActStorm) sit higher than their numbers alone would justify
because their stress is not visible to any available counter.

| #  | Name        | What is being tested |
|----|-------------|-------------------|
| 0  | CacheEvict  | Organic LLC evictions without clflush — uncontrolled write-back bursts |
| 1  | MaskWr      | Partial-line writes — byte masking and the on-die-ECC read-modify-write path |
| 2  | RdRdStr     | Interleaved cross-region reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 3  | DepChain    | Dependent read chain — errors propagate, a single bit error breaks the entire chain |
| 4  | PtrChase    | Random pointer-chasing — scattered, independent reads with high MLP, no prefetch possible |
| 5  | TLBStress   | TLB thrashing + page-walk IMC load — 4K page stride with random read order |
| 6  | BitReversal | FFT bit-reversal access pattern — stresses address bits and dual-channel interleave |
| 7  | SSOStorm    | Worst-case DQ switching patterns — simultaneous switching, crosstalk victim lane, write-DBI threshold |
| 8  | RMWStorm    | Read-modify-write storm (XOR/ADD/AND/OR) — cache coherency and write-combining |
| 9  | TwoLane     | Dual-buffer interleave — DDR5 sub-channel IMC (2×32 bit) |
| 10 | WrWrStr     | Interleaved cross-region writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 11 | RowCycle    | Row-conflict cycling within a single bank — tRP / tRAS / tRC on **measured** same-bank addresses |
| 12 | FAWStorm    | Maximum row-activate rate — one cache line per row, tFAW / tRRD and VPP current |
| 13 | ShareStorm  | False-sharing storm — MESI invalidation cascade (FCLK) |
| 14 | RefreshStr  | tREFI boundary stress (refresh window timing) |
| 15 | ProdCons    | Producer/consumer coherency storm — Fabric invalidations (FCLK) |
| 16 | CCDCross    | Cross-CCD coherency storm — every transfer forced over IOD/Fabric (FCLK, multi-CCD only) |
| 17 | BankConfl   | DRAM bank-conflict stress — tRC/tRAS/tRP under continuous conflict load |
| 18 | Random      | Pseudo-random data patterns, new seed every iteration |
| 19 | LoadStep    | Duty-cycled load transients (1–20 kHz sweep) — voltage droop when the regulator cannot follow |
| 20 | RowCross    | Cross-row activations — stresses tRAS, tRC, tRRD_S/tRRD_L |
| 21 | WriteStorm  | NT-store write-queue flood — tWR under maximum write pressure |
| 22 | FabricFld   | Parallel random cache-line requests — Infinity Fabric flood (FCLK) |
| 23 | ActStorm    | Maximum activate/precharge rate on a MEASURED bank, plus verification of the cells in that bank |
| 24 | SoakRetain  | Multi-second retention soak — weak cells that decay long after a tREFI window has passed |
| 25 | HammerStorm | Row conflicts on a measured bank set + simultaneous random write — maximum IMC command-queue stress |
| 26 | LLCThrash   | Simultaneous LLC eviction + NT-write flood — bidirectional Fabric stress (FCLK) |
| 27 | BusTurn     | Read↔write bus-turnaround stress — tRDWR / tWRRD |
| 28 | SeqStorm    | NT-store burst + flush — IMC write buffer and tRFC under full load |
| 29 | FabChain    | Dependent chains through a shared region — Fabric retry stress (FCLK) |

The 6 FCLK tests (13, 15, 16, 22, 26, 29 — ShareStorm, ProdCons, CCDCross,
FabricFld, LLCThrash, FabChain) sit far apart in the order: they share a
single stress mechanism, so the coverage-uniqueness half of the ranking
spreads them out even though their measured load is comparable. Two of
them (ShareStorm, LLCThrash) plus the tREFI test RefreshStr (14) are part of
the Quick & Dirty selection. The requirement since v0.8.2 is at least two
FCLK tests plus one tREFI test there — the older rule ("exactly the 3
hardest FCLK tests") is gone, since it never specified which axis "hardest"
was measured on.

Quick & Dirty is no longer the index range 0-14. Since v0.9.0 it is an
explicit list of 15 tests — 0-4, 6-10, 12-14 plus WriteStorm (21) and
LLCThrash (26) — and it runs them ordered by measured detection rate rather
than by index, so the first FAIL surfaces early on the preset that tends to
get aborted.
Every other preset keeps the index order, which is the measured hardness
sort. The swaps replaced the two tests that never found anything across
the whole errorlog corpus: TLBStress (0 errors in 85 passes) and ProdCons
(0 in 43 full-suite passes, and a median of 170 s to its find — longer
than the 120 s window itself).

CCDCross reports itself as SKIP on single-CCD CPUs, with the reason shown in
the result table, the log and the CSV. It is not silently replaced by a
weaker test.

Note when comparing against older runs: the index-to-test mapping changed in
v0.7.3, in v0.8.0 (SSOStorm/LoadStep inserted at 2/3), in v0.8.1
(SoakRetain at 5, CCDCross at 15), in v0.8.2 (complete reorder onto the
measured basis above — practically every index moved) and in v0.9.1
(RowCycle sorted in at 11, everything from the former 11 on moved up by
one). Logs and result CSVs record the test *name*, so they stay comparable
across versions — only
hand-written index selections refer to different tests afterwards.

## Live Display

While a test runs, the progress line shows percentage, remaining time, the
current test's error count, and live throughput in GB/s (a moving average,
refreshed roughly every 500ms). The final value per test is the true
average over the whole test (total bytes ÷ total time) — also written to
the log's `Throughput` field; use that one for comparisons across runs, not
the live number.

**This is not a memory bandwidth figure and is not comparable to AIDA64
& co.** The number is the data volume the test code itself requested
(reads + writes, summed over all threads) divided by wall-clock time,
including setup, verification passes, flushes and waits. AIDA measures a
tuned, sequential streaming kernel built for peak bandwidth; RAMpage's
tests are built to be hard on the memory, not fast. Low values are
therefore expected and not a sign of a problem:

- Dependent-chain and latency-bound tests (DepChain, PtrChase, FabChain,
  BusTurn) sit around 1 GB/s by design.
- Tests built around partial writes, row conflicts or bank/row cycling
  (MaskWr, WrWrStr, RdRdStr, BitReversal, RowCycle, ActStorm, BankConfl)
  land at a few GB/s up to roughly 10. For the row-activation tests the
  figure of merit is the activation rate, not GB/s.
- Everything else (CacheEvict, SSOStorm, TwoLane, WriteStorm, SeqStorm,
  Random, ...) runs at roughly 15-60 GB/s and comes close to the platform's
  practical bandwidth, but still includes verification and setup time.

Typical values on a 9800X3D with 8 threads at 6000 MT/s, for orientation only.

The value also depends on the thread count (taken from the CPU affinity
mask on Linux) and counts what the code accessed, not what crossed the DRAM
bus — cache hits inflate it, so treat it as a rough per-test health
indicator, not a spec.

The remaining time shown per test (`Xs left`) is only for that one test.
After each finished test, a `Run remaining : Xh Ym  (ETA HH:MM)` line shows
how much of the whole run (all remaining tests × passes) is left and the
estimated wall-clock finish time; the same estimate also appears once at
the very start of the run as `Est. finish`. Both are a rough estimate based
on the configured test count/duration, not on actual progress — a skipped
test (e.g. CCDCross on a single-CCD CPU) makes the real finish a little
earlier than shown.

## Error Behavior

The program stops **immediately on the first error** — no uncontrolled
continued writing on unstable RAM. On an error:
- A red `[FAIL]` block in the terminal with timestamp, test, thread, offset, expected/actual value, suspected cause, and a fix suggestion (Timings/Voltages/Misc)
- A timestamped `errorlog_DDMMYY_HHMM.log` in `Errorlogs/` (created automatically; flushed immediately, survives a crash)
- A matching `errorlog_DDMMYY_HHMM.csv` (`;`-separated, `,` decimal mark, CRLF) with the per-test summary (`Test;Errors;Speed`), written once at the end of the run regardless of pass/fail

Both files start with a header carrying the RAMpage version, the platform,
CPU/RAM/cache, the DRAM setting from `[7]` and the complete run configuration
(threads, buffer, passes, seconds per test, test selection) — so a log stays
attributable when logs from several machines and versions are compared. In the
CSV that block sits in `#` comment rows above the `Test;Errors;Speed (GB/s)`
header row.

A manual stop (Ctrl+C, closing the console or terminal window) writes an
`ABORTED:` line with the cause, pass, test and elapsed time into the log the
moment it happens; the RESULTS block then reads `Aborted : by ...` and the
`RESULT:` line ends in `aborted`. If a run never reaches its end (freeze,
reboot, BSOD), the log stops without a `RESULT:` line and without the DQ
analysis that is normally written at the end. The next start rebuilds that analysis from the
`ERROR` lines of the newest log in `Errorlogs/`, shows it in the menu and
appends it to that log once — so the log carries it when it is passed on.

The timestamp allows correlation with external logging software (e.g. a
temperature logger).

After **every** completed test, regardless of result, the program also
writes a block to the log:
```
==================================================
Test       : DepChain
Duration   : 150 s
Throughput : 42.81 GB/s
Errors     : 0
==================================================
```

## What the Test Name Reveals on an Error

The "fix" is split into 3 sub-categories. `-` means: no suggestion in this
category yet for this test.

| #  | Test        | Suspected Cause | Timings | Voltages | Misc |
|----|-------------|--------------------------|---------|----------|------|
| 0  | CacheEvict  | Write-back timing issue | tWTR_S +2 / tWTR_L +2 | VDD(Q) +0.02V / VDDP +0.02V | - |
| 1  | MaskWr      | Partial-write path — byte masking / on-die-ECC read-modify-write | tWR +6, tWTR_S/tWTR_L +2, tCCDL_WR2 +4 | VDD(Q) +0.02V | - |
| 2  | RdRdStr     | Bus collision on tightly consecutive reads (sub-channel/rank switch) | tRDRD_SC/SCL/SD/DD +1, tCCDL +4 | - | - |
| 3  | DepChain    | Latency marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V | - |
| 4  | PtrChase    | Latency marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V | - |
| 5  | TLBStress   | General data corruption under combined page-walk + data access | tCL +2, tRCD/tRP +2 | VDD(Q) +0.02V | - |
| 6  | BitReversal | Address-bit error, dual-channel interleave issue | tCL +2 / tRCD +2; against the activate rate tRRD_S/tRRD_L +2, tFAW +8 | VDDIO +0.02V, VDD(Q) +0.02V | Check CAD bus drive strength (AddrCmd/Cs/Cke, board-specific) |
| 7  | SSOStorm    | Signal integrity — switching current, crosstalk or write-DBI threshold (the log names the pattern: SSOSolid / SSOSolidInv / SSOVictim / SSOCheck) | - | VDDQ +0.02V / VDDIO +0.02V | Check ProcODT / RTT_WR / RTT_PARK and DQ drive strength (board-specific) |
| 8  | RMWStorm    | Read-modify-write on the same line — turnaround and write recovery | tWR +6, tWTR_S/tWTR_L +2, tRDWR/tWRRD +2 | VDD(Q) +0.02V | - |
| 9  | TwoLane     | Sub-channel synchronization error (DDR5 2×32-bit IMC) | tCL +2 / tRCD +2; with 4 DIMMs (_DD) or dual rank (_SD) tRDRD_SD/DD, tWRWR_SD/DD +1 | VDDQ/VDDIO +0.02V | Read the DQ analysis in the log; check ProcODT/RTT_WR (board-specific) |
| 10 | WrWrStr     | Bus collision on tightly consecutive writes (sub-channel/rank switch) | tWRWR_SC/SCL/SD/DD +1, tCCDL_WR +4 | - | - |
| 11 | RowCycle    | Row cycle within one bank too short — precharge/activate on measured same-bank addresses | tRP +2, tRAS +2 (tRC follows), tRCD +2 | VDD +0.02V, VPP +0.02V | Lower RAM temperature (airflow) |
| 12 | FAWStorm    | Row-activate rate too high — activate window violated | tFAW +8, tRRD_S/tRRD_L +2, tRC +1 | VPP +0.02V | Lower RAM temperature (airflow) |
| 13 | ShareStorm  | FCLK marginal — retry capacity exceeded | - | SoC Voltage +/-0.02V | FCLK -33 MHz; reduce PBO/CO |
| 14 | RefreshStr  | Retention (temperature-dependent) | tREFI -5000, tRFC +15 | VDD +0.02V | Lower RAM temperature (airflow) |
| 15 | ProdCons    | FCLK marginal — Fabric unstable/in error correction | - | SoC Voltage +/-0.02V | FCLK -33 MHz; reduce PBO/CO |
| 16 | CCDCross    | FCLK/IOD marginal — cross-CCD coherency path unstable | - | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V | FCLK -33 MHz; check UCLK=MCLK coupling; reduce PBO/CO |
| 17 | BankConfl   | Precharge/activate cycle too short under repeated access to the same bank | tRP/tRAS +1 and tRC +1/2 | VPP +0.02V | Lower RAM temperature (airflow) |
| 18 | Random      | General data corruption, broad timing spectrum | Loosen primary timings and retest individual tests | Slightly raise VDD/VDDQ | - |
| 19 | LoadStep    | Voltage droop under load transients — regulator cannot follow | - | VDD/VDDQ +0.02V | Raise VDDIO slightly; note the PMIC voltage lock on some kits |
| 20 | RowCross    | Row activation rate too high — precharge/activate cycle between neighboring rows violated | tRAS/tRC +1, tRRD_S/tRRD_L +2, possibly tFAW +8 | VPP +0.02V | Lower RAM temperature (airflow) |
| 21 | WriteStorm  | IMC write-queue overflow under sustained write pressure | tWR +6, tCCDL_WR +4 | - | - |
| 22 | FabricFld   | FCLK marginal — Fabric unstable/in error correction | - | SoC Voltage +/-0.02V | FCLK -33 MHz; reduce PBO/CO |
| 23 | ActStorm    | Row cycle marginal in one bank — sense amp/charge restore under maximum activate rate | tRP +2, tRAS +2, tRC +2 | Slightly raise VPP/VDD | Lower RAM temperature (airflow) |
| 24 | SoakRetain  | Retention over seconds — tREFI stretched too far for the weakest cells | tREFI -10000 (or back to 32768), tRFC +15 | VDD +0.02V | Lower RAM temperature (airflow) |
| 25 | HammerStorm | IMC command-queue overflow | tRRD_S/tRRD_L +2 and tFAW +8 | - | Lower RAM temperature (airflow) |
| 26 | LLCThrash   | FCLK marginal — retry capacity exceeded | - | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V | FCLK -33 MHz; reduce PBO/CO |
| 27 | BusTurn     | Bus collision on direction switch | tRDWR / tWRRD +2 | - | - |
| 28 | SeqStorm    | Refresh cycle too short — IMC write buffer overflows during the refresh pause | tRFC +15 | - | - |
| 29 | FabChain    | FCLK marginal — retry capacity exceeded | - | SoC Voltage +/-0.02V | FCLK -33 MHz; reduce PBO/CO |

## DQ Analysis

At the end of every run with errors (and in a log recovered after a crash)
RAMpage evaluates **where** the bits flipped. Which test failed says which
access pattern hit the weakness; the flipped bits often say more: whether it
is one data line of one memory chip or a timing that is marginal everywhere.

**How bits map to the bus.** A DDR5 sub-channel is 32 bits wide, so a 64-bit
word crosses the bus in two beats: bit b and bit b+32 travel on the same data
line, which the analysis calls `DQb` (DQ0–DQ31). Eight neighbouring lines
form a byte lane, one per x8 memory chip (L0 = DQ0–7 … L3 = DQ24–31). A
64-byte cache line is one burst of 16 beats; word n of the line (W0–W7) rides
beats 2n and 2n+1, its low half on the even beat, its high half on the odd one.

Example:
```
  DQ analysis (171 error(s) usable, 0 skipped):
    Byte lanes  :  L0 63     L1 0      L2 0      L3 108
    DQ pins     :  DQ1 59 (5/54)       DQ31 42 (7/35)      DQ28 38 (16/22)  ...
                   flips (even/odd beat), strongest first
    Burst words :  W0 17  W1 23  W2 7  W3 49  W4 5  W5 25  W6 15  W7 30   (Wn = beats 2n/2n+1)
    Prior beat  :  DQ1  48 after a toggle, 6 after a hold   (data toggles a pin 49%)
    Flip width  :  147 x single-bit, 24 x multi-bit   (1->0: 72, 0->1: 75)
    Confinement :  171/171 error(s) inside a single byte lane
    Tests       :  22 different test(s), 19 of them hit DQ1
    => DQ1: 54 of 59 flips on odd beats - one half of every beat pair, ...
```

| Line | Meaning |
|------|---------|
| Byte lanes | Errors per byte lane. One lane only points at one chip or its routing |
| DQ pins | Every line that flipped, strongest first, with the split over even/odd beats |
| Burst words | Errors per word of the cache line, i.e. per position in the burst |
| Prior beat | For flips on an odd beat: had the line just changed level, or was it holding it? Compared against how often the test data toggles a line anyway |
| Flip width | Single-bit errors are typical of a marginal setting; many bits at once (8 and more) mean the transfer as a whole broke down |
| Confinement | Errors that stay inside one byte lane |
| DBI inverts | A complete byte came back inverted — the write-DBI flag was misread (only shown when it occurs) |
| Tests | How many different tests hit the strongest line |
| Per error | With up to 8 errors: each error with test, line, beat and direction |

**Verdicts (`=>` lines).** From 8 errors on. Lane and pin verdicts: all errors
on one line → a weak chip or pin rather than a timing; spread over all four
lanes → a genuine timing or voltage marginal. Many tests on the same line →
one weak spot found over and over, not many separate problems. Beat and burst
verdicts only appear when the pattern is statistically clear (p < 0.001):
one line failing almost only on even or only on odd beats (one strobe edge:
duty cycle / edge skew), failing right after a level change (slow edge,
inter-symbol interference) or while holding its level (crosstalk from
switching neighbours, Vref offset), errors bunched in the first or last word
of the burst (preamble/DQS gating, postamble/turnaround).

**Few errors.** One or two errors allow no verdict, but the `DQ pins` and
`Per error` lines are still written. Compared across several logs they show
whether rare errors keep landing on the same line — a line that shows up
again and again under different tests and settings is a hardware weak spot,
not a timing.

Notes: `DQn` is the bit position as the memory controller sees it; the board
routing reorders lines within a byte lane, so it is not the pin number on the
memory chip. That the odd beat is the falling strobe edge is likely but not
verified. With data scrambling enabled in the memory controller, the
`Prior beat` statistic loses its meaning. ProdCons and CCDCross errors are
skipped: their expected value is reconstructed from the value read, so it
says nothing about which bits flipped.

## Exit Codes

- `0` – All tests passed
- `2` – Errors found (RAM or FCLK unstable)

## Notes

- Root is not strictly required, but recommended (larger test buffer)
- Close all other memory-intensive applications beforehand
- **Program language:** the program's own output (menu, progress display,
  `[FAIL]` block) is fully English since v0.5.7, regardless of which README
  language you're reading
- Order: each pass runs through tests 0–29 completely before the next pass
  begins — later passes run on warmed-up DIMMs
- **Fixed stress windows:** ActStorm, HammerStorm, BankConfl, RowCross, and
  WrWrStr work in a fixed window instead of sweeping the whole buffer — 64
  MiB (RefreshStr: 4 MiB; WrWrStr: 256 MiB, since it lives off the
  *distance* between its four regions and needs more room to keep them
  apart) — repeated hits on the same physical cells is what makes
  retention/timing-marginal errors visible in the first place; full-buffer
  coverage happens across passes (new seed → new window) instead, or within
  one pass with `[10]` Full coverage. Low GB/s
  values for these tests are expected, not a bug. RowCycle deliberately has
  no window (since v0.9.1): it gets its repetition rate from 3072 rounds on
  the same measured bank set, so a window would only have cost it rows.
- **Windows:** the program requests administrative privileges
  automatically via a UAC prompt (larger usable buffer). Without
  Linux-style huge pages, the row/bank adjacency assumption (`DRAM_ROW`)
  that BankConfl/RowCross rely on doesn't hold as
  reliably as on Linux — test depth is otherwise identical. RowCycle (11),
  ActStorm (23) and HammerStorm (25) are unaffected: they do not assume an
  address mapping, they measure which addresses actually share a bank
  (row-conflict latency channel) and work the same on both platforms.

---

## License

RAMpage is released under the Apache License 2.0. The full text is in
[`LICENSE`](LICENSE); the copyright and attribution notice is in
[`NOTICE`](NOTICE). The source tree bundles no third-party code.

---

Developed with the support of Claude (Anthropic).
