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

**Linux (Makefile):**
```bash
make
```
Builds `rampage` in the current directory. `make clean` cleans up, `make install`
copies it to `/usr/local/bin/`.

**Windows (cross-compile on Linux with MinGW-w64):**
```bash
sudo apt install gcc-mingw-w64-x86-64
make windows
```
Builds `rampage.exe` including the icon resource (`rampage.rc`/`rampage.ico`).
Equivalent to these manual steps if `make` isn't available:
```bash
x86_64-w64-mingw32-windres rampage.rc -O coff -o rampage_res.o
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -std=c11 -static -o rampage.exe rampage.c rampage_res.o -lpthread -lm -ladvapi32
```
`-ladvapi32` is required for the interactive start menu (reads the CPU model
name from the registry). `-static` links `libwinpthread` statically so the
`.exe` needs no extra DLLs. Native builds directly on Windows work the same
way via MSYS2/MinGW-w64.

## Usage

```bash
./rampage                (Linux)
rampage.exe               (Windows)
```

No root/Administrator needed — RAMpage only uses normal `mmap`/`VirtualAlloc`
pages. Avoid running it under `sudo` on Linux: depending on your sudoers
config it can attach the process to a pseudo-terminal relay instead of the
real terminal, which under this tool's extreme load can garble the live
progress line.

One exception: automatic RAM-frequency detection (used for RefreshStr's
tREFI probing) needs root on most Linux distributions to read
`/sys/firmware/dmi/tables/DMI`. Without it, detection just falls back to
hedging across three common speeds — no functionality lost, only precision.
Either way, `[7] Edit RAM Frequency + tREFI` lets you enter or correct the
frequency manually, plus optionally your actual BIOS-programmed tREFI value
(nCK) — with both known, RefreshStr probes exactly that one real interval
instead of hedging.

The menu shows system info and the current test settings, switchable via
number keys to one of the predefined presets:

```
Actual Testsettings
  Preset         : Standard Test
  RAM Usage      : 90%
  Time/Test      : 300s
  Iterations     : 2
  Tests selected : 29 / 29
  Est. total     : ~290 min

[1] Quick & Dirty      Est. Time: 1.0h   Tests 0-14           Time/Test: 120s  Iterations: 2
[2] Standard Test      Est. Time: 4.8h   Tests 0-28           Time/Test: 300s  Iterations: 2
[3] Overnight Burn-In  Est. Time: 14.5h  Tests 0-28           Time/Test: 600s  Iterations: 3
[4] FCLK Tests         Est. Time: 1.0h   Tests 11-13,15-17    Time/Test: 300s  Iterations: 2
[5] Non-FCLK Tests     Est. Time: 3.8h   Tests 0-10,14,18-28  Time/Test: 300s  Iterations: 2
[6] List available tests
[7] Edit RAM frequency + tREFI (used by RefreshStr's tREFI probing)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[0] Start Test
[9] Exit
```

## Tests (Index 0–28, sorted by severity)

| #  | Name        | What is being tested |
|----|-------------|-------------------|
| 0  | DepChain    | Dependent read chain — errors propagate, a single bit error breaks the entire chain |
| 1  | PtrChase    | Random pointer-chasing — scattered, independent reads with high MLP, no prefetch possible |
| 2  | SSOStorm    | Worst-case DQ switching patterns — simultaneous switching, crosstalk victim lane, write-DBI threshold |
| 3  | LoadStep    | Duty-cycled load transients (1–20 kHz sweep) — voltage droop when the regulator cannot follow |
| 4  | RefreshStr  | tREFI boundary stress (refresh window timing) |
| 5  | SoakRetain  | Multi-second retention soak — weak cells that decay long after a tREFI window has passed |
| 6  | BitReversal | FFT bit-reversal access pattern — stresses address bits and dual-channel interleave |
| 7  | RMWStorm    | Read-modify-write storm (XOR/ADD/AND/OR) — cache coherency and write-combining |
| 8  | HammerStorm | Row-Hammer + simultaneous random write — maximum IMC command-queue stress |
| 9  | CacheEvict  | Organic LLC evictions without clflush — uncontrolled write-back bursts |
| 10 | WriteStorm  | NT-store write-queue flood — tWR under maximum write pressure |
| 11 | FabricFld   | Parallel random cache-line requests — Infinity Fabric flood (FCLK) |
| 12 | LLCThrash   | Simultaneous LLC eviction + NT-write flood — bidirectional Fabric stress (FCLK) |
| 13 | ProdCons    | Producer/consumer coherency storm — Fabric invalidations (FCLK) |
| 14 | BusTurn     | Read↔write bus-turnaround stress — tRDWR / tWRRD |
| 15 | CCDCross    | Cross-CCD coherency storm — every transfer forced over IOD/Fabric (FCLK, multi-CCD only) |
| 16 | FabChain    | Dependent chains through a shared region — Fabric retry stress (FCLK) |
| 17 | ShareStorm  | False-sharing storm — MESI invalidation cascade (FCLK) |
| 18 | FAWStorm    | Maximum row-activate rate — one cache line per row, tFAW / tRRD and VPP current |
| 19 | MaskWr      | Partial-line writes — byte masking and the on-die-ECC read-modify-write path |
| 20 | RdRdStr     | Interleaved cross-region reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 21 | WrWrStr     | Interleaved cross-region writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 22 | BankConfl   | DRAM bank-conflict stress — tRC/tRAS/tRP under continuous conflict load |
| 23 | TLBStress   | TLB thrashing + page-walk IMC load — 4K page stride with random read order |
| 24 | SeqStorm    | NT-store burst + flush — IMC write buffer and tRFC under full load |
| 25 | RowCross    | Cross-row activations — stresses tRAS, tRC, tRRD_S/tRRD_L |
| 26 | TwoLane     | Dual-buffer interleave — DDR5 sub-channel IMC (2×32 bit) |
| 27 | Hammer      | Isolated Row-Hammer aggressor stress — refresh marginals without any other traffic |
| 28 | Random      | Pseudo-random data patterns, new seed every iteration |

The 6 FCLK tests (11, 12, 13, 15, 16, 17) are deliberately not indexed
contiguously: the 3 with the highest measured Fabric load (FabricFld,
LLCThrash, ProdCons) sit within the Quick & Dirty selection (tests 0-14),
the weaker ones (CCDCross, FabChain, ShareStorm) sit behind it. CCDCross is
placed there because its Fabric load has not been measured yet — that
requires a multi-CCD CPU — and Quick & Dirty is meant to contain exactly 3
FCLK tests.

CCDCross reports itself as SKIP on single-CCD CPUs, with the reason shown in
the result table, the log and the CSV. It is not silently replaced by a
weaker test.

Note when comparing against older runs: the index-to-test mapping changed in
v0.7.3, in v0.8.0 (SSOStorm/LoadStep inserted at 2/3) and in v0.8.1
(SoakRetain at 5, CCDCross at 15). Logs and result CSVs record the test
*name*, so they stay comparable across versions — only hand-written index
selections refer to different tests afterwards.

## Live Display

While a test runs, the progress line shows percentage, remaining time, the
current test's error count, and live throughput in GB/s (a moving average,
refreshed roughly every 500ms). The final value per test is the true
average over the whole test (total bytes ÷ total time) — also written to
the log's `Bandwidth` field; use that one for comparisons across runs, not
the live number. Values vary a lot between tests: latency-bound tests
(DepChain, PtrChase) are deliberately low, since they're optimized for
random access rather than throughput; pure bandwidth tests (Random,
WriteStorm) are close to actual memory bandwidth.

## Error Behavior

The program stops **immediately on the first error** — no uncontrolled
continued writing on unstable RAM. On an error:
- A red `[FAIL]` block in the terminal with timestamp, test, thread, offset, expected/actual value, suspected cause, and a fix suggestion (Timings/Voltages/Misc)
- A timestamped `errorlog_DDMMYY_HHMM.log` in `Errorlogs/` (created automatically; flushed immediately, survives a crash)
- A matching `errorlog_DDMMYY_HHMM.csv` (`;`-separated, `,` decimal mark, CRLF) with the per-test summary (`Test;Errors;Speed`), written once at the end of the run regardless of pass/fail

The timestamp allows correlation with external logging software (e.g. a
temperature logger).

After **every** completed test, regardless of result, the program also
writes a block to the log:
```
==================================================
Test       : DepChain
Duration   : 300 s
Bandwidth  : 42.81 GB/s
Errors     : 0
==================================================
```

## What the Test Name Reveals on an Error

The "fix" is split into 3 sub-categories. `-` means: no suggestion in this
category yet for this test.

| #  | Test        | Suspected Cause | Timings | Voltages | Misc |
|----|-------------|--------------------------|---------|----------|------|
| 0  | DepChain    | Latency marginal | tCL +2 / tRCD +1 | VDD(Q) +0.02V | - |
| 1  | PtrChase    | Latency marginal | tCL +2 / tRCD +1 | VDD(Q) +0.02V | - |
| 2  | SSOStorm    | Signal integrity — switching current, crosstalk or write-DBI threshold (the log names the pattern: SSOSolid / SSOSolidInv / SSOVictim / SSOCheck) | - | VDDQ +0.02V / VDDIO +0.02V | Check DQ drive strength / termination (board-specific) |
| 3  | LoadStep    | Voltage droop under load transients — regulator cannot follow | - | VDD/VDDQ +0.02V | Raise VDDIO_MEM slightly; note the PMIC voltage lock on some kits |
| 4  | RefreshStr  | Retention (temperature-dependent) | tREFI -5000 | - | Lower RAM temperature (airflow) |
| 5  | SoakRetain  | Retention over seconds — tREFI stretched too far for the weakest cells | tREFI -10000 (or back to 32768) | VDD +0.02V | Lower RAM temperature (airflow) |
| 6  | BitReversal | Address-bit error, dual-channel interleave issue | tRRD_S/tRRD_L +2 and tFAW +8 | VDDIO +0.02V | - |
| 7  | RMWStorm    | Write-combining buffer error | tWR +6 | - | - |
| 8  | HammerStorm | IMC command-queue overflow | tRRD_S/tRRD_L +2 and tFAW +8 | - | - |
| 9  | CacheEvict  | Write-back timing issue | tWTR_S +2 / tWTR_L +2 | - | - |
| 10 | WriteStorm  | IMC write-queue overflow under sustained write pressure | tWR +6 | - | - |
| 11 | FabricFld   | FCLK marginal — Fabric unstable/in error correction | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 12 | LLCThrash   | FCLK marginal — retry capacity exceeded | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 13 | ProdCons    | FCLK marginal — Fabric unstable/in error correction | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 14 | BusTurn     | Bus collision on direction switch | tRDWR / tWRRD +2 | - | - |
| 15 | CCDCross    | FCLK/IOD marginal — cross-CCD coherency path unstable | - | SoC Voltage +/-0.02V, VDDIO_MEM +0.02V | FCLK -33 MHz; check UCLK=MCLK coupling |
| 16 | FabChain    | FCLK marginal — retry capacity exceeded | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 17 | ShareStorm  | FCLK marginal — retry capacity exceeded | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 18 | FAWStorm    | Row-activate rate too high — activate window violated | tFAW +8, tRRD_S/tRRD_L +2, tRC +1 | VPP +0.02V | - |
| 19 | MaskWr      | Partial-write path — byte masking / on-die-ECC read-modify-write | tWR +6, tWTR_S/tWTR_L +2 | - | - |
| 20 | RdRdStr     | Bus collision on tightly consecutive reads (sub-channel/rank switch) | tRDRD_SC/SCL/SD/DD +1 | - | - |
| 21 | WrWrStr     | Bus collision on tightly consecutive writes (sub-channel/rank switch) | tWRWR_SC/SCL/SD/DD +1 | - | - |
| 22 | BankConfl   | Precharge/activate cycle too short under repeated access to the same bank | tRP/tRAS +1 and tRC +1/2 | - | - |
| 23 | TLBStress   | General data corruption under combined page-walk + data access | tCL/tRCD/tRP +1 | VDD(Q) +0.02V | - |
| 24 | SeqStorm    | Refresh cycle too short — IMC write buffer overflows during the refresh pause | tRFC +15 | - | - |
| 25 | RowCross    | Row activation rate too high — precharge/activate cycle between neighboring rows violated | tRAS/tRC +1, tRRD_S/tRRD_L +2, possibly tFAW +8 | - | - |
| 26 | TwoLane     | Sub-channel synchronization error (DDR5 2×32-bit IMC) | Align sub-channel timings | Slightly raise VDDQ/VDDIO_MEM | - |
| 27 | Hammer      | Refresh marginal (retention) under isolated hammering | tREFI -5000 | - | Lower RAM temperature (airflow) |
| 28 | Random      | General data corruption, broad timing spectrum | Loosen primary timings and retest individual tests | Slightly raise VDD/VDDQ | - |

## Exit Codes

- `0` – All tests passed
- `2` – Errors found (RAM or FCLK unstable)

## Notes

- Root is not strictly required, but recommended (larger test buffer)
- Close all other memory-intensive applications beforehand
- **Program language:** the program's own output (menu, progress display,
  `[FAIL]` block) is fully English since v0.5.7, regardless of which README
  language you're reading
- Order: each pass runs through tests 0–26 completely before the next pass
  begins — later passes run on warmed-up DIMMs
- **Fixed stress windows:** Hammer, HammerStorm, BankConfl, and RowCross
  work in a fixed 64-MiB window (RefreshStr in 4 MiB) instead of sweeping
  the whole buffer — repeated hits on the same physical cells is what makes
  retention/timing-marginal errors visible in the first place; full-buffer
  coverage happens across passes (new seed → new window) instead. Low GB/s
  values for these tests are expected, not a bug.
- **Windows:** administrative privileges are recommended but not required
  (larger usable buffer). Without Linux-style huge pages, the row/bank
  adjacency assumption (`DRAM_ROW`) that Hammer/HammerStorm/BankConfl/
  RowCross rely on doesn't hold as reliably as on Linux — test depth is
  otherwise identical.
