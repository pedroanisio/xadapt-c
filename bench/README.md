# Codec measurement tools

Part of [adapt](../README.md). The maintained tools here measure codec behavior
and test measurement primitives. `make check` includes their regression suites.
They are not runtime dependencies of the codec. Full benchmark collection is
explicit; general benchmark orchestration is also available through codecbench.

## Requirements and output

Collection requires Linux, Python and GNU `time`. Plotting additionally uses
the packages in `requirements.txt`. `telemetry.py` supports Python 3.10+;
`adaptive_experiment.py` uses Python 3.11+ for streaming file hashes.
Build the executable with `make` before collecting measurements.

Choose output directories outside the checkout and build context. BENCH_OUTPUT
and BENCH_PLOTS below are shell variables, not implicit tool configuration.
`--output` is required for collection and plotting. No run directory is
selected inside the source checkout by default.

```sh
BENCH_OUTPUT=$(mktemp -d)
BENCH_PLOTS=$(mktemp -d)
python3 -m pip install -r bench/requirements.txt
make
python3 -B bench/telemetry.py run --output "$BENCH_OUTPUT" --repeats 3
python3 -B bench/telemetry.py plot "$BENCH_OUTPUT" --output "$BENCH_PLOTS"
```

For digest-heavy files use `--profiles normal mid split` to separate the
effect of the mid predictor from the split transform. The container summary
counts split blocks and their unmodeled binary bytes. With codec_bench.py,
`--only cadapt-default,cadapt-split-3` compares default against split at
the 32 MiB tier. Use the same named input for both measurements.

The default input is the decompressed enwik8 member of
`static/corpus/enwik8.zip`. Runs default to normal, fast and max profiles,
one thread and a 674 MiB requested budget. `--memory` requests a byte budget
which the runner maps to an encoder tier; it does not pass a decoder cap to
encode. `--profiles`, `--threads`, `--segment-bytes`, `--repeats` and
`--max-bytes` control the matrix. A prefix run is identified as partial input.
Use `--help` for the complete command interface.

Each collection has a unique directory with executable/input identity,
configuration, per-run commands, status, sampled metrics and raw process
measurements. Failed or interrupted runs remain explicit failures. `--verify`
includes encoder round-trip proof in timing; it is disabled by default.
Do not compare measurements with different verification policies as equivalent.

## Metrics and comparison

`codec_bench.py` runs each executable in a separate process and reports complete
output bytes, encode/decode CPU and wall seconds, peak RSS, and byte-exact
restoration. A failure to restore makes the run fail. CPU time measures total
CPU work; wall time measures latency and includes scheduling effects.

```sh
unzip -p static/corpus/enwik8.zip enwik8 > "$BENCH_OUTPUT/enwik8"
python3 -B bench/codec_bench.py --input "$BENCH_OUTPUT/enwik8" --scratch "$BENCH_OUTPUT"
```

`xz`, `zstd` and `kanzi` are discovered on PATH. `--kanzi` selects an explicit
external executable. `--only` filters codec configurations. `--json` writes
the resulting measurements to an explicitly selected file.

The authoritative regression floors are under `tools/`; `make gate`,
`make ratio-floor` and `make corpus-floor` evaluate them. This directory has
no independent floor definition. Shared hosts use alternating candidate/base
runs; absolute throughput comparisons require the reference environment.

## Measurement instruments

- `adaptive_experiment.py` compares a baseline executable with adaptive
  candidates on complete files and folders. It requires an output directory
  and records verification separately from timed encoding.
- `redundancy_probe.c` measures repeated byte/context structure.
- `stream_census.c` partitions candidate-transform opportunities without
  counting a byte twice. Its estimated removable bytes are bounds, not actual
  compression gains.
- `markup_book_proto.c` tests a reversible markup transform independently of
  the codec wire format. Its output is not a cadapt container.
- `slot_price.py` measures context ablations using a development build with
  `ADAPT_SIZES_OVERRIDE`. `ADAPT_DROP_MASK` selects omitted contexts;
  `ADAPT_SIZES` and `ADAPT_CLASS_CODE` control development sizing and class
  history; ADAPT_MODEL2_SLOTS selects model2 slot experiments. These outputs require the same development configuration to decode.
- `probe_util.h` shares bounded parsing, hashing and I/O primitives between
  the probes. Tests cover inverse transforms, limits and failure behavior.
- `fetch_scripts.py` fetches the multilingual corpus with article/revision
  provenance and hashes in `static/corpus/scripts/manifest.json`.

## Interpretation

An algorithm explanation or microbenchmark does not prove a complete-container
gain. Compare verified outputs on the same inputs and account for metadata,
search work, model memory and initialization. Keep measurement records separate
from source and promote only reviewed, self-contained evidence into release
documentation or machine-readable regression definitions.

### Paired RECORD benchmark

On Linux, compare two builds on the exact 15 original and 15 held-out
wheel RECORD manifests (pinned sizes and SHA-256 in `record_corpus.json`).
The input directory may be a matching Python site-packages directory or
a directory containing the RECORD bytes named by package. A mismatch is
an error; the script never silently substitutes another installed version.

```sh
python3 bench/record_bench.py --baseline /path/to/baseline/cadapt \
  --candidate adpat/c/build/cadapt --baseline-profile split \
  --records-dir /path/to/site-packages --repeats 5 --out record-results.csv
```

Use `--baseline-profile default` to compare against the pre-split default
profile instead of holding `-3 --transform split` fixed. Both binaries
should use the same compiler and flags. Timings alternate pair order,
verify every restoration, and measure user plus system CPU seconds and
peak RSS (KiB) via a small wait4 launcher. A summary sums per-file median
times, identical archive sizes and the largest peak RSS. The full CSV
preserves each run, input hash and archive hash. Shared-host timings are
relative observations, not the locked reference-host throughput floor.


To reduce scheduler variation, run both paired comparisons on the same
available logical CPU (for example, prefix both commands with
`taskset -c 3`). Avoid concurrent workloads. Keep the original/default
and merged/split CSVs for the same candidate binary, then run the
explicit RECORD promotion gate:

```sh
python3 bench/record_gate.py --against-main record-vs-main.csv \
  --against-original record-vs-original.csv
```

It rejects incomplete, mismatched, non-deterministic or inexact runs.
Each corpus must reach at least 5% smaller archives, 3x encode and 5x
decode CPU speed, and 60% lower peak encode and decode RSS against
the original profile. No aggregate metric may regress against the merged
split baseline. The command exits nonzero on failure. This separate
local gate does not replace the general corpus or reference-host CI.

### Phase 5: reference-host confirmation

The absolute floors in `tools/ratio_floor.json` were locked on an
AMD Ryzen 5 5600X. Run the following on that same reference machine,
not on a shared hosted runner. Use the committed corpus manifest and
the exact matching 30 RECORD inputs. For the general corpus, the
reference job requires a registered self-hosted Linux x64 runner with
label `reference` and repository variable `REFERENCE_RUNNER=true`;
it intentionally skips pull requests. Run the CI workflow manually
on the candidate branch, or on the approved revision, with the runner
online. If the mixed corpus has not been provisioned, fetch it with
`make corpus` before checking its floors.

To check the RECORD regression on the reference machine independently
of the general-corpus CI, build the candidate and the three pinned
baselines with the same compiler and flags, run all comparisons serially
on one available logical CPU, and retain each CSV. For example, from
a clean candidate checkout on the reference machine:

```sh
set -eu
root=$(pwd)
# Set RECORDS to the directory containing the manifest-matching inputs.
: "${RECORDS:?set RECORDS to the pinned RECORD corpus directory}"
CPU=${CPU:-3}
work=$(mktemp -d)
for entry in \
  prephase4:09e3591aec3c11964a293723c0e6c8c3b35b8311 \
  original:7798c314d02ba483f2d259d146f37176a0d4a436 \
  phase4:3e81f17f414f2353bcac24f496da6c17bcd9297a
do
  name=${entry%%:*}
  revision=${entry#*:}
  git worktree add --detach "$work/$name" "$revision"
  make -C "$work/$name/adpat/c" all
done
make -C adpat/c all
for name in prephase4 phase4 original; do
  profile=split
  repeats=7
  if [ "$name" = original ]; then profile=default; repeats=3; fi
  taskset -c "$CPU" python3 bench/record_bench.py \
    --baseline "$work/$name/adpat/c/build/cadapt" \
    --candidate "$root/adpat/c/build/cadapt" --baseline-profile "$profile" \
    --records-dir "$RECORDS" --repeats "$repeats" --out "record-vs-$name.csv"
done
python3 bench/record_gate.py --against-main record-vs-prephase4.csv \
  --against-original record-vs-original.csv
python3 bench/record_gate.py --against-main record-vs-phase4.csv \
  --against-original record-vs-original.csv
make gate
make corpus
make corpus-floor
# Preserve the CSVs and gate logs before removing the temporary worktrees.
```

Do not label results as reference-host measurements unless the host CPU,
revision, compiler and commands are independently verified. A skipped
reference job is not a passing reference benchmark.
