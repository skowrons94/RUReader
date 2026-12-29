#!/usr/bin/env python3
"""Checks the time stamps RUReader rebuilds across roll-overs (DPP-PHA).

Writes small .caendat files with known times, converts them and compares the
Timestamp branch:

* x725/x730 with the extended time stamp and the roll-over markers on (0x1n80
  bit 26, as on SHADES): the extended time stamp already counts the roll-overs,
  the markers must not count them again;
* the same without markers, and past the end of the 47 bit counter;
* x725 and x724 without extended time stamp: only the markers tell how many
  roll-overs passed while no event came; also with the marker and an event
  swapped at the roll-over, a marker lost on a busy channel, and the marker of
  the reset at the start of the run (x724).

Needs numpy and uproot:

    python tests/check_rollover.py --rureader build/RUReader
"""

import argparse
import os
import subprocess
import sys
import tempfile

import numpy as np
import uproot

MARKER = 0xA          # EXTRAS: FAKE_EVENT | ROLL_OVER
RESET = 0xC           # EXTRAS: FAKE_EVENT | TT_RESET (x724, reset from S-IN)
failures = []


def check(ok, what):
    print(("  ok    " if ok else "  FAIL  ") + what)
    if not ok:
        failures.append(what)


def header(ns, channels):
    # size, id, boards, -, -, start time, then one word per board (PHA, id 0)
    return [7, 0xFA020000, 1, 0, 0, 1700000000, (channels << 16) | (ns << 6) | ns]


def x725_file(ticks, mode, markers, start=0):
    """Channel 2 (couple 1) of an x725. mode: extras mode 0 or 2, None = no
    extra word. Returns the words and the expected (ticks, fine, is marker)."""
    fmt = (1 << 30) | (1 << 29) | ((1 << 28) | (mode << 24) if mode is not None else 0)
    events, last = [], start >> 31
    for t in ticks:
        while last < t >> 31:
            last += 1
            if markers:
                events.append((last << 31, 0, True))
        events.append((t, (t * 7) % 1024 if mode == 2 else 0, False))
    words = header(4, 16)
    for n in range(0, len(events), 5):
        part, body = events[n:n + 5], []
        for t, fine, fake in part:
            body.append(t & 0x7FFFFFFF)
            if mode is not None:
                body.append((((t >> 31) & 0xFFFF) << 16) | (fine if mode == 2 else 0x123))
            body.append((MARKER << 16) | 0x8000 if fake else 1000)
        words += [0xA0000000 | (6 + len(body)), 0x2, n, 0, 0x80000000 | (2 + len(body)), fmt] + body
    return words, events


def x724_file(ticks, markers, change=None):
    """Channel 1 of an x724: a 30 bit counter and no extended time stamp.
    change(events) alters the order of the events in the file."""
    fmt = (1 << 29) | (1 << 28)
    events, last = [], 0
    for t in ticks:
        while last < t >> 30:
            last += 1
            if markers:
                events.append((last << 30, 0, True))
        events.append((t, 0, False))
    if change:
        events = change(events)
    words = header(10, 8)
    for n in range(0, len(events), 5):
        body = []
        for t, _, fake in events[n:n + 5]:
            body += [t & 0x3FFFFFFF, ((RESET if fake == "reset" else MARKER) << 16) | 0x8000 if fake else 1000]
        words += [0xA0000000 | (6 + len(body)), 0x2, n, 0, 0x80000000 | (2 + len(body)), fmt] + body
    return words, events


def convert(rureader, work, name, words, unit):
    source, out = os.path.join(work, name + ".caendat"), os.path.join(work, f"{name}-{unit}.root")
    np.array(words, dtype="<u4").tofile(source)
    done = subprocess.run([rureader, "-i", source, "-o", out, "-t", unit, "--no-run-context"],
                          stdin=subprocess.DEVNULL, capture_output=True, text=True)
    if done.returncode:
        sys.exit(f"RUReader failed on {name}:\n{done.stdout}{done.stderr}")
    return uproot.open(out)["Data"].arrays(["Timestamp", "Energy"], library="np"), done.stdout


def compare(rureader, work, name, made, ps_per_tick):
    words, events = made
    ticks = np.array([e[0] for e in events], dtype=np.uint64)
    fine = np.array([e[1] for e in events], dtype=np.uint64)
    raw, _ = convert(rureader, work, name, words, "raw")
    ps, text = convert(rureader, work, name, words, "ps")
    same = len(raw["Timestamp"]) == len(ticks) and np.array_equal(raw["Timestamp"], ticks)
    want = ticks * np.uint64(ps_per_tick) + ((fine * np.uint64(ps_per_tick)) >> np.uint64(10))
    check(same and np.array_equal(ps["Timestamp"], want), f"{name}: {len(ticks)} events, "
          f"{sum(bool(e[2]) for e in events)} markers, up to {float(ticks[-1]) * ps_per_tick * 1e-12:.1f} s")
    return text


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--rureader", required=True)
    args = parser.parse_args()
    rureader = os.path.abspath(args.rureader)
    rng = np.random.default_rng(1)
    turn = 1 << 31
    busy = sorted(int(t) for t in rng.integers(0, 40 * turn, 3000))
    sparse = [100, 5 * turn + 7, 5 * turn + 900, 23 * turn + 1, 24 * turn - turn // 50, 24 * turn + 3]
    end = 1 << 47
    late = [end - 3 * turn + 5, end - turn + 9, end - 1, end + 4, end + turn + 8, end + 9 * turn]
    with tempfile.TemporaryDirectory() as work:
        for mode in (0, 2):
            for markers in (True, False):
                label = f"x725-ext{mode}-{'markers' if markers else 'plain'}"
                text = compare(rureader, work, label, x725_file(busy, mode, markers), 4000)
                check("roll-over #" not in text, f"{label}: no roll-over added")
                compare(rureader, work, label + "-sparse", x725_file(sparse, mode, markers), 4000)
                compare(rureader, work, label + "-past-47-bits", x725_file(late, mode, markers, late[0]), 4000)
        compare(rureader, work, "x725-noext-markers", x725_file(busy, None, True), 4000)
        compare(rureader, work, "x725-noext-markers-sparse", x725_file(sparse, None, True), 4000)
        compare(rureader, work, "x725-noext-plain", x725_file(busy, None, False), 4000)
        half = [t // 2 for t in busy]
        compare(rureader, work, "x724-markers", x724_file(half, True), 10000)
        compare(rureader, work, "x724-markers-sparse", x724_file([t // 2 for t in sparse], True), 10000)
        compare(rureader, work, "x724-plain", x724_file(half, False), 10000)
        slow = [t // 2 for t in sparse]
        compare(rureader, work, "x724-start-reset",
                x724_file(slow, True, lambda e: [(0, 0, "reset")] + e), 10000)
        # Around every roll-over: an event 1 us before it and one 1 us after it.
        near = sorted(half + [k * (turn // 2) + d for k in range(1, 40) for d in (-100, 100)])

        def swap(step):
            def change(events):
                out = list(events)
                for i, event in enumerate(events):
                    if event[2]:
                        out[i], out[i + step] = out[i + step], out[i]
                return out
            return change
        compare(rureader, work, "x724-event-before-marker", x724_file(near, True, swap(1)), 10000)
        compare(rureader, work, "x724-straggler-after-marker", x724_file(near, True, swap(-1)), 10000)

        def lose(events):
            marks = [i for i, e in enumerate(events) if e[2]]
            return [e for i, e in enumerate(events) if i not in (marks[0], marks[7], marks[20])]
        compare(rureader, work, "x724-lost-markers", x724_file(near, True, lose), 10000)
    print(f"{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
