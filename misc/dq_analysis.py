#!/usr/bin/env python3
"""DQ analysis for RAMpage error logs that end without a RESULT line.

A run cut off by a freeze, reboot, BSOD or a closed console window never
reaches the DQ analysis RAMpage prints at the very end. This script rebuilds
it from the ERROR lines of every such log in one folder -- the same
evaluation and the same output as print_dq_analysis() in rampage.c.

Usage:  python dq_analysis.py [folder]
        default folder: the one this script lives in
The logs are only read, never written.
"""

import os
import re
import sys
from pathlib import Path

MAX_ERRORS = 1024   # same cap as g_errlog in rampage.c
RECOVERED_MARK = "DQ analysis recovered from this log"   # appended since v0.9.4
ERROR_RE = re.compile(r"^ERROR\s+T\d+\s+(\S+)\s+offset=0x[0-9a-fA-F]+"
                      r"\s+exp(~?)=0x([0-9a-fA-F]+)\s+got=0x([0-9a-fA-F]+)")
NAME_RE = re.compile(r"^errorlog_(\d\d)(\d\d)(\d\d)_(\d\d)(\d\d)\.log$")


def read_log(path):
    """Return (finished, errors, logged); errors as (exp, got, reconstructed)."""
    errors, logged = [], 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("RESULT:") or RECOVERED_MARK in line:
                return True, [], 0
            m = ERROR_RE.match(line)
            if not m:
                continue   # FAIL lines repeat an ERROR line and are skipped
            logged += 1
            if len(errors) < MAX_ERRORS:
                # The `~` exists since v0.8.15; ProdCons is the one test with a
                # reconstructed expected value, so older logs go by name.
                recon = m.group(2) == "~" or m.group(1) == "ProdCons"
                errors.append((int(m.group(3), 16), int(m.group(4), 16), recon))
    return False, errors, logged


def dq_analysis(errors):
    """Lines of the DQ analysis, empty if no error is usable."""
    lane = [0] * 4          # errors touching that byte lane
    bithist = [0] * 32      # flips per DQ pin (bit b and b+32 share a pin)
    used = skipped = single = multi = one_lane = to_zero = to_one = dbi = 0

    for exp, got, recon in errors:
        x = exp ^ got
        if recon or x == 0:
            skipped += 1
            continue
        used += 1
        lanes, inverted = set(), False
        for b in range(8):
            byte = (x >> (8 * b)) & 0xFF
            if byte:
                lanes.add(b % 4)
                inverted |= byte == 0xFF
        for ln in lanes:
            lane[ln] += 1
        dbi += inverted
        one_lane += len(lanes) == 1
        bits = [b for b in range(64) if (x >> b) & 1]
        for b in bits:
            bithist[b % 32] += 1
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

    top = sorted((b for b in range(32) if bithist[b]),
                 key=lambda b: (-bithist[b], b))[:3]
    total = sum(bithist)
    out = [
        f"  DQ analysis ({used} error(s) usable, {skipped} skipped):",
        f"    Byte lanes  :  L0 {lane[0]:<6} L1 {lane[1]:<6} "
        f"L2 {lane[2]:<6} L3 {lane[3]:<6}",
        "    Top DQ pins :  " + "   ".join(f"bit {b}: {bithist[b]}" for b in top),
        f"    Flip width  :  {single} x single-bit, {multi} x multi-bit"
        f"   (1->0: {to_zero}, 0->1: {to_one})",
        f"    Confinement :  {one_lane}/{used} error(s) inside a single byte lane",
    ]
    if dbi:
        out.append(f"    DBI inverts :  {dbi}/{used} error(s) invert a complete"
                   " byte (write-DBI decode)")

    lanes_used = [ln for ln in range(4) if lane[ln]]
    if used < 8:
        out.append("    => too few errors for a pattern verdict")
    elif len(lanes_used) == 1 and bithist[top[0]] * 10 >= total * 8:
        ln, b = lanes_used[0], top[0]
        out += [f"    => all errors on byte lane {ln}, "
                f"{100.0 * bithist[b] / total:.0f}% of them on bit {b}: one DQ pin",
                f"       (bit {b} and bit {b + 32} are the same pin) - points"
                " at a defective",
                "       device or pin, not at a timing marginal"]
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
        finished, errors, logged = read_log(path)
        if finished:
            continue
        unfinished += 1
        cap = (f", analysis uses the first {MAX_ERRORS}"
               if logged > MAX_ERRORS else "")
        print(f"\n{path.name}: no RESULT line - the run did not finish, "
              f"{logged} error(s) logged{cap}.")
        lines = dq_analysis(errors)
        if lines:
            print("\n" + "\n".join(lines))
        elif logged:
            print("  None of them is usable for a DQ analysis "
                  "(reconstructed ProdCons values).")

    print(f"\n{unfinished} of {len(logs)} log(s) in {folder} without RESULT line.")
    return 0


if __name__ == "__main__":
    rc = main()
    if os.name == "nt":   # a double-clicked console window closes immediately
        input("\nPress Enter to exit...")
    sys.exit(rc)
