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

This README covers what a first run needs. Everything else (settings in
detail, live display, log format, DQ analysis, build) is in
**[misc/Details.md](misc/Details.md)**.

## Usage

Download the binary for your platform from the releases — one file each,
nothing to install:

```
./RAMpage_v<version>      (Linux)
RAMpage_v<version>.exe  (Windows)
```

- The only CPU requirement is **AVX2**: every AMD Zen (Ryzen 1000 and newer)
  and every Intel since Haswell (2013).
- Linux needs no root. Avoid `sudo`: it can garble the live progress line.
  On Windows the program asks for admin rights via UAC (larger usable buffer).
- Close all other memory-intensive applications beforehand.
- The Windows `.exe` is **not code-signed**. SmartScreen may warn on first
  start ("More info" → "Run anyway") and virus scanners may flag it falsely.
  The complete source is in this repository and can be
  [built yourself](misc/Details.md#build).

The menu shows system info and the current test settings, switchable to one of
the predefined presets:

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

- **Quick & Dirty** runs its 15 tests in order of measured detection rate, so
  the first FAIL surfaces early. All other presets run in index order.
- `[7]` RAM frequency is not auto-detected; it only goes into the log header.
- `[9]` Sound alerts on failed tests and at the end of a run (off by default).
- `[10]` **Full coverage** (off by default): eleven tests normally hammer one
  window of their buffer per pass. With the mode on, the window walks through
  the whole buffer within one pass, at the cost of fewer repetitions per row.
  Turn it on to hunt defects tied to a location; leave it off for the most
  repetitions on the same cells (marginal timings, retention). The total run
  time stays the same.
- `[11]`/`[12]` save and load profiles (RAM %, Time/Test, Iterations, test
  selection) as text files in `Profiles/`.
- **Q** (or Ctrl+C) stops the run; the results so far are shown and logged.

More on sound, full coverage, profiles and the size scale for large kits:
[misc/Details.md](misc/Details.md#settings).

## Tests (Index 0–29, sorted by severity)

The order is based on measurement, weighted by how uniquely a test covers a
failure mechanism ([details](misc/Details.md#test-order-and-presets)).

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

CCDCross reports itself as SKIP on single-CCD CPUs (reason in the result
table, log and CSV); it is not silently replaced by a weaker test.

## During and After a Run

The progress line shows percentage, remaining time, the current test's error
count and throughput in GB/s. **The GB/s figure is not a memory bandwidth and
not comparable to AIDA64 & co.**: it is the data the test code requested,
divided by wall-clock time. The tests are built to be hard on the memory, not
fast, so low values are expected ([typical values](misc/Details.md#live-display)).

On the first error the program **stops the affected test** and moves on to the
next one; the rest of the run shows which other tests fail on the same
settings. A red `[FAIL]` block shows test, thread, offset, expected and actual
value, the suspected cause and a fix suggestion.

Every run writes `errorlog_DDMMYY_HHMM.log` and a matching `.csv` to
`Errorlogs/`. The header carries version, platform, CPU/RAM and the run
configuration. The log is flushed immediately and survives a crash; after a
freeze or reboot the next start rebuilds the analysis from it
([log format](misc/Details.md#log-files)).

A run with errors ends with a **DQ analysis**: which byte lane and data line
the bits flipped on, whether one weak chip or pin keeps failing or a timing is
marginal everywhere, and whether a re-read returns the correct value (read
path) or the same wrong one (write path or cell). How to read it:
[misc/Details.md](misc/Details.md#dq-analysis).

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
