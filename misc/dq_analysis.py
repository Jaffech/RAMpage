#!/usr/bin/env python3
"""DQ analysis for RAMpage error logs that end without a RESULT line.

A run cut off by a freeze, reboot, BSOD or a closed console window never
reaches the DQ analysis RAMpage prints at the very end. This script rebuilds
it from the ERROR lines of every such log in one folder -- the same
evaluation and the same output as print_dq_analysis() in rampage.c (state of
v0.9.9: beat parity, burst word, level on the beat before, tests per pin).

RAMpage itself does the same for the newest log on its next start (v0.9.4);
this script is for every log of a folder at once, e.g. one sent in by a
tester.

Usage:  python dq_analysis.py [--threads N] [--all] [folder]
        default folder: the one this script lives in
        --threads N: thread count for logs without a Config line (< v0.8.14)
        --all: also the logs that have a RESULT line (re-decodes their
               DQ analysis, see below)
The logs are only read, never written.

Logs before v0.11.4 with a thread count that is not a power of two
------------------------------------------------------------------
Most tests log the offset relative to their own thread region, which up to
v0.11.3 started at  T * (buffer / threads).  At 6/12/24 threads that start
is  T * residue  bytes off a 1 KiB boundary (residue = chunk mod 1024, one of
0/341/682; five values at 10/20 threads, seven at 14/28), so pin, lane, beat
and burst word of thread 1+ errors cannot be read straight from the offset.
The script places such an error at  offset + T * residue  and decodes every
flipped bit from the byte it really sits in.  The residue comes from the
SubChannelPair high-half errors of any thread but the last (offset mod 8 =
(residue / 2) mod 8).  If it stays ambiguous, thread 1+ errors of the
thread regions are left out and counted as skipped.  FalseShare (offset from
the buffer start) and SharedChain (own buffer) are always placed as logged.
RAMpage's own DQ analysis in such logs decoded the offset straight; --all
recomputes it.
"""

import argparse
import math
import os
import re
import sys
from pathlib import Path

MAX_ERRORS = 1024       # same cap as g_errlog in rampage.c
DQ_LIST_MAX = 8         # up to this many usable errors: one line per error
DQ_SIGNIFICANCE = 0.001
RECOVERED_MARK = "DQ analysis recovered from this log"   # appended since v0.9.4
ERROR_RE = re.compile(r"^ERROR\s+T\s*(-?\d+)\s+(\S+)\s+offset=0x([0-9a-fA-F]+)"
                      r"\s+exp(~?)=0x([0-9a-fA-F]+)\s+got=0x([0-9a-fA-F]+)")
NAME_RE = re.compile(r"^errorlog_(\d\d)(\d\d)(\d\d)_(\d\d)(\d\d)\.log$")
CONFIG_RE = re.compile(r"^Config:\s*(\d+) threads")
VERSION_RE = re.compile(r"^RAMpage:\s*v(\d+)\.(\d+)\.(\d+)")
# The `~` exists since v0.8.15 (for CCDCross since v0.9.9). These two are the
# tests with a reconstructed expected value, so older logs go by name. Since
# v0.12.1 they also log exact values without the `~` (pc_recover() in
# rampage.c), so from v0.9.9 on only the mark counts.
RECONSTRUCTED = ("ProdCons", "CCDCross")
MARKED_SINCE = (0, 9, 9)
# Thread regions start on 4 KiB boundaries since this version.
ALIGNED_SINCE = (0, 11, 4)
WHOLE_BUFFER = ("FalseShare", "ShareStorm")   # offset from the buffer start
OWN_BUFFER = ("SharedChain", "FabChain")      # own 64-byte aligned buffer
HI_HALF = ("SubChPairHi", "SubChPairSwHi", "TwoLaneHi", "TwoLaneSwHi")


def read_log(path, everything=False):
    """Return (finished, aborted, errors, logged, threads, version).

    errors as (thread, name, offset, exp, got, reconstructed); threads is 0
    without a Config line, version (0, 0, 0) without a RAMpage line.  A
    finished log returns no errors unless `everything` is set.
    """
    errors, logged, aborted, finished = [], 0, False, False
    threads, version = 0, (0, 0, 0)
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("RESULT:") or RECOVERED_MARK in line:
                if not everything:
                    return True, False, [], 0, threads, version
                finished = True
            if line.startswith("ABORTED:"):
                aborted = True   # v0.10.1: stopped manually, not a crash
            m = CONFIG_RE.match(line)
            if m:
                threads = int(m.group(1))
            m = VERSION_RE.match(line)
            if m:
                version = tuple(int(g) for g in m.groups())
            # FAIL lines repeat the first ERROR line of a test -- skip them.
            if not line.startswith("ERROR "):
                continue
            logged += 1
            if len(errors) == MAX_ERRORS:
                continue
            m = ERROR_RE.match(line)
            if not m:
                continue
            name = m.group(2)
            recon = m.group(4) == "~" or (name in RECONSTRUCTED
                                          and version < MARKED_SINCE)
            errors.append((int(m.group(1)), name, int(m.group(3), 16),
                           int(m.group(5), 16), int(m.group(6), 16), recon))
    return finished, aborted, errors, logged, threads, version


def pow2(n):
    return n > 0 and n & (n - 1) == 0


def residues(n):
    """Possible values of (buffer / n) mod 1024 for a 2-MiB-multiple buffer."""
    return sorted({((k << 21) // n) % 1024 for k in range(n)})


def in_region(name, recon):
    """Errors whose offset is relative to the thread region."""
    return not recon and name not in WHOLE_BUFFER + OWN_BUFFER


def place_errors(errors, threads, version):
    """Address of each logged word (only its value mod 1024 matters).

    Returns (placed, note): placed as (name, start, exp, got, reconstructed)
    with start None where the address is unknown; note is a list of lines.
    """
    shifted = [e for e in errors if e[0] != 0 and in_region(e[1], e[5])]
    if version >= ALIGNED_SINCE or not shifted:
        return [e[1:] for e in errors], []
    if not threads:
        note = ["  No Config line: thread 1+ errors decoded as at 8/16/32"
                " threads (else pass --threads N)."]
        if any(e[2] % 8 for e in shifted):
            note.append("  Some thread 1+ offsets are not 8-byte aligned: the"
                        " thread count was not a power of two.")
        return [e[1:] for e in errors], note
    if pow2(threads):
        return [e[1:] for e in errors], []

    cands = residues(threads)
    for tid, name, off, *_ in errors:
        if name in HI_HALF and 0 <= tid < threads - 1:
            cands = [r for r in cands if (r // 2) % 8 == off % 8]
    residue = cands[0] if len(cands) == 1 else None
    placed = []
    for tid, name, off, exp, got, recon in errors:
        if tid == 0 or not in_region(name, recon):
            start = off
        elif residue is None or tid < 0:
            start = None
        else:
            start = off + tid * residue
        placed.append((name, start, exp, got, recon))
    note = [f"  {threads} threads, log before v0.11.4: thread regions start"
            f" thread x (chunk mod 1024) off alignment."]
    if residue is not None:
        note.append(f"  chunk mod 1024 = {residue} (from the SubChannelPair"
                    " high-half offsets): thread 1+ errors decoded at that"
                    " shift.")
    else:
        lost = sum(1 for p in placed if p[1] is None)
        note.append(f"  chunk mod 1024 unknown (one of {cands}): {lost}"
                    " thread 1+ error(s) left out.")
    return placed, note


# Names of logs written before the v0.10.7 and v0.12.0 renames, so that old
# and new logs in one folder count the same test once.
LEGACY_NAMES = {
    "CacheEvict": "LLCEvict", "MaskWr": "PartialWrite",
    "RdRdStr": "RdRdStress", "DepChain": "DependentChain",
    "PtrChase": "PointerChase", "TLBStress": "TLBWalk",
    "BitReversal": "AddrBitReverse", "WrWrStr": "RandomRowMix",
    "RowCycle": "SameBankCycle", "FAWStorm": "RowActSweep",
    "ShareStorm": "FalseShare", "RefreshStr": "REFIBoundary",
    "BankConfl": "FullRowConflict", "Random": "RandomData",
    "LoadStep": "PMICLoadStep", "RowCross": "RowHopping",
    "WriteStorm": "WriteFlood", "FabricFld": "FabricFlood",
    "ActStorm": "ActBurst", "HammerStorm": "QueueOverflow",
    "LLCThrash": "BidirectFabric", "BusTurn": "BusTurnaround",
    "FabChain": "SharedChain",
    # v0.12.0
    "WrWrStress": "RandomRowMix", "FourActWindow": "RowActSweep",
}


def test_family(name):
    """Tests that log under a phase or variant name count as ONE test."""
    for prefix, family in (("SSO", "SSOToggle"),
                           ("SubChPair", "SubChannelPair"),
                           ("TwoLane", "SubChannelPair"),
                           ("NTBurstFlush", "NTBurstFlush"),
                           ("SeqStorm", "NTBurstFlush"),
                           ("ActBurstAgg", "ActBurst")):
        if name.startswith(prefix):
            return family
    return LEGACY_NAMES.get(name, name)


def binom_tail(n, k, p):
    """P(X >= k) for X ~ Bin(n, p)."""
    if k == 0:
        return 1.0
    if k > n:
        return 0.0
    if p >= 1.0:
        return 1.0
    if p <= 0.0:
        return 0.0
    return sum(math.exp(math.lgamma(n + 1.0) - math.lgamma(i + 1.0)
                        - math.lgamma(n - i + 1.0)
                        + i * math.log(p) + (n - i) * math.log1p(-p))
               for i in range(k, n + 1))


def flips(start, exp, got):
    """Every flipped bit of a word whose first byte sits at `start`.

    Yields (bit, pin, beat, prior): bit b lies in byte start + b/8 of the
    line; prior is None on an even beat or when the beat before lies outside
    the logged word, else True if the pin toggled into that beat.  At an
    8-byte aligned start this is bit b -> DQ(b mod 32), beat 2w + (b >= 32).
    """
    x = exp ^ got
    for b in range(64):
        if not (x >> b) & 1:
            continue
        addr = start + b // 8
        prior = None
        if addr % 8 >= 4 and b >= 32:   # odd beat, previous beat in the word
            prior = bool(((exp >> b) ^ (exp >> (b - 32))) & 1)
        yield b, 8 * (addr % 4) + b % 8, (addr % 64) // 4, prior


def dq_analysis(errors):
    """Lines of the DQ analysis, empty if no error is usable.

    errors as (name, start, exp, got, reconstructed), start None = unknown.
    """
    lane = [0] * 4          # errors touching that byte lane
    even = [0] * 32         # flips per pin on even beats ...
    odd = [0] * 32          # ... and on odd beats
    toggled = [0] * 32      # odd-beat flips after the pin toggled ...
    held = [0] * 32         # ... / held its level
    base_tog = [0] * 32     # beat pairs in usable words that toggle the pin
    base_n = [0] * 32       # beat pairs of the pin inside usable words
    word = [0] * 8          # errors per word of the line
    wused = 0               # errors counted in word
    used = skipped = single = multi = one_lane = to_zero = to_one = slip = 0
    usable = []

    for err in errors:
        name, start, exp, got, recon = err
        x = exp ^ got
        if recon or x == 0 or start is None:
            skipped += 1
            continue
        used += 1
        usable.append(err)
        fl = list(flips(start, exp, got))
        # ProdCons and CCDCross check word 0 of a slot only (usable errors
        # since v0.12.1): kept out of the burst words, else they fake a
        # burst-start finding.
        if name not in RECONSTRUCTED:
            wused += 1
            for w in {beat // 2 for _, _, beat, _ in fl}:
                word[w] += 1

        # Beat slip: the byte holds what its lane carries in the other beat
        # of the word (address a and a^4 are one lane); at least two bits.
        lanes, slipped = set(), False
        for b in range(8):
            byte = (x >> (8 * b)) & 0xFF
            if byte:
                addr = start + b
                lanes.add(addr % 4)
                o = (addr ^ 4) - start
                if 0 <= o < 8:
                    other = ((exp >> (8 * o)) ^ (exp >> (8 * b))) & 0xFF
                    slipped |= byte == other and bin(byte).count("1") >= 2
        for ln in lanes:
            lane[ln] += 1
        slip += slipped
        one_lane += len(lanes) == 1

        # Base rate: how often the data toggles a pin from an even to the
        # following odd beat, over the beat pairs inside the logged word.
        for b in range(4):
            addr = start + b
            if addr % 8 >= 4:
                continue
            for k in range(8):
                p = 8 * (addr % 4) + k
                base_n[p] += 1
                if ((exp >> (8 * b + k)) ^ (exp >> (8 * b + k + 32))) & 1:
                    base_tog[p] += 1

        for b, p, beat, prior in fl:
            if beat & 1:
                odd[p] += 1
            else:
                even[p] += 1
            if prior is True:
                toggled[p] += 1
            elif prior is False:
                held[p] += 1
        if len(fl) == 1:
            single += 1
            if (exp >> fl[0][0]) & 1:
                to_zero += 1
            else:
                to_one += 1
        else:
            multi += 1

    if used == 0:
        return []

    pinhist = [even[p] + odd[p] for p in range(32)]
    total = sum(pinhist)
    tog_all = sum(base_tog)
    n_all = sum(base_n)

    def toggle_rate(p):
        """Toggle rate of the OTHER 31 pins (the failing pin's own words
        are selected by the effect)."""
        n = n_all - base_n[p]
        return (tog_all - base_tog[p]) / n if n else 0.5

    # Hit pins, strongest first, ties keep the lower pin first.
    order = sorted((p for p in range(32) if pinhist[p]),
                   key=lambda p: (-pinhist[p], p))

    out = [
        f"  DQ analysis ({used} error(s) usable, {skipped} skipped):",
        f"    Byte lanes  :  L0 {lane[0]:<6} L1 {lane[1]:<6} "
        f"L2 {lane[2]:<6} L3 {lane[3]:<6}",
    ]

    # Every hit pin, four per line, capped at twelve.
    shown = min(len(order), 12)
    row = ""
    for k in range(shown):
        p = order[k]
        cell = f"DQ{p} {pinhist[p]} ({even[p]}/{odd[p]})"
        row += f"{cell:<20}"
        if k % 4 == 3 or k + 1 == shown:
            label = "DQ pins     :" if k < 4 else "             "
            out.append(f"    {label}  {row}")
            row = ""
    if len(order) > shown:
        out.append(f"                   +{len(order) - shown} more pin(s)")
    out.append("                   flips (even/odd beat), strongest first")

    out.append("    Burst words :  "
               + "  ".join(f"W{i} {word[i]}" for i in range(8))
               + "   (Wn = beats 2n/2n+1)")

    # Level of the pin on the beat before an odd-beat flip, against how often
    # the data toggles a pin anyway (toggle_rate).
    lines = 0
    for p in order[:3]:
        if not toggled[p] + held[p]:
            continue
        label = "             " if lines else "Prior beat  :"
        lines += 1
        rate = 100.0 * toggle_rate(p)
        out.append(f"    {label}  DQ{p:<2} {toggled[p]} after a toggle, "
                   f"{held[p]} after a hold   (data toggles a pin {rate:.0f}%)")

    out.append(f"    Flip width  :  {single} x single-bit, {multi} x multi-bit"
               f"   (1->0: {to_zero}, 0->1: {to_one})")
    out.append(f"    Confinement :  {one_lane}/{used} error(s) inside a single"
               " byte lane")
    if slip:
        out.append(f"    Beat slip   :  {slip}/{used} error(s) carry the other"
                   " beat's byte in a lane")

    # How many different tests found the strongest pin.
    fam_all = {test_family(e[0]) for e in usable}
    on_top = [e for e in usable
              if any(p == order[0] for _, p, _, _ in flips(*e[1:4]))]
    fam_top = {test_family(e[0]) for e in on_top}
    if len(fam_all) > 1:
        out.append(f"    Tests       :  {len(fam_all)} different test(s), "
                   f"{len(fam_top)} of them hit DQ{order[0]}")

    # Few errors: no verdict, but each one on its own line.
    if used <= DQ_LIST_MAX:
        for n, (name, start, exp, got, _) in enumerate(usable):
            fl = list(flips(start, exp, got))
            cells = []
            for b, p, beat, prior in fl[:3]:
                level = {None: "", True: " after toggle",
                         False: " after hold"}[prior]
                cells.append(f"DQ{p} beat {beat} "
                             f"{'1->0' if (exp >> b) & 1 else '0->1'}{level}")
            row = ", ".join(cells)
            if len(fl) > 3:
                row += f", +{len(fl) - 3} more"
            label = "             " if n else "Per error   :"
            out.append(f"    {label}  {name:<12}  {row}")

    # Verdicts, only from a sample size that can be told apart from chance.
    if used < 8:
        out.append("    => too few errors for a pattern verdict")
        return out

    lanes_used = [ln for ln in range(4) if lane[ln]]
    top = order[0]
    if len(lanes_used) == 1 and pinhist[top] * 10 >= total * 8:
        out += [f"    => all errors on byte lane {lanes_used[0]}, "
                f"{100.0 * pinhist[top] / total:.0f}% of them on DQ{top} "
                f"(bits {top}/{top + 32}):",
                "       one DQ pin - points at a defective device or pin, not"
                " at a timing marginal"]
    elif len(lanes_used) == 1:
        ln = lanes_used[0]
        out += [f"    => all errors on byte lane {ln} (bits {ln * 8}-{ln * 8 + 7}"
                f" and {ln * 8 + 32}-{ln * 8 + 39}): one byte lane,",
                "       i.e. one device rather than a global timing marginal"]
    elif len(lanes_used) == 4:
        out += ["    => spread over all four byte lanes: consistent with a"
                " timing or",
                "       voltage marginal, not with a single defective device"]
    else:
        out.append(f"    => {len(lanes_used)} of 4 byte lanes affected - no clear"
                   " single-device pattern")

    # One weak spot found by many tests.
    if len(fam_top) >= 3 and len(on_top) * 10 >= used * 8:
        out += [f"    => {len(fam_top)} different tests all found DQ{top}: one"
                " weak spot found over and over,",
                f"       not {len(fam_top)} separate problems - which tests"
                " failed says little about the timing"]

    # Beat parity and prior level, per strongest pin.
    for p in order[:3]:
        ev, od = even[p], odd[p]
        n_odd = toggled[p] + held[p]
        bt = toggle_rate(p)
        if 2.0 * binom_tail(pinhist[p], max(ev, od), 0.5) < DQ_SIGNIFICANCE:
            out += [f"    => DQ{p}: {max(ev, od)} of {pinhist[p]} flips on "
                    f"{'even' if ev > od else 'odd'} beats - one half of every"
                    " beat pair,",
                    "       i.e. one DQS edge of that pin: consistent with duty"
                    " cycle / edge skew"]
        if binom_tail(n_odd, toggled[p], bt) < DQ_SIGNIFICANCE:
            out += [f"    => DQ{p} fails right after changing level "
                    f"({toggled[p]}/{n_odd}; the data toggles a pin "
                    f"{100.0 * bt:.0f}%):",
                    "       slow edge / inter-symbol interference on that pin"]
        elif binom_tail(n_odd, held[p], 1.0 - bt) < DQ_SIGNIFICANCE:
            out += [f"    => DQ{p} fails while holding its level "
                    f"({held[p]}/{n_odd}; the data holds a pin "
                    f"{100.0 * (1.0 - bt):.0f}%):",
                    "       crosstalk from switching neighbours or a Vref"
                    " offset"]

    # Burst start and end.
    if binom_tail(wused, word[0], 1.0 / 8.0) < DQ_SIGNIFICANCE:
        out += [f"    => {word[0]}/{wused} errors in the first word of the burst"
                " (beats 0-1, 12% expected):",
                "       burst start - preamble / DQS gating rather than the"
                " data eye"]
    if binom_tail(wused, word[7], 1.0 / 8.0) < DQ_SIGNIFICANCE:
        out += [f"    => {word[7]}/{wused} errors in the last word of the burst"
                " (beats 14-15, 12% expected):",
                "       burst end - postamble / write-to-read turnaround"]
    return out


def name_key(path):
    """Chronological order from errorlog_DDMMYY_HHMM.log, others at the end."""
    m = NAME_RE.match(path.name)
    if not m:
        return (1, path.name)
    dd, mo, yy, hh, mi = m.groups()
    return (0, yy + mo + dd + hh + mi)


def main():
    ap = argparse.ArgumentParser(
        description="DQ analysis for RAMpage error logs without RESULT line.")
    ap.add_argument("--threads", type=int, default=0,
                    help="thread count for logs without a Config line")
    ap.add_argument("--all", action="store_true",
                    help="also analyse logs that have a RESULT line")
    ap.add_argument("folder", nargs="?",
                    default=str(Path(__file__).resolve().parent))
    opt = ap.parse_args()
    folder = Path(opt.folder)
    if not folder.is_dir():
        print(f"Not a folder: {folder}")
        return 1

    logs = sorted(folder.glob("errorlog_*.log"), key=name_key)
    unfinished = 0
    for path in logs:
        finished, aborted, errors, logged, threads, version = \
            read_log(path, opt.all)
        if finished and not opt.all:
            continue
        unfinished += not finished
        cap = (f", analysis uses the first {MAX_ERRORS}"
               if logged > MAX_ERRORS else "")
        if finished:
            why = "finished"
        elif aborted:
            why = "no RESULT line - the run was stopped manually (see its" \
                  " ABORTED line)"
        else:
            why = "no RESULT line - the run did not finish"
        print(f"\n{path.name}: {why}, {logged} error(s) logged{cap}.")
        placed, note = place_errors(errors, threads or opt.threads, version)
        lines = dq_analysis(placed)
        if lines:
            print("\n".join([""] + note + lines))
        elif logged:
            print("\n".join(note + ["  None of them is usable for a DQ"
                                     " analysis (reconstructed ProdCons/"
                                     "CCDCross values or unknown address)."]))

    print(f"\n{unfinished} of {len(logs)} log(s) in {folder} without RESULT line.")
    return 0


if __name__ == "__main__":
    rc = main()
    if os.name == "nt":   # a double-clicked console window closes immediately
        input("\nPress Enter to exit...")
    sys.exit(rc)
