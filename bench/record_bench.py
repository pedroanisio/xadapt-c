#!/usr/bin/env python3
"""Paired Linux RECORD benchmark; exact corpus hashes and every restoration checked.

Run with the same compiler/flags for both binaries. The compact C launcher
measures the codec child via wait4, avoiding Python's inherited high-water RSS.
The result is a CSV containing each run, not merely summary statistics.
"""
import argparse
import csv
import hashlib
import json
import os
import re
import signal
from pathlib import Path
import statistics
import subprocess
import sys
import sysconfig
import tempfile
import time

HERE = Path(__file__).resolve().parent
SPLIT = ["-3", "--transform", "split"]
MEASURE_C = r"""
#define _DEFAULT_SOURCE
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>
int main(int argc, char **argv) {
    if (argc < 3) return 2;
    pid_t pid = fork();
    if (pid < 0) return 2;
    if (!pid) { execv(argv[2], argv + 2); perror("execv"); _exit(127); }
    struct rusage ru;
    int status;
    pid_t waited;
    do { waited = wait4(pid, &status, 0, &ru); } while (waited < 0 && errno == EINTR);
    if (waited < 0) return 2;
    FILE *out = fopen(argv[1], "w");
    if (!out) return 2;
    fprintf(out, "%.6f %.6f %ld\n", ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6,
            ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6, ru.ru_maxrss);
    if (fclose(out)) return 2;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
"""
COLUMNS = ["suite", "input", "input_bytes", "sha256", "variant", "repetition",
           "archive_bytes", "archive_sha256", "encode_cpu_s", "encode_wall_s",
           "encode_rss_kib", "decode_cpu_s", "decode_wall_s", "decode_rss_kib", "exact",
           "binary_sha256", "encode_options"]


def sha(data):
    return hashlib.sha256(data).hexdigest()


def timed(launcher, argv, output, timing):
    start = time.monotonic()
    with output.open("wb") as stream:
        with subprocess.Popen([str(launcher), str(timing), *map(str, argv)], stdout=stream,
                              stderr=subprocess.PIPE, start_new_session=True,
                              env=dict(os.environ, LC_ALL="C", TZ="UTC")) as proc:
            try:
                _, errors = proc.communicate(timeout=600)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.communicate()
                raise
            if proc.returncode:
                raise subprocess.CalledProcessError(proc.returncode, proc.args, stderr=errors)
    wall = time.monotonic() - start
    user, system, rss = timing.read_text().split()
    return round(float(user) + float(system), 6), round(wall, 6), int(rss)


def verified_record(root, row):
    name = row["input"]
    if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]*", name):
        raise ValueError(f"invalid package name: {name}")
    flat = root / name
    candidates = [flat] if flat.is_file() else sorted(root.glob(name + "-*.dist-info/RECORD"))
    if len(candidates) != 1:
        raise ValueError(f"{name}: expected exactly one RECORD, found {len(candidates)}")
    data = candidates[0].read_bytes()
    if len(data) != row["bytes"] or sha(data) != row["hash"]:
        raise ValueError(f"{name}: corpus hash/size differs from the pinned manifest")
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--candidate", type=Path, required=True)
    parser.add_argument("--baseline-profile", choices=["default", "split"], default="split")
    parser.add_argument("--records-dir", type=Path, default=Path(sysconfig.get_path("purelib")))
    parser.add_argument("--manifest", type=Path, default=HERE / "record_corpus.json")
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--cc", default="cc")
    args = parser.parse_args()
    if not sys.platform.startswith("linux") or args.repeats < 1:
        parser.error("Linux and a positive repeat count are required")
    binaries = {"base": args.baseline.resolve(strict=True),
                "candidate": args.candidate.resolve(strict=True)}
    binary_hashes = {key: sha(binary.read_bytes()) for key, binary in binaries.items()}
    profiles = {"base": SPLIT if args.baseline_profile == "split" else [],
                "candidate": SPLIT}
    rows = []
    manifest = json.loads(args.manifest.read_text())
    if not manifest or len({row["input"] for row in manifest}) != len(manifest):
        raise ValueError("manifest must contain unique package names")
    with tempfile.TemporaryDirectory(prefix="record-bench-") as dirname:
        root = Path(dirname)
        # Copy the inputs rather than change installed package timestamps.
        inputs = root / "inputs"
        inputs.mkdir()
        for row in manifest:
            dest = inputs / row["input"]
            dest.write_bytes(verified_record(args.records_dir, row))
            dest.chmod(0o644)
            os.utime(dest, ns=(4102444800000000000, 1700000000000000000))
        source, launcher = root / "measure.c", root / "measure"
        source.write_text(MEASURE_C)
        subprocess.run([args.cc, "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
                        str(source), "-o", str(launcher)], check=True)
        archive, restored, timing = root / "archive", root / "restored", root / "timing"
        # Alternate order within each pair and across the corpus.
        with args.out.open("w", newline="") as f:
            writer = csv.writer(f)
            writer.writerow(COLUMNS)
            for j, item in enumerate(manifest):
                src = inputs / item["input"]
                data = src.read_bytes()
                for i in range(args.repeats):
                    order = ("base", "candidate") if (j + i) % 2 == 0 else ("candidate", "base")
                    for variant in order:
                        binary = binaries[variant]
                        enc = timed(launcher, [binary, "encode", src, "-o", "-", "--no-verify",
                                               *profiles[variant]], archive, timing)
                        dec = timed(launcher, [binary, "decode", archive, "-o", "-"], restored, timing)
                        if restored.read_bytes() != data:
                            raise ValueError(f"{item['input']}: non-exact restoration from {variant}")
                        row = (item["suite"], item["input"], len(data), item["hash"], variant, i + 1,
                               archive.stat().st_size, sha(archive.read_bytes()), *enc, *dec, True,
                               binary_hashes[variant], " ".join(profiles[variant]) or "default")
                        rows.append(row)
                        writer.writerow(row)
                    f.flush()
    if any(sha(binary.read_bytes()) != binary_hashes[key] for key, binary in binaries.items()):
        raise ValueError("a benchmark binary changed during execution")
    for suite in sorted({r[0] for r in rows}):
        for variant in binaries:
            files = [[r for r in rows if r[0] == suite and r[1] == name and r[4] == variant]
                     for name in sorted({r[1] for r in rows if r[0] == suite})]
            if any(len({(r[6], r[7]) for r in group}) != 1 for group in files):
                raise ValueError("archive bytes changed across repeats")
            print(suite, variant, "archive_B", sum(g[0][6] for g in files),
                  "encode_CPU_s", round(sum(statistics.median(r[8] for r in g) for g in files), 6),
                  "decode_CPU_s", round(sum(statistics.median(r[11] for r in g) for g in files), 6),
                  "peak_encode_RSS_KiB", max(r[10] for g in files for r in g),
                  "peak_decode_RSS_KiB", max(r[13] for g in files for r in g))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
