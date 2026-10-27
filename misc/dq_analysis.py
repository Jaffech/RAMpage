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

Usage:  python dq_analysis.py [folder]
        default folder: the one this script lives in
The logs are only read, never written.
"""

import math
import os
import re
import sys
from pathlib import Path

MAX_ERRORS = 1024       # same cap as g_errlog in rampage.c
DQ_LIST_MAX = 8         # up to this many usable errors: one line per error
DQ_SIGNIFICANCE = 0.001
RECOVERED_MARK = "DQ analysis recovered from this log"   # appended since v0.9.4
ERROR_RE = re.compile(r"^ERROR\s+T\s*-?\d+\s+(\S+)\s+offset=0x([0-9a-fA-F]+)"
                      r"\s+exp(~?)=0x([0-9a-fA-F]+)\s+got=0x([0-9a-fA-F]+)")
NAME_RE = re.compile(r"^errorlog_(\d\d)(\d\d)(\d\d)_(\d\d)(\d\d)\.log$")
# The `~` exists since v0.8.15 (for CCDCross since v0.9.9). These two are the
# tests with a reconstructed expected value, so older logs go by name.
RECONSTRUCTED = ("ProdCons", "CCDCross")


def read_log(path):
    """Return (finished, aborted, errors, logged).

    errors as (name, offset, exp, got, reconstructed).
    """
    errors, logged, aborted = [], 0, False
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("RESULT:") or RECOVERED_MARK in line:
                return True, False, [], 0
            if line.startswith("ABORTED:"):
                aborted = True   # v0.10.1: stopped manually, not a crash
            # FAIL lines repeat the first ERROR line of a test -- skip them.
            if not line.startswith("ERROR "):
                continue
            logged += 1
            if len(errors) == MAX_ERRORS:
                continue
            m = ERROR_RE.match(line)
            if not m:
                continue
            name = m.group(1)
            recon = m.group(3) == "~" or name in RECONSTRUCTED
            errors.append((name, int(m.group(2), 16), int(m.group(4), 16),
                           int(m.group(5), 16), recon))
    return False, aborted, errors, logged


# Names of logs written before the v0.10.7 renames, so that old and new logs
# in one folder count the same test once.
LEGACY_NAMES = {
    "CacheEvict": "LLCEvict", "MaskWr": "PartialWrite",
    "RdRdStr": "RdRdStress", "DepChain": "DependentChain",
    "PtrChase": "PointerChase", "TLBStress": "TLBWalk",
    "BitReversal": "AddrBitReverse", "WrWrStr": "WrWrStress",
    "RowCycle": "SameBankCycle", "FAWStorm": "FourActWindow",
    "ShareStorm": "FalseShare", "RefreshStr": "REFIBoundary",
    "BankConfl": "FullRowConflict", "Random": "RandomData",
    "LoadStep": "PMICLoadStep", "RowCross": "RowHopping",
    "WriteStorm": "WriteFlood", "FabricFld": "FabricFlood",
    "ActStorm": "ActBurst", "HammerStorm": "QueueOverflow",
    "LLCThrash": "BidirectFabric", "BusTurn": "BusTurnaround",
    "FabChain": "SharedChain",
}


def test_family(name):
    """Tests that log under a phase or variant name count as ONE test."""
    for prefix, family in (("SSO", "SSOToggle"),
                           ("SubChPair", "SubChannelPair"),
                           ("TwoLane", "SubChannelPair"),
                           ("NTBurstFlush", "NTBurstFlush"),
                           ("SeqStorm", "NTBurstFlush")):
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


def dq_analysis(errors):
    """Lines of the DQ analysis, empty if no error is usable."""
    lane = [0] * 4          # errors touching that byte lane
    bithist = [0] * 64      # flips per bit, beat kept (b = even, b+32 = odd)
    toggled = [0] * 32      # odd-beat flips after the pin toggled ...
    held = [0] * 32         # ... / held its level
    base_tog = [0] * 32     # usable errors whose expected word toggles the pin
    word = [0] * 8          # errors per word of the line
    used = skipped = single = multi = one_lane = to_zero = to_one = slip = 0
    usable = []

    for err in errors:
        name, off, exp, got, recon = err
        x = exp ^ got
        if recon or x == 0:
            skipped += 1
            continue
        used += 1
        usable.append(err)
        word[(off >> 3) & 7] += 1

        # Beat slip: the byte holds what its lane carries in the other beat
        # of the word (bytes b and b^4 are one lane); at least two bits.
        lanes, slipped = set(), False
        for b in range(8):
            byte = (x >> (8 * b)) & 0xFF
            if byte:
                lanes.add(b % 4)
                other = ((exp >> (8 * (b ^ 4))) ^ (exp >> (8 * b))) & 0xFF
                slipped |= byte == other and bin(byte).count("1") >= 2
        for ln in lanes:
            lane[ln] += 1
        slip += slipped
        one_lane += len(lanes) == 1

        for p in range(32):
            if ((exp >> p) ^ (exp >> (p + 32))) & 1:
                base_tog[p] += 1

        bits = [b for b in range(64) if (x >> b) & 1]
        for b in bits:
            bithist[b] += 1
            # Odd beat: the beat before is the same pin in the low half of
            # the same word, so its level is in the expected value.
            if b >= 32:
                if ((exp >> b) ^ (exp >> (b - 32))) & 1:
                    toggled[b - 32] += 1
                else:
                    held[b - 32] += 1
        if len(bits) == 1:
            single += 1
            if (exp >> bits[0]) & 1:
                to_zero += 1
            else:
                to_one += 1
        else:
            multi += 1

    if used == 0:
        return []

    pinhist = [bithist[p] + bithist[p + 32] for p in range(32)]
    total = sum(pinhist)
    tog_all = sum(base_tog)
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
        cell = f"DQ{p} {pinhist[p]} ({bithist[p]}/{bithist[p + 32]})"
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
    # the data toggles a pin anyway. That base rate comes from the OTHER 31
    # pins: the failing pin's own words are selected by the effect.
    lines = 0
    for p in order[:3]:
        if not toggled[p] + held[p]:
            continue
        label = "             " if lines else "Prior beat  :"
        lines += 1
        rate = 100.0 * (tog_all - base_tog[p]) / (31.0 * used)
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
    mask = (1 << order[0]) | (1 << (order[0] + 32))
    fam_all = {test_family(e[0]) for e in usable}
    on_top = [e for e in usable if (e[2] ^ e[3]) & mask]
    fam_top = {test_family(e[0]) for e in on_top}
    if len(fam_all) > 1:
        out.append(f"    Tests       :  {len(fam_all)} different test(s), "
                   f"{len(fam_top)} of them hit DQ{order[0]}")

    # Few errors: no verdict, but each one on its own line.
    if used <= DQ_LIST_MAX:
        for n, (name, off, exp, got, _) in enumerate(usable):
            x = exp ^ got
            w = (off >> 3) & 7
            bits = [b for b in range(64) if (x >> b) & 1]
            cells = []
            for b in bits[:3]:
                if b < 32:
                    prior = ""
                elif ((exp >> b) ^ (exp >> (b - 32))) & 1:
                    prior = " after toggle"
                else:
                    prior = " after hold"
                cells.append(f"DQ{b % 32} beat {2 * w + (b >= 32)} "
                             f"{'1->0' if (exp >> b) & 1 else '0->1'}{prior}")
            row = ", ".join(cells)
            if len(bits) > 3:
                row += f", +{len(bits) - 3} more"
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
        ev, od = bithist[p], bithist[p + 32]
        odd = toggled[p] + held[p]
        bt = (tog_all - base_tog[p]) / (31.0 * used)
        if 2.0 * binom_tail(pinhist[p], max(ev, od), 0.5) < DQ_SIGNIFICANCE:
            out += [f"    => DQ{p}: {max(ev, od)} of {pinhist[p]} flips on "
                    f"{'even' if ev > od else 'odd'} beats - one half of every"
                    " beat pair,",
                    "       i.e. one DQS edge of that pin: consistent with duty"
                    " cycle / edge skew"]
        if binom_tail(odd, toggled[p], bt) < DQ_SIGNIFICANCE:
            out += [f"    => DQ{p} fails right after changing level "
                    f"({toggled[p]}/{odd}; the data toggles a pin "
                    f"{100.0 * bt:.0f}%):",
                    "       slow edge / inter-symbol interference on that pin"]
        elif binom_tail(odd, held[p], 1.0 - bt) < DQ_SIGNIFICANCE:
            out += [f"    => DQ{p} fails while holding its level "
                    f"({held[p]}/{odd}; the data holds a pin "
                    f"{100.0 * (1.0 - bt):.0f}%):",
                    "       crosstalk from switching neighbours or a Vref"
                    " offset"]

    # Burst start and end.
    if binom_tail(used, word[0], 1.0 / 8.0) < DQ_SIGNIFICANCE:
        out += [f"    => {word[0]}/{used} errors in the first word of the burst"
                " (beats 0-1, 12% expected):",
                "       burst start - preamble / DQS gating rather than the"
                " data eye"]
    if binom_tail(used, word[7], 1.0 / 8.0) < DQ_SIGNIFICANCE:
        out += [f"    => {word[7]}/{used} errors in the last word of the burst"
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
    folder = (Path(sys.argv[1]) if len(sys.argv) > 1
              else Path(__file__).resolve().parent)
    if not folder.is_dir():
        print(f"Not a folder: {folder}")
        return 1

    logs = sorted(folder.glob("errorlog_*.log"), key=name_key)
    unfinished = 0
    for path in logs:
        finished, aborted, errors, logged = read_log(path)
        if finished:
            continue
        unfinished += 1
        cap = (f", analysis uses the first {MAX_ERRORS}"
               if logged > MAX_ERRORS else "")
        why = ("the run was stopped manually (see its ABORTED line)"
               if aborted else "the run did not finish")
        print(f"\n{path.name}: no RESULT line - {why}, "
              f"{logged} error(s) logged{cap}.")
        lines = dq_analysis(errors)
        if lines:
            print("\n" + "\n".join(lines))
        elif logged:
            print("  None of them is usable for a DQ analysis "
                  "(reconstructed ProdCons/CCDCross values).")

    print(f"\n{unfinished} of {len(logs)} log(s) in {folder} without RESULT line.")
    return 0


if __name__ == "__main__":
    rc = main()
    if os.name == "nt":   # a double-clicked console window closes immediately
        input("\nPress Enter to exit...")
    sys.exit(rc)
