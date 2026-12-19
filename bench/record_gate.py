#!/usr/bin/env python3
"""Check the two pinned RECORD comparisons before promoting a split change.

The size and resource targets are measured against the original default
profile; the no-regression gate uses the merged split profile. This is
a corpus-specific gate, not a replacement for the general corpus CI.
"""
import argparse
import csv
import json
import math
import re
import statistics
from collections import defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
HASH = re.compile(r"[0-9a-f]{64}")
TIMES = ("encode_cpu_s", "decode_cpu_s")
RSS = ("encode_rss_kib", "decode_rss_kib")
VARIANTS = ("base", "candidate")


def load(path, manifest, baseline_options):
    expected = {(r["suite"], r["input"]): r for r in manifest}
    if not expected or len(expected) != len(manifest):
        raise ValueError("manifest must have unique nonempty suite/input keys")
    by_input = defaultdict(list)
    binary = defaultdict(set)
    repeats = defaultdict(set)
    archives = defaultdict(set)
    with path.open(newline="") as source:
        for row in csv.DictReader(source):
            key = row["suite"], row["input"]
            item = expected.get(key)
            var = row["variant"]
            if item is None or var not in VARIANTS:
                raise ValueError(f"unexpected input or variant: {key} {var}")
            if (row["sha256"] != item["hash"] or int(row["input_bytes"]) != item["bytes"]
                    or row["exact"] != "True"):
                raise ValueError(f"input hash, length or exact restore mismatch: {key}")
            options = baseline_options if var == "base" else "-3 --transform split"
            if row["encode_options"] != options:
                raise ValueError(f"wrong encoder profile: {key} {var}")
            if not all(HASH.fullmatch(row[k]) for k in ("archive_sha256", "binary_sha256")):
                raise ValueError("missing valid SHA-256")
            n = int(row["archive_bytes"])
            rep = int(row["repetition"])
            times = tuple(float(row[k]) for k in TIMES)
            memory = tuple(int(row[k]) for k in RSS)
            if n <= 0 or rep <= 0 or any(not math.isfinite(t) or t <= 0 for t in times) or min(memory) <= 0:
                raise ValueError(f"invalid measurement: {key} {var}")
            key = (*key, var)
            if rep in repeats[key]:
                raise ValueError(f"duplicate repetition: {key}")
            repeats[key].add(rep)
            archives[key].add((n, row["archive_sha256"]))
            binary[var].add(row["binary_sha256"])
            by_input[key].append((n, *times, *memory))
    if set(by_input) != {(*key, var) for key in expected for var in VARIANTS}:
        raise ValueError("incomplete corpus")
    if any(len(binary[var]) != 1 for var in VARIANTS):
        raise ValueError("mixed binaries")
    wanted = next(iter(repeats.values()))
    if len(wanted) < 3 or wanted != set(range(1, len(wanted) + 1)):
        raise ValueError("at least 3 consecutive repetitions required")
    if any(r != wanted for r in repeats.values()) or any(len(a) != 1 for a in archives.values()):
        raise ValueError("incomplete repetitions or nondeterministic archives")
    metrics = {}
    for suite in sorted({key[0] for key in expected}):
        for var in VARIANTS:
            groups = [values for key, values in by_input.items() if key[0] == suite and key[2] == var]
            metrics[suite, var] = (
                sum(g[0][0] for g in groups),
                *(sum(statistics.median(r[i] for r in g) for g in groups) for i in (1, 2)),
                *(max(r[i] for g in groups for r in g) for i in (3, 4)),
            )
    return metrics, next(iter(binary["candidate"])), {key: next(iter(v)) for key, v in archives.items() if key[2] == "candidate"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--against-main", type=Path, required=True)
    parser.add_argument("--against-original", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, default=HERE / "record_corpus.json")
    args = parser.parse_args()
    manifest = json.loads(args.manifest.read_text())
    main_m, main_hash, main_archives = load(args.against_main, manifest, "-3 --transform split")
    orig_m, orig_hash, orig_archives = load(args.against_original, manifest, "default")
    if main_hash != orig_hash or main_archives != orig_archives:
        raise ValueError("comparisons must use the same candidate binary and archive bytes")
    passed = True
    for suite in sorted({row["suite"] for row in manifest}):
        for label, metrics, limits in (
                ("main", main_m, (1, 1, 1, 1, 1)),
                ("original", orig_m, (0.95, 1/3, 1/5, 0.4, 0.4))):
            base, cand = (metrics[suite, var] for var in VARIANTS)
            ratios = tuple(c / b for c, b in zip(cand, base))
            checks = tuple(r <= limit for r, limit in zip(ratios, limits))
            passed &= all(checks)
            print(f"{suite} vs {label}: " + ", ".join(
                f"{name}={ratio:.4f} ({'PASS' if ok else 'FAIL'})"
                for name, ratio, ok in zip(("size", "encode CPU", "decode CPU", "encode RSS", "decode RSS"), ratios, checks)))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
