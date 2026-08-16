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
`rampage.rc` (which references `rampage.ico`) embeds the program icon into
the `.exe` — both files are included in the repo. `-ladvapi32` is required
for the interactive start menu (reads the CPU model name from the registry).
`-static` links `libwinpthread` statically — the `.exe` is therefore
self-contained and doesn't require users to install extra DLLs. For native
builds directly on Windows, MSYS2/MinGW-w64 works with the same command.

## Usage

```bash
./rampage                (Linux)
rampage.exe               (Windows)
```

No root/Administrator needed — RAMpage deliberately only uses normal
`mmap`/`VirtualAlloc` pages without special privileges. `sudo` on Linux is
actually discouraged: running the process through `sudo` (especially with
the common sudoers default `use_pty`) attaches it to a sudo-provided
pseudo-terminal relay instead of the real terminal directly — under the
kind of extreme load this tool generates, that can produce visible
artifacts in the `\r`-updating live progress line (see changelog v0.5.11).

One exception: automatic memory frequency detection (used by RefreshStr's
tREFI probing, see below) reads `/sys/firmware/dmi/tables/DMI` on Linux,
which most distributions restrict to root. Without root this fails
silently and RAMpage falls back to a hedge across three common speeds — no
functionality is lost, just precision. On Windows the same detection works
without elevated privileges. Either way, `[7] Edit RAM Frequency` lets you
enter or correct the value manually.

The menu shows system info (CPU, cores, RAM, detected memory frequency) and
the currently selected test settings, switchable via number keys to one of
the predefined presets:

```
Actual Testsettings
  Preset         : Standard Test
  RAM Usage      : 90%
  Time/Test      : 300s
  Iterations     : 2
  Tests selected : 23 / 23
  Est. total     : ~230 min

[1] Quick & Dirty      Est. Time: 48m    Tests 0-11          Time/Test: 120s  Iterations: 2
[2] Standard Test      Est. Time: 3.8h   Tests 0-22          Time/Test: 300s  Iterations: 2
[3] Overnight Burn-In  Est. Time: 11.5h  Tests 0-22          Time/Test: 600s  Iterations: 3
[4] FCLK Tests         Est. Time: 50m    Tests 8-10,12-13    Time/Test: 300s  Iterations: 2
[5] Non-FCLK Tests     Est. Time: 3.0h   Tests 0-7,11,14-22  Time/Test: 300s  Iterations: 2
[6] List available tests
[7] Edit RAM frequency (used by RefreshStr's tREFI probing)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[0] Start Test
[9] Exit
```

In the real terminal, the line of the currently active preset (here `[2]
Standard Test`) is shown entirely in green text — not visible in the plain
text example above without color support, but immediately recognizable in
the actual menu which preset is currently selected.


## Tests (Index 0–22, sorted by severity)

| #  | Name        | What is being tested |
|----|-------------|-------------------|
| 0  | DepChain    | Dependent read chain — errors propagate, a single bit error breaks the entire chain |
| 1  | PtrChase    | Random pointer-chasing — scattered, independent reads with high MLP, no prefetch possible |
| 2  | RefreshStr  | tREFI boundary stress — placed here because, per the user's temperature tracking, the thermal peak occurs right after DepChain/PtrChase, and retention errors are temperature-dependent |
| 3  | BitReversal | FFT bit-reversal access pattern — stresses address bits and dual-channel interleave |
| 4  | RMWStorm    | Read-modify-write storm (XOR/ADD/AND/OR) — cache coherency and write-combining |
| 5  | HammerStorm | Row-Hammer + simultaneous random write — maximum IMC command-queue stress |
| 6  | CacheEvict  | Organic LLC evictions without clflush — uncontrolled write-back bursts |
| 7  | WriteStorm  | NT-store write-queue flood — tWR under maximum write pressure |
| 8  | FabChain    | Dependent chains through a shared region — Fabric retry stress (FCLK, hardest of the 5 FCLK tests: combines a latency chain with cross-thread contention) |
| 9  | LLCThrash   | Simultaneous LLC eviction + NT-write flood — bidirectional Fabric stress (FCLK) |
| 10 | ShareStorm  | False-sharing storm at thread-region boundaries — MESI invalidation across the Fabric (FCLK) |
| 11 | BusTurn     | Read↔write bus-turnaround stress — tRDWR / tWRRD |
| 12 | FabricFld   | Parallel random cache-line requests — Infinity Fabric flood (FCLK, a simpler pure-flood mechanism, weaker than FabChain/LLCThrash/ShareStorm) |
| 13 | ProdCons    | Producer/consumer coherency storm — Fabric invalidations (FCLK, also a simpler flood mechanism) |
| 14 | RdRdStr     | Interleaved cross-region reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 15 | WrWrStr     | Interleaved cross-region writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 16 | BankConfl   | DRAM bank-conflict stress — tRC/tRAS/tRP under continuous conflict load |
| 17 | TLBStress   | TLB thrashing + page-walk IMC load — 4K page stride with random read order |
| 18 | SeqStorm    | NT-store burst + flush — IMC write buffer and tRFC under full load |
| 19 | RowCross    | Cross-row activations — stresses tRAS, tRC, tRRD_S/tRRD_L |
| 20 | TwoLane     | Dual-buffer interleave — DDR5 sub-channel IMC (2×32 bit) |
| 21 | Hammer      | Isolated Row-Hammer aggressor stress — refresh marginals without any other traffic |
| 22 | Random      | Pseudo-random data patterns, new seed every iteration |

The 5 FCLK tests (8, 9, 10, 12, 13) are deliberately not indexed
contiguously: the 3 hardest (FabChain, LLCThrash, ShareStorm — each
combining two stress mechanisms at once) sit within the Quick & Dirty
selection (tests 0-11), the 2 weaker pure-flood tests (FabricFld, ProdCons)
sit behind it.

## Live Display

While a test is running, the progress line shows — alongside percentage,
remaining time, and **the current test's** error count — the current
throughput in GB/s, computed from the bytes actually read/written per test,
not a flat estimate. The number varies strongly between tests: latency-bound
tests (DepChain, PtrChase) deliberately show low values, since they're
optimized for random access rather than throughput; pure bandwidth tests
(Random, WriteStorm) show values close to the actual memory bandwidth.

To keep the display from jumping around on every refresh, a moving average
of the last 10 samples (roughly one every 500ms) is shown. The final update
per test shows the **true average** over the complete test runtime (total
bytes ÷ total time, not just the last 10 samples) — this value is also
written to the `errorlog_*.log` file in the per-test block (`Bandwidth`, see
below); for comparisons between test runs or systems, that's the more
reliable number than the live, jumpy display.

## Error Behavior

The program stops **immediately on the first error** — no uncontrolled
continued writing on unstable RAM. On an error:
- A red `[FAIL]` block in the terminal with timestamp, test, thread, offset, expected and actual value, suspected cause, and a fix suggestion broken down into 4 sub-categories (Timings/Voltages/Misc/Resistance)
- A timestamped `errorlog_DDMMYY_HHMM.log` file in an `Errorlogs/` subfolder (created automatically at startup if it doesn't exist yet; flushed immediately, survives a system crash)
- A matching `errorlog_DDMMYY_HHMM.csv` (`;`-separated, `,` as the decimal mark, CRLF line endings) next to it, holding the per-test summary (`Test;Errors;Speed`) for direct import into a spreadsheet — written once at the end of the run, independent of pass/fail

The timestamp allows correlation with external logging software (e.g. a
temperature logger).

Additionally, after **every** completed test (regardless of the result),
the program writes a block to the log:
```
==================================================
Test       : DepChain
Duration   : 300 s
Bandwidth  : 42.81 GB/s
Errors     : 0
==================================================
```
This allows the complete test run (bandwidth per test, not just visible in
the terminal) to be analyzed afterwards, e.g. in a spreadsheet. The
`errorlog_*.csv` file next to it (see above) covers the same per-test data
in an actual `;`-separated CSV format, ready for direct import.

## What the Test Name Reveals on an Error

The "fix" is split into 4 sub-categories. `-` means: no suggestion in this
category yet for this test (leaving a free-text field blank would be more
confusing than a clear "nothing here").

| #  | Test        | Suspected Cause | Timings | Voltages | Misc | Resistance |
|----|-------------|--------------------------|---------|----------|------|------------|
| 0  | DepChain    | Latency marginal | tCL +2 / tRCD +1 | - | - | - |
| 1  | PtrChase    | Latency marginal | tCL +2 / tRCD +1 | - | - | - |
| 2  | RefreshStr  | Retention (temperature-dependent) | tREFI -5000 | - | Lower RAM temperature (airflow) | - |
| 3  | BitReversal | Address-bit error, dual-channel interleave issue | tRRD_S/tRRD_L +2 and tFAW +8 | Slightly raise VDDIO/VDD(Q) | - | - |
| 4  | RMWStorm    | Write-combining buffer error | tWR +6 | - | - | - |
| 5  | HammerStorm | IMC command-queue overflow | tRRD_S/tRRD_L +2 and tFAW +8 | - | - | - |
| 6  | CacheEvict  | Write-back timing issue | tWTR_S +2 / tWTR_L +2 | - | - | - |
| 7  | WriteStorm  | IMC write-queue overflow under sustained write pressure | tWR +6 | - | - | - |
| 8  | FabChain    | FCLK marginal — retry capacity exceeded | - | Raise VDDCR_SOC | Lower FCLK clock | - |
| 9  | LLCThrash   | FCLK marginal — retry capacity exceeded | - | Raise VDDCR_SOC | Lower FCLK clock | - |
| 10 | ShareStorm  | FCLK marginal — retry capacity exceeded | - | Raise VDDCR_SOC | Lower FCLK clock | - |
| 11 | BusTurn     | Bus collision on direction switch | tRDWR / tWRRD +2 | - | - | - |
| 12 | FabricFld   | FCLK marginal — Fabric unstable/in error correction | - | Raise VDDCR_SOC | Lower FCLK clock | - |
| 13 | ProdCons    | FCLK marginal — Fabric unstable/in error correction | - | Raise VDDCR_SOC | Lower FCLK clock | - |
| 14 | RdRdStr     | Bus collision on tightly consecutive reads (sub-channel/rank switch) | tRDRD_SC/SCL/SD/DD +1 | - | - | - |
| 15 | WrWrStr     | Bus collision on tightly consecutive writes (sub-channel/rank switch) | tWRWR_SC/SCL/SD/DD +1 | - | - | - |
| 16 | BankConfl   | Precharge/activate cycle too short under repeated access to the same bank | tRP/tRAS +1 and tRC +1/2 | - | - | - |
| 17 | TLBStress   | General data corruption under combined page-walk + data access | tCL/tRCD/tRP +1 | Slightly raise VDD(Q) | - | - |
| 18 | SeqStorm    | Refresh cycle too short — IMC write buffer overflows during the refresh pause | tRFC +15 | - | - | - |
| 19 | RowCross    | Row activation rate too high — precharge/activate cycle between neighboring rows violated | tRAS/tRC +1, tRRD_S/tRRD_L +2, possibly tFAW +8 | - | - | - |
| 20 | TwoLane     | Sub-channel synchronization error (DDR5 2×32-bit IMC) | Align sub-channel timings | Slightly raise VDDQ/VDDIO_MEM | - | - |
| 21 | Hammer      | Refresh marginal (retention) under isolated hammering | tREFI -5000 | - | Lower RAM temperature (airflow) | - |
| 22 | Random      | General data corruption, broad timing spectrum | Loosen primary timings and retest individual tests | Slightly raise VDD/VDDQ | - | - |


## Exit Codes

- `0` – All tests passed
- `2` – Errors found (RAM or FCLK unstable)

## Notes

- Root is not strictly required, but recommended (larger test buffer)
- Close all other memory-intensive applications beforehand
- **Program language:** The program's own visible output (menu, progress
  display, help, `[FAIL]` block including cause/fix suggestion) has been
  fully English since v0.5.7, regardless of which README language you're
  reading.
- Order: each pass runs through tests 0–22 completely, then pass 2 begins —
  this ensures thermal coverage (later passes run on warmed-up DIMMs)
- RefreshStr (test 2) deliberately runs right after DepChain/PtrChase — per
  the user's temperature tracking, the thermal peak occurs there, not in
  the middle of the suite as originally assumed; retention errors are
  temperature-dependent (corrected note — this entry was still stuck at
  the old index 12/"middle" from before the 0.4.9 reordering until v0.5.0)
- **Fixed stress windows (since v0.5.0):** Hammer, HammerStorm, BankConfl,
  and RowCross work in a fixed 64-MiB window (RefreshStr in 4 MiB),
  independent of the configured buffer size, that stays stable for the
  entire test duration, instead of sweeping once through the (often
  multi-GB, on large-RAM systems) thread buffer. Background: TM5/anta777
  ("Ryzen3D DDR5", "Absolut") also allocates ~85-90% of the available RAM,
  but works within that allocation using a fixed, much smaller window
  ("Testing Window Size (Mb)=1024" in both configs) — it's the repeat rate
  on the same physical cells that makes retention/coupling/marginal-timing
  errors visible in the first place. With a full sweep across a multi-GB
  buffer, each row/bank combination was touched only once for a fraction
  of a second; coverage of the entire buffer now emerges across different
  passes (new seed → new window) instead of within a single test run. Low
  GB/s values for these tests are therefore normal, not a bug.
- **Windows:** administrative privileges are not strictly required, but
  recommended (larger usable test buffer, otherwise Windows limits the
  process's working set more). Large buffers (multiple GiB) are reserved
  and committed via `VirtualAlloc` — no huge-pages support like on Linux
  (`MADV_HUGEPAGE`), since that would require `SeLockMemoryPrivilege` on
  Windows. **Row/bank adjacency (Hammer, HammerStorm, BankConfl,
  RowCross)**: `DRAM_ROW = 4096` assumes that adjacent virtual addresses
  are also physically adjacent DRAM cells — without huge pages that doesn't
  hold, any regular 4 KiB page can sit at an arbitrary physical address.
  These four tests therefore don't reliably hit the same physical row/bank
  boundaries on Windows as on Linux with transparent huge pages; test
  depth/behavior is otherwise identical to Linux.
