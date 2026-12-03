<p align="center">
  <img src="assets/RAMpage.png" alt="RAMpage Logo" width="500">
</p>

# RAMpage – RAM Stability Tester for Linux & Windows

Aggressive userspace RAM stability tester, inspired by the harshness of the
TestMem5 "DDR5 Ryzen3D" configuration. Aims for y-cruncher-level test depth
with dependent access patterns, FFT patterns, IMC stress, and Infinity-Fabric-
specific tests (FCLK). Runs natively on Linux and Windows (identical test
logic, identical results).

RAMpage is developed primarily for **Ryzen** CPUs. Intel CPUs are supported for
DRAM timing testing as well, but the FCLK tests (FalseShare, ProdCons,
CCDCross, FabricFlood, BidirectFabric, SharedChain) target the AMD Infinity Fabric and do
not tell you the same on Intel as they do on Ryzen.

## Usage

Download the binary for your platform from the releases — one file each,
nothing to install:

```
./RAMpage_v<version>      (Linux)
RAMpage_v<version>.exe  (Windows)
```

The only CPU requirement is **AVX2**: every AMD Zen (Ryzen 1000 and newer) and
every Intel since Haswell (2013). On anything older the binary dies with an
illegal-instruction fault at startup.

No root needed on Linux — RAMpage only uses normal `mmap` pages. Avoid `sudo`:
it can attach the process to a pseudo-terminal relay, which under this tool's
load can garble the live progress line. On Windows the program requests
administrative privileges via a UAC prompt (larger usable buffer). Close all
other memory-intensive applications beforehand.

The Windows `.exe` is **not code-signed** (a certificate costs money). Windows
SmartScreen may therefore warn on first start ("More info" → "Run anyway"), and
virus scanners may flag it falsely — a statically linked memory stress tool that
asks for administrator rights looks suspicious to heuristics. The complete
source is in this repository; the binary can be built yourself (see *Build*).

RAM frequency is not auto-detected (the SMBIOS/DMI readers returned wrong
values on some systems). `[7]` lets you enter it manually; it only goes into the
log header. HotRetain needs no entry: its cells rest four refresh windows of the
upper bound (tREFW = 8192 × tREFI at 65535 nCK and 5600 MT/s, 0.77 s), which
covers every AM5 setting.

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
[7] Edit RAM frequency (for the log header)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[9] Sound: OFF
[10] Full coverage: OFF (check README for details)
[11] Save current test profile
[12] Load test profile
[0] Start Test
```

`[9]` toggles sound alerts (off by default): two short high beeps per failed
test, a high-high-low-high-high melody three times at the end of a failed run,
and a rising C-E-G-C arpeggio at the end of a complete run with 0 errors (not
after an abort). Without the
mainboard buzzer the system sounds play instead (error sound twice per failed
test, three times at the end of a failed run, one "complete" sound for a clean
run). On Windows it drives the mainboard buzzer when
`inpoutx64.dll` sits next to the `.exe` (not shipped; needs admin rights and
Memory Integrity off), otherwise it plays the Windows system sounds. On Linux it
uses `pcspkr` if writable (root or `input` group), otherwise the terminal bell
and the freedesktop sounds if installed.
The menu line shows which path is active.

`[10]` toggles full coverage mode (off by default, works with any preset).
Eleven tests only work on one window of their buffer per invocation (64 MiB;
RandomRowMix 256 MiB, DependentChain and PointerChase 512 MiB, AddrBitReverse
the largest power-of-two block that fits, 2 GiB at 3.4 GiB per thread):
ActBurst, RowHopping, FullRowConflict, RowActSweep, PMICLoadStep,
PartialWrite, RandomRowMix, DependentChain, PointerChase, AddrBitReverse and QueueOverflow (see *Fixed
stress windows* below). Normally such a test stays on one window per
invocation and reaches the rest of the buffer only through further passes —
about 10 % per 64 MiB test after an Overnight run. With the mode on, the window
walks through the whole thread buffer tile by tile, each tile getting an
equal share of Time/Test, so a single pass covers 100 % at the cost of fewer
repetitions per row. All other tests already touch 100 % of the buffer in
every iteration; the switch changes nothing for them.

The total run time does not change, Time/Test is only split up. Example: 2×32
GiB at 90 % RAM and 16 threads is about 3.4 GiB per thread, so a 64 MiB test
walks roughly 55 tiles; at 150 s Time/Test that is about 2.7 s per tile
instead of 150 s on one window.

Rule of thumb: turn it on when the goal is to find defects tied to a location
anywhere in the buffer (and give it a generous Time/Test); leave it off when
the goal is the most repetitions on the same cells, which is what exposes
marginal timing and retention errors.

The result table gets a *Coverage* column (worst pass per test); below 100 %
means iterations longer than the share per tile — raise Time/Test — or an
invocation that stopped at its first error (the same row then shows an error,
and the value says nothing about Time/Test). QueueOverflow always shows 75 %:
its aggressor quarter is not verified in that pass, but it moves on every
pass, so two passes verify every address.

`[11]` saves the current configuration (RAM %, Time/Test, Iterations, test
selection and order) as a named profile, `[12]` loads one. Profiles are plain
`key=value` text files in a `Profiles/` folder next to the program, so they can
be passed on. Names: letters, digits, `_`, `-`, `.` (up to 32). RAM
frequency (`[7]`) and the toggles `[9]`/`[10]` are not part of a profile.

**Size scale.** The presets are laid out for about 3.5 GiB of buffer per thread
(2×32 GiB, 16 threads). From about 5.25 GiB per thread the windowed tests visit
*k* window positions per invocation and run *k* × Time/Test, every position
keeping the full Time/Test (hardness and coverage per pass stay those of the
reference). *k* is the buffer per thread divided by 3.5 GiB, rounded (2×64 GiB
with 16 threads: ×2). AddrBitReverse and RdRdStress scale along because their
iteration time grows with the buffer. Menu, banner and log show the factor,
Est. total includes it.

## Tests (Index 0–29, sorted by severity)

The order is based on measurement (row-activate counters, loaded-latency probe,
miss-queue occupancy, store-queue saturation, uncore power), ranked by measured
load weighted against how uniquely a test covers a failure mechanism. Three
tests (SSOToggle, PMICLoadStep, ActBurst) sit higher than their numbers alone would
justify because their stress is not visible to any available counter.

| #  | Name            | What is being tested |
|----|-----------------|-------------------|
| 0  | LLCEvict        | Organic LLC evictions without clflush — one half of the buffer is verified block by block while the other is rewritten, so verify reads, RFOs and write-backs overlap |
| 1  | PartialWrite    | Partial-line NT stores — the controller reads and rewrites the full line, a write-to-read switch per line (tWTR_L) |
| 2  | RdRdStress      | Random reads of whole lines across four regions, eight read rounds per write pass — activate-heavy, tRCD / tRP / tRAS |
| 3  | DependentChain  | Dependent chain over lines (one pointer word, seven check words) after a scattered write pass — one read in flight at a time |
| 4  | PointerChase    | Scattered write pass, then independent reads of whole lines in permuted order |
| 5  | TLBWalk         | Sequential write, then one word per 4K page read back in random order (no page-walk test: the buffer sits on huge pages) |
| 6  | AddrBitReverse  | Bit-reversed access order — whole-line reads, then scattered stores that each cost a DRAM read plus a full write (very high activate rate) |
| 7  | SSOToggle       | Worst-case DQ switching patterns — full toggle rate, full-swing current step, crosstalk victim lane, checkerboard |
| 8  | RMWStorm        | Locked read-modify-write (XOR/ADD/AND) on every word, thread-local — at the DRAM one read and one write-back per line |
| 9  | SubChannelPair  | Two interleaved random-data streams per thread over the two halves of its chunk (no sub-channel targeting despite the name) |
| 10 | RandomRowMix    | Random reads plus scattered 8-byte stores (each a DRAM read plus a full write) over four regions — the highest activate rate of the suite (WrWrStress until v0.12.0) |
| 11 | SameBankCycle   | Row-conflict cycling within a single bank — tRP / tRAS / tRC on **measured** same-bank addresses |
| 12 | RowActSweep     | One cache line per row, flushed and read back — high activate rate and VPP current, bank-parallel (FourActWindow until v0.12.0) |
| 13 | FalseShare      | False sharing on a fixed arena of twice the L3 — eight threads per line; on a single-CCD CPU mainly a DRAM test with a very high rewrite rate on the same cells |
| 14 | HotRetain       | Retention at full heat — solid patterns rest four refresh windows while the other half of the buffer is streamed |
| 15 | ProdCons        | Producer/consumer coherency storm — Fabric invalidations (FCLK) |
| 16 | CCDCross        | Cross-CCD coherency storm — every transfer forced over IOD/Fabric (FCLK, multi-CCD only) |
| 17 | FullRowConflict | Pairs of 4K rows with inverse patterns, row offset moves on every 16 iterations — on the measured AM5 mapping the pairs do not land in the same bank |
| 18 | RandomData      | Pseudo-random data patterns, new seed every iteration |
| 19 | PMICLoadStep    | Duty-cycled load transients (1–20 kHz sweep) — voltage droop when the regulator cannot follow |
| 20 | RowHopping      | Cross-row activations — stresses tRAS, tRC, tRRD_S/tRRD_L |
| 21 | WriteFlood      | NT-store write-queue flood — tWR under maximum write pressure |
| 22 | FabricFlood     | Parallel random cache-line requests — Infinity Fabric flood (FCLK) |
| 23 | ActBurst        | Maximum activate/precharge rate on a MEASURED bank, plus verification of the cells in that bank |
| 24 | SoakRetain      | Multi-second retention soak — weak cells that decay long after a tREFI window has passed |
| 25 | QueueOverflow   | Row conflicts on a measured bank set + simultaneous random write — maximum IMC command-queue stress |
| 26 | BidirectFabric  | Simultaneous LLC eviction + NT-write flood — bidirectional Fabric stress (FCLK) |
| 27 | BusTurnaround   | Read↔write bus-turnaround stress — tRDWR / tWRRD |
| 28 | NTBurstFlush    | NT-store write flood with an inverted pass — the same load as WriteFlood, a second runtime for it (no flush, no refresh relation) |
| 29 | SharedChain     | Dependent chains through a shared region — Fabric retry stress (FCLK) |

The 6 FCLK tests (13, 15, 16, 22, 26, 29) share one stress mechanism, so the
uniqueness weighting spreads them far apart in the order.

Quick & Dirty is an explicit list of 15 tests — 0-4, 6-10, 12-14 plus
WriteFlood (21) and BidirectFabric (26) — run in order of measured detection rate
rather than by index, so the first FAIL surfaces early. It contains two FCLK
tests (FalseShare, BidirectFabric) plus the tREFI test HotRetain; TLBWalk and
ProdCons were left out because they never found anything across the errorlog
corpus. Every other preset runs in index order (the measured hardness sort).

CCDCross reports itself as SKIP on single-CCD CPUs (reason in the result
table, log and CSV); it is not silently replaced by a weaker test.

The index-to-test mapping changed in v0.7.3, v0.8.0, v0.8.1, v0.8.2 and v0.9.1.
Logs and result CSVs record the test *name*, so they stay comparable across
versions — only hand-written index selections refer to different tests.

## Live Display

While a test runs, the progress line shows percentage, remaining time, the
current test's error count, and live throughput in GB/s (a moving average,
refreshed roughly every 500 ms). The final value per test is the true average
over the whole test (total bytes ÷ total time), also written to the log's
`Throughput` field — use that one for comparisons across runs.

Press **Q** to stop all tests (Ctrl+C works as well). The run then ends with
the RESULTS of everything tested so far and is logged as aborted.

After every run, finished or stopped, the program asks `Return to menu [y/n]?`:
`y` goes back to the menu with the settings of that run, `n` exits (and closes
the window if it was opened by a double click).

**This is not a memory bandwidth figure and is not comparable to AIDA64
& co.** It is the data volume the test code requested (reads + writes, all
threads) divided by wall-clock time, including setup, verification, flushes and
waits. The tests are built to be hard on the memory, not fast, so low values are
expected. Typical values on a 9800X3D with 8 threads at 6000 MT/s:

- Dependent-chain and latency-bound tests (SharedChain, BusTurnaround): around 1 GB/s by
  design.
- Scattered writes, partial writes, row conflicts, bank/row cycling (DependentChain,
  PointerChase, PartialWrite, RandomRowMix, AddrBitReverse, SameBankCycle, ActBurst,
  FullRowConflict): a few GB/s up to roughly 10. For the row-activation tests the figure of
  merit is the activation rate.
- Everything else (LLCEvict, RdRdStress, SSOToggle, SubChannelPair, WriteFlood,
  NTBurstFlush, RandomData, ...): roughly 15-60 GB/s.

The value depends on the thread count and counts what the code accessed, not
what crossed the DRAM bus — cache hits inflate it. Treat it as a rough per-test
health indicator, not a spec.

The remaining time per test (`Xs left`) covers that test only. After each
finished test, `Run remaining : Xh Ym  (ETA HH:MM)` shows what is left of the
whole run (also once at the start as `Est. finish`). It is based on the
configured test count/duration, so a skipped test makes the finish earlier.

## Error Behavior

On the first error the program **stops the affected test immediately** and
moves on to the next one. One error settles that test; the rest of the run
shows which other tests fail on the same settings. **Q** ends the whole run.
On an error:
- A red `[FAIL]` block in the terminal with timestamp, test, thread, offset, expected/actual value, suspected cause, and a fix suggestion (Timings/Voltages/Misc)
- A timestamped `errorlog_DDMMYY_HHMM.log` in `Errorlogs/` (created automatically; flushed immediately, survives a crash)
- A matching `errorlog_DDMMYY_HHMM.csv` (`;`-separated, `,` decimal mark, CRLF) with the per-test summary (`Test;Errors;Speed`), written once at the end of the run regardless of pass/fail
- A further run started within the same minute gets `_2`, `_3`, … appended (`errorlog_DDMMYY_HHMM_2.log`) instead of overwriting the first

Both files start with a header carrying the RAMpage version, platform,
CPU/RAM/cache, the DRAM setting from `[7]` and the complete run configuration
(in the CSV as `#` comment rows), so logs from several machines and versions
stay attributable. The timestamps allow correlation with external logging
software (e.g. a temperature logger).

A manual stop (Q, Ctrl+C, closing the window) writes an `ABORTED:` line with
cause, pass, test and elapsed time; the `RESULT:` line then ends in `aborted`.
If a run never reaches its end (freeze, reboot, BSOD), the log stops without a
`RESULT:` line and DQ analysis. The next start rebuilds the analysis from the
`ERROR` lines of the newest log, shows it in the menu and appends it to that
log once.

After **every** completed test, regardless of result, the program also
writes a block to the log:
```
==================================================
Test       : DependentChain
Duration   : 150 s
Throughput : 42.81 GB/s
Errors     : 0
==================================================
```

## What the Test Name Reveals on an Error

`-` means: no suggestion in this category for this test.

| #  | Test            | Suspected Cause | Timings | Voltages | Misc |
|----|-----------------|--------------------------|---------|----------|------|
| 0  | LLCEvict        | Data corruption on cache write-back + read-back under heavy bus load (no single timing isolated) | tWTR_S +2 / tWTR_L +2 | VDD(Q) +0.02V / VDDP +0.02V | - |
| 1  | PartialWrite    | Write-to-read switch on every line (IMC merges the partial store: read + full write) | tWTR_L +2, tWTR_S +2, tWR +6 | VDD(Q) +0.02V | - |
| 2  | RdRdStress      | Row activate/precharge under dense random reads | tRCD +2, tRP +2, tRAS +2 | - | - |
| 3  | DependentChain  | Latency marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V | - |
| 4  | PointerChase    | Latency marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V / VDDP +0.02V | - |
| 5  | TLBWalk         | General data corruption (sequential write, sparse random read-back) | tCL +2, tRCD/tRP +2 | VDD(Q) +0.02V | - |
| 6  | AddrBitReverse  | Scattered reads + bit-reversed scattered writes (read + write per store, very high activate rate) | tCL +2 / tRCD +2; against the activate rate tRRD_L +2, last tRRD_S +2 / tFAW +8 | VDDIO +0.02V, VDD(Q) +0.02V, VDDP +0.02V | - |
| 7  | SSOToggle       | Signal integrity — toggle rate, switching current step or crosstalk (the log names the pattern: SSOSolid / SSOFullSwing / SSOVictim / SSOCheck) | - | VDDQ +0.02V / VDDIO +0.02V | - |
| 8  | RMWStorm        | Read-modify-write on the same line — turnaround and write recovery | tWR +6, tWTR_S/tWTR_L +2, tRDWR/tWRRD +2 | VDD(Q) +0.02V | - |
| 9  | SubChannelPair  | General data corruption under two interleaved random-data streams (the log names the half and phase: SubChPairLo / SubChPairHi = lower / upper buffer half, SubChPairSwLo / SubChPairSwHi = the same after the halves swap their patterns) | tCL +2 / tRCD +2 | VDDQ/VDDIO +0.02V | Read the DQ analysis in the log |
| 10 | RandomRowMix    | Row activate/precharge under random reads and partial-line stores (highest activate rate) | tRCD +2, tRP +2, tRAS +2 | - | - |
| 11 | SameBankCycle   | Refresh cycle too short (activate into a bank still refreshing); less likely row cycle within one bank too short | tRFC +15; tRP +2, tRAS +2 (tRC follows), tRCD +2 | VDD +0.02V, VPP +0.02V | Lower RAM temperature (airflow) |
| 12 | RowActSweep     | Row activate/precharge under a high activate rate (one line per row) | tRC +1, tRRD_L +2, last tRRD_S +2 / tFAW +8 | VPP +0.02V | Lower RAM temperature (airflow) |
| 13 | FalseShare      | FCLK marginal — retry capacity exceeded | - | SoC Voltage +/-0.02V | FCLK -33 MHz; reduce PBO/CO |
| 14 | HotRetain       | Retention at full heat — tREFI too long for the weakest cells | tREFI -5000, tRFC +15 | VDD +0.02V | Lower RAM temperature (airflow) |
| 15 | ProdCons        | FCLK marginal — Fabric unstable/in error correction | - | SoC Voltage +/-0.02V | FCLK -33 MHz; reduce PBO/CO |
| 16 | CCDCross        | FCLK/IOD marginal — cross-CCD coherency path unstable | - | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V | FCLK -33 MHz; check UCLK=MCLK coupling; reduce PBO/CO |
| 17 | FullRowConflict | Data corruption in paired 4K pages with inverse patterns | tRP/tRAS +1 and tRC +1/2 | VPP +0.02V | Lower RAM temperature (airflow) |
| 18 | RandomData      | General data corruption, broad timing spectrum | Loosen primary timings and retest individual tests | Slightly raise VDD/VDDQ | - |
| 19 | PMICLoadStep    | Voltage droop under load transients — regulator cannot follow | - | VDD/VDDQ +0.02V | Raise VDDIO slightly; note the PMIC voltage lock on some kits |
| 20 | RowHopping      | Row activation rate too high — precharge/activate cycle between neighboring rows violated | tRAS/tRC +1, tRRD_L +2, last tRRD_S +2 / tFAW +8 | VPP +0.02V | Lower RAM temperature (airflow) |
| 21 | WriteFlood      | IMC write-queue overflow under sustained write pressure | tWR +6, tCCDL_WR2 +4 | - | - |
| 22 | FabricFlood     | FCLK marginal — Fabric unstable/in error correction | - | SoC Voltage +/-0.02V | FCLK -33 MHz; reduce PBO/CO |
| 23 | ActBurst        | Row cycle marginal in one bank — sense amp/charge restore under maximum activate rate | tRP +2, tRAS +2, tRC +2 | Slightly raise VPP/VDD | Lower RAM temperature (airflow) |
| 24 | SoakRetain      | Retention over seconds — tREFI stretched too far for the weakest cells | tREFI -10000 (or back to 32768), tRFC +15 | VDD +0.02V | Lower RAM temperature (airflow) |
| 25 | QueueOverflow   | IMC command-queue overflow | tRC +2, tRRD_L +2, last tRRD_S +2 / tFAW +8 | - | Lower RAM temperature (airflow) |
| 26 | BidirectFabric  | FCLK marginal — retry capacity exceeded | - | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V | FCLK -33 MHz; reduce PBO/CO |
| 27 | BusTurnaround   | Bus collision on direction switch | tRDWR / tWRRD +2 | - | - |
| 28 | NTBurstFlush    | IMC write-queue overflow under sustained write pressure, same load as WriteFlood (the log names NTBurstFlushInv for the inverted-pattern phase) | tWR +6, tCCDL_WR2 +4 | - | - |
| 29 | SharedChain     | FCLK marginal — retry capacity exceeded | - | SoC Voltage +/-0.02V | FCLK -33 MHz; reduce PBO/CO |

## DQ Analysis

At the end of every run with errors (and in a log recovered after a crash)
RAMpage evaluates **where** the bits flipped: one data line of one memory chip,
or a timing that is marginal everywhere.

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
| Beat slip | A byte lane returned the data of its other beat — that device latched one bit time early or late (only shown when it occurs) |
| Tests | How many different tests hit the strongest line |
| Re-read | How the failing words read back on re-reading (see below) |
| Per error | With up to 8 errors: each error with test, line, beat and direction, plus `[re-read correct/same/other]` |

**Verdicts (`=>` lines).** From 8 errors on. All errors on one line → a weak
chip or pin rather than a timing; spread over all four lanes → a genuine timing
or voltage marginal; many tests on the same line → one weak spot found over and
over. Beat and burst verdicts only appear when the pattern is statistically
clear (p < 0.001): a line failing almost only on even or only on odd beats (one
strobe edge: duty cycle / edge skew), right after a level change (slow edge,
inter-symbol interference) or while holding its level (crosstalk, Vref offset),
errors bunched in the first or last word of the burst (preamble/DQS gating,
postamble/turnaround).

**Re-read.** On every error RAMpage flushes the failing word from the cache
and reads it from the DRAM again, eight times. The log line ends in
`rr=<correct>/<same wrong>/<other wrong>`, e.g. `rr=8/0/0`. Always correct
means the DRAM holds the right value and the first read went wrong (read path:
DRAM drive strength, ProcODT). Mixed means the read path is marginal for
exactly this data. The same wrong value every time means it is stored wrong:
write path (controller drive, RTT_WR/RTT_PARK) or a cell, but also a read error
that got written back, because tests that store only part of a cache line
(PartialWrite, RMWStorm, FalseShare, RandomRowMix) first fetch the whole line. The
analysis therefore only counts and gives no verdict on it. ProdCons and
CCDCross have no re-read.

**Few errors.** One or two errors allow no verdict, but `DQ pins` and `Per
error` are still written. A line that keeps showing up across several logs,
tests and settings is a hardware weak spot, not a timing.

Notes: `DQn` is the bit position as the memory controller sees it, not the pin
number on the memory chip (board routing reorders lines within a byte lane).
With data scrambling enabled, `Prior beat` loses its meaning. ProdCons and
CCDCross errors are skipped: their expected value is reconstructed from the
value read, so it says nothing about which bits flipped.

## Exit Codes

- `0` – All tests passed
- `2` – Errors found (RAM or FCLK unstable)

## Notes

- Order: each pass runs through the selected tests completely before the next
  pass begins — later passes run on warmed-up DIMMs
- **Fixed stress windows:** ActBurst, QueueOverflow, FullRowConflict, RowHopping,
  RowActSweep, PMICLoadStep, PartialWrite and RandomRowMix work in a fixed window instead of
  sweeping the whole buffer — 64 MiB (RandomRowMix: 256 MiB, four regions
  of 64 MiB). DependentChain,
  PointerChase (512 MiB) and AddrBitReverse (largest power-of-two block) slide
  their window through the buffer from iteration to iteration. Repeated hits
  on the same physical cells is what makes retention/timing-marginal errors
  visible; full-buffer coverage happens across passes (new seed → new window)
  or with `[10]` Full coverage. Low GB/s values for these tests are
  expected. SameBankCycle has no window: it repeats 3072 rounds on the same
  measured bank set instead.
- **Windows:** without Linux-style huge pages, the row/bank adjacency
  assumption (`DRAM_ROW`) that FullRowConflict/RowHopping rely on doesn't hold as
  reliably as on Linux — test depth is otherwise identical. (Even on Linux the
  guessed distances of FullRowConflict do not land in the same bank on the
  measured AM5 mapping.) SameBankCycle (11),
  ActBurst (23) and QueueOverflow (25) are unaffected: they measure which
  addresses actually share a bank (row-conflict latency channel) and work the
  same on both platforms.

## Build

Only needed if you don't want the prebuilt binaries from the releases.

```bash
make            # dev build ./rampage (-march=native, tied to this machine)
make dist       # RAMpage_v<version> + RAMpage_v<version>.exe
make install    # ~/.local: binary, icon, .desktop starter (no root); make uninstall removes it
```

`make dist` produces fully static, stripped single files built with
`-march=x86-64-v3` (AVX2/FMA/BMI) — never `-march=native` (would `SIGILL` on
other CPUs). There is deliberately no AVX-512 build: all DRAM traffic goes
through SSE2 intrinsics that compile identically at every ISA level, and across
all 30 tests an AVX-512 build was indistinguishable.

The Linux binary links against musl (`musl-gcc`; Arch `musl`, Debian/Ubuntu
`musl-tools`): a static glibc may itself be built for a newer CPU and then
crash with `SIGILL` before `main`. The build fails if either binary contains
an AVX-512 instruction.

The Windows `.exe` is cross-compiled with MinGW-w64 (`sudo apt install
gcc-mingw-w64-x86-64`); native builds via MSYS2/MinGW-w64 work the same way.
Without `make`:
```bash
x86_64-w64-mingw32-windres assets/rampage.rc -O coff -o rampage_res.o
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -std=c11 -static -s -march=x86-64-v3 -o RAMpage_windows.exe rampage.c rampage_res.o -lpthread -lm -ladvapi32
```

## Feedback

Bug reports, test results and questions are welcome as
[GitHub Issues](https://github.com/Jaffech/RAMpage/issues). For a failed run
please attach the `errorlog_*.log` (and the matching `.csv`) from `Errorlogs/`:
its header already carries the RAMpage version, platform, CPU/RAM and the run
configuration. Add your RAM kit and the timings/voltages you were testing.

## Support

RAMpage is free and stays free. If it helped you track down an unstable
setting and you'd like to say thanks, you can buy me a coffee on
[Ko-fi](https://ko-fi.com/jaffech).

---

## License

RAMpage is released under the Apache License 2.0. The full text is in
[`LICENSE`](LICENSE); the copyright and attribution notice is in
[`NOTICE`](NOTICE). The source tree bundles no third-party code.

---

Developed with the support of Claude (Anthropic).
