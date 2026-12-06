#!/usr/bin/env python3
"""Checks RUReader's conversion of WebDAQ coincidence files (.wdqc).

Writes coincidence runs with WebDAQ's own writer (several parts with changing
headers, PHA and PSD boards, several gates, time offsets, uncalibrated
channels, a file cut inside a record), converts them with RUReader and
compares every branch of the Data tree with WebDAQ's reader
(read_coincidence_file). Also checks that --help names .wdqc, that a file is
recognised by its WDQC1 line whatever its name, and, given --orig and
--caendat-dir, that a directory holding both .caendat and .wdqc files still
converts the .caendat exactly as RUReader did before (--orig).

Needs numpy and uproot, and WebDAQ's server directory (by default the one this
repository sits in as server/native/rureader):

    python tests/check_wdqc.py --rureader build/RUReader [--orig old/RUReader \\
        --caendat-dir /path/to/data/run1] [--work /tmp/wdqc-check]
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np
import uproot

HERE = os.path.dirname(os.path.abspath(__file__))
UNITS = {"ps": 1, "ns": 10**3, "us": 10**6, "ms": 10**9, "s": 10**12, "raw": 1}

failures = []


def check(ok, what):
    print(("  ok    " if ok else "  FAIL  ") + what)
    if not ok:
        failures.append(what)


def run(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return p.returncode, p.stdout


# ─────────────────────────────────────────────────────────── sample runs

BOARDS = [  # index order as WebDAQ lists them; ids deliberately not 0..n
    {"id": "3", "name": "V1724", "dpp": "DPP-PHA", "vendor": "CAEN"},
    {"id": "7", "name": "V1730", "dpp": "DPP-PSD", "vendor": "CAEN"},
    {"id": "12", "name": "V1725", "dpp": "DPP-PHA", "vendor": "CAEN"},
]


def header(boards, gates, offsets, calib):
    return {"software": "check_wdqc", "simulated": True, "raw_data": False,
            "boards": [dict(b, index=i) for i, b in enumerate(boards)],
            "gates": [dict(g, bit=i) for i, g in enumerate(gates)],
            "offsets_ns": offsets, "calibrations": calib}


def records(CF, rng, first_event, n_events, n_boards, n_gates):
    out = []
    t = int(rng.integers(10**9, 10**10))
    for ev in range(first_event, first_event + n_events):
        t += int(rng.integers(1, 10**7))
        for _ in range(int(rng.integers(1, 5))):
            r = np.zeros(1, CF.RECORD_DTYPE)
            r["event"] = ev
            r["time_ps"] = t + int(rng.integers(-500000, 500000))
            r["energy_kev"] = np.nan if rng.random() < 0.3 else rng.random() * 3000
            r["energy"] = rng.integers(0, 65536)
            r["energy_short"] = rng.integers(0, 65536)
            r["gates"] = rng.integers(1, 1 << n_gates)
            r["board"] = rng.integers(0, n_boards)
            r["channel"] = rng.integers(0, 16)
            r["flags"] = rng.integers(0, 8)
            out.append(r)
    return np.concatenate(out)


def make_runs(CF, work):
    rng = np.random.default_rng(20261206)
    gates = [{"id": "a", "name": "LaBr with HPGe"}, {"id": "b", "name": "sum"},
             {"id": "c", "name": "veto"}]
    runs = {}

    # Run 5: three parts, the third from new settings (a fourth gate, other
    # offsets and calibrations), PHA and PSD boards, with a run context.
    d = os.path.join(work, "run5")
    os.makedirs(d)
    w = CF.CoincidenceFileWriter(d, 5, header(BOARDS, gates, {"3:0": 12.5, "7:1": -3.25},
                                              {"3:0": [0.5, 0.25]}), max_file_bytes=40000)
    ev = 0
    for _ in range(6):
        recs = records(CF, rng, ev, 150, 3, 3)
        w.write(recs)
        ev = int(recs["event"][-1]) + 1
    w.new_settings(header(BOARDS, gates + [{"id": "d", "name": "new gate"}],
                          {"12:4": 100.0}, {"12:4": [0.0, 1.5]}))
    w.write(records(CF, rng, ev, 200, 3, 4))
    w.close()
    with open(os.path.join(d, "metadata.json"), "w") as f:
        json.dump({"Run Number": 5, "Start Time": "2026-12-06 10:00:00",
                   "Stop Time": "2026-12-06 10:10:00", "Accumulated Charge": 1.5,
                   "Target Name": "Ta2O5"}, f)
    with open(os.path.join(d, "current.txt"), "w") as f:
        f.write("### Start time: 2026-12-06 10:00:00 ###\n0 10\n60 11\n600 12\n")
    with open(os.path.join(d, "V1724_3.cal"), "w") as f:
        f.write("0 0.5 0.25\n")
    runs["multi-part, PHA+PSD"] = (d, CF.run_parts(d, 5))

    # Run 6: PHA only, one part, cut inside a record.
    d = os.path.join(work, "run6")
    os.makedirs(d)
    w = CF.CoincidenceFileWriter(d, 6, header(BOARDS[:1], gates[:2], {}, {}))
    w.write(records(CF, rng, 0, 300, 1, 2))
    w.close()
    p = CF.run_parts(d, 6)[0]
    with open(p, "ab") as f:
        f.write(b"\x07" * 13)
    runs["PHA only, truncated"] = (d, [p])

    # Run 7: PSD only, two parts, the second cut inside a record.
    d = os.path.join(work, "run7")
    os.makedirs(d)
    w = CF.CoincidenceFileWriter(d, 7, header(BOARDS[1:2], gates, {"7:0": 1.0}, {}),
                                 max_file_bytes=20000)
    w.write(records(CF, rng, 0, 200, 1, 3))
    w.write(records(CF, rng, 200, 200, 1, 3))
    w.close()
    parts = CF.run_parts(d, 7)
    with open(parts[-1], "r+b") as f:
        f.truncate(os.path.getsize(parts[-1]) - 5)
    runs["PSD only, 2 parts, truncated"] = (d, parts)
    return runs


# ─────────────────────────────────────────────────────────── comparison

def expected(CF, parts, unit):
    cols = {k: [] for k in ("Event", "Board", "Channel", "Timestamp", "EnergyKeV", "Gates",
                            "Flags", "PU", "SATU", "LOST", "Energy", "EnergyShort",
                            "EnergyLong")}
    psd_any = pha_any = False
    for path in parts:
        hdr, r = CF.read_coincidence_file(path)
        ids = np.zeros(256, np.int64)
        psd = np.zeros(256, bool)
        for b in hdr["boards"]:
            ids[int(b["index"])] = int(b["id"])
            psd[int(b["index"])] = str(b["dpp"]).upper().endswith("PSD")
            psd_any |= bool(psd[int(b["index"])])
            pha_any |= not psd[int(b["index"])]
        is_psd = psd[r["board"]]
        cols["Event"].append(r["event"])
        cols["Board"].append(ids[r["board"]])
        cols["Channel"].append(r["channel"])
        cols["Timestamp"].append(r["time_ps"].astype(np.int64) // UNITS[unit])
        cols["EnergyKeV"].append(r["energy_kev"])
        cols["Gates"].append(r["gates"])
        cols["Flags"].append(r["flags"])
        cols["PU"].append((r["flags"] & 1) != 0)
        cols["SATU"].append((r["flags"] & 2) != 0)
        cols["LOST"].append((r["flags"] & 4) != 0)
        cols["Energy"].append(np.where(is_psd, 0, r["energy"]))
        cols["EnergyLong"].append(np.where(is_psd, r["energy"], 0))
        cols["EnergyShort"].append(np.where(is_psd, r["energy_short"], 0))
    cols = {k: np.concatenate(v) for k, v in cols.items()}
    if not pha_any:
        del cols["Energy"]
    if not psd_any:
        del cols["EnergyShort"], cols["EnergyLong"]
    return cols, pha_any, psd_any


def title(obj):
    return str(obj.member("fTitle"))


def compare(CF, rureader, label, inp, parts, unit, work):
    out = os.path.join(work, f"{label.replace(' ', '_').replace(',', '')}_{unit}.root")
    code, log = run([rureader, "-i", inp, "-o", out, "-t", unit])
    check(code == 0, f"{label} [{unit}]: RUReader exits 0")
    if code != 0:
        print(log)
        return
    exp, pha, psd = expected(CF, parts, unit)
    with uproot.open(out) as f:
        t = f["Data"]
        names = set(t.keys())
        common = {"PU", "SATU", "LOST", "Board", "Channel", "Timestamp", "Flags", "Extras2",
                  "Event", "EnergyKeV", "Gates"}
        want = common | ({"Energy"} if pha else set()) | \
            ({"EnergyShort", "EnergyLong", "TRIG_LOST"} if psd else set())
        check(names == want, f"{label} [{unit}]: branches {sorted(names)}")
        check(t.num_entries == len(exp["Event"]),
              f"{label} [{unit}]: {t.num_entries} entries == {len(exp['Event'])} records kept")
        got = t.arrays(library="np")
        for k, v in exp.items():
            g = got[k]
            if k == "EnergyKeV":
                same = np.array_equal(g.view(np.uint32), v.astype(np.float32).view(np.uint32))
            else:
                same = np.array_equal(g.astype(np.int64), np.asarray(v).astype(np.int64))
            check(same, f"{label} [{unit}]: {k}")
        check(not got["Extras2"].any(), f"{label} [{unit}]: Extras2 = 0")
        if psd:
            check(not got["TRIG_LOST"].any(), f"{label} [{unit}]: TRIG_LOST = 0")
        check(title(f["TimestampUnit"]) == ("ps" if unit == "raw" else unit),
              f"{label} [{unit}]: TimestampUnit")
        boards = title(f["Boards"])
        check(all(f"{b['id']}:{b['name']}:" in boards for p in parts
                  for b in CF.read_coincidence_file(p)[0]["boards"]), f"{label}: Boards '{boards}'")
        for p in parts:
            hdr_line = open(p, "rb").read().split(b"\n", 2)[1].decode()
            part = json.loads(hdr_line)["part"]
            sfx = f"_{part:04d}" if part else ""
            check(title(f["CoincidenceHeader" + sfx]) == hdr_line,
                  f"{label}: CoincidenceHeader{sfx} verbatim")
            check(json.loads(title(f["CoincidenceOffsets" + sfx])) == json.loads(hdr_line)["offsets_ns"],
                  f"{label}: CoincidenceOffsets{sfx}")
        keys = {k.split(";")[0] for k in f.keys()}
        if os.path.exists(os.path.join(os.path.dirname(parts[0]), "metadata.json")):
            check({"RunMetadata", "Run/Target_Name", "Current/Current",
                   "RunFiles/V1724_3.cal"} <= keys, f"{label}: run context stored")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--rureader", required=True)
    ap.add_argument("--orig", help="an RUReader without .wdqc support, for the .caendat comparison")
    ap.add_argument("--caendat-dir", help="a run directory with a .caendat and a .wdqc")
    ap.add_argument("--wdqc", nargs="*", default=[], help="existing .wdqc files to check as well")
    ap.add_argument("--webdaq-server", default=os.path.normpath(os.path.join(HERE, "..", "..", "..")))
    ap.add_argument("--work")
    a = ap.parse_args()

    sys.path.insert(0, a.webdaq_server)
    from app.services import coincidence_file as CF

    work = a.work or tempfile.mkdtemp(prefix="wdqc-check-")
    if os.path.exists(work) and os.listdir(work):
        sys.exit(f"{work} is not empty")
    os.makedirs(work, exist_ok=True)
    print(f"work directory: {work}")

    code, text = run([a.rureader, "--help"])
    check(".wdqc" in text, "--help mentions .wdqc")

    runs = make_runs(CF, work)
    for label, (d, parts) in runs.items():
        print(label)
        for unit in ("ps", "ns", "raw"):
            compare(CF, a.rureader, label, d, parts, unit, work)
        if len(parts) == 1:
            compare(CF, a.rureader, label + " file", parts[0], parts, "us", work)

    for p in a.wdqc:
        print(p)
        compare(CF, a.rureader, os.path.basename(p), p, [p], "ps", work)

    print("recognised by WDQC1, not by name")
    d, parts = runs["PSD only, 2 parts, truncated"]
    alias = os.path.join(work, "renamed")
    os.makedirs(alias)
    for k, p in enumerate(reversed(parts)):        # names in the wrong order on purpose
        shutil.copy(p, os.path.join(alias, f"{'ab'[k]}.bin"))
    compare(CF, a.rureader, "renamed dir", alias, parts, "ps", work)
    compare(CF, a.rureader, "renamed file", os.path.join(alias, "b.bin"), parts[:1], "ps", work)

    if a.orig and a.caendat_dir:
        print(".caendat next to .wdqc")
        new = os.path.join(work, "caendat_new.root")
        old = os.path.join(work, "caendat_old.root")
        c1, log1 = run([a.rureader, "-i", a.caendat_dir, "-o", new])
        c2, log2 = run([a.orig, "-i", a.caendat_dir, "-o", old])
        check(c1 == 0 and c2 == 0, "both convert the directory")
        check("WebDAQ coincidence" not in log1 and ".caendat file(s) to process" in log1, "the .caendat is converted, not the .wdqc")
        with uproot.open(new) as fn, uproot.open(old) as fo:
            kn = sorted(k.split(";")[0] for k in fn.keys())
            ko = sorted(k.split(";")[0] for k in fo.keys())
            check(kn == ko, f"same objects ({len(kn)})")
            tn, to = fn["Data"], fo["Data"]
            check(sorted(tn.keys()) == sorted(to.keys()), f"same branches {sorted(to.keys())}")
            check(tn.num_entries == to.num_entries and tn.num_entries > 0,
                  f"same entries ({to.num_entries})")
            an, ao = tn.arrays(library="np"), to.arrays(library="np")
            check(all(np.array_equal(np.asarray(an[k], dtype=object) if an[k].dtype == object else an[k],
                                     np.asarray(ao[k], dtype=object) if ao[k].dtype == object else ao[k])
                      for k in ao), "every branch equal")
            for k in ("TimestampUnit", "Boards", "RunMetadata"):
                if k in fo:
                    check(title(fn[k]) == title(fo[k]), f"{k} equal")

    print()
    if failures:
        print(f"{len(failures)} check(s) FAILED")
        return 1
    print("all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
