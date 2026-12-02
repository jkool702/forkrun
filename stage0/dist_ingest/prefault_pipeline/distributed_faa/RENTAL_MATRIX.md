# Physical rental campaign matrix (prepared, NOT executed in this work order)

Self-contained. **Do not run physical rental here.** Build + validate locally
(fake NUMA) first; record machine facts; run with external process-group
watchdog; independent review before Gate 1. **No production integration.**

## Profiles
```
python3 benchmarks/distributed_faa_bench.py --profile local-smoke ...      # local fake-NUMA; default; NOT rental
python3 benchmarks/distributed_faa_bench.py --profile rental-core  --dry-run ...
python3 benchmarks/distributed_faa_bench.py --profile rental-extended --dry-run ...
```
`--dry-run` / `--manifest-only` prints full expected matrix + total count
before execution. Explicit `--claim-size`, `--continuous-chunk-size`,
`--input-size`, `--nodes`, `--reps`, `--seed`, `--out`, `--timeout`.

## Machine facts to record first (rented machine)
Complete discovered physical NUMA node list; sparse IDs; sockets; node CPU
lists; distance matrix; memory sizes; kernel; **actual THP settings**
(`/sys/kernel/mm/transparent_hugepage/enabled`, `shmem_enabled`, `defrag`);
affinity restrictions; `move_pages` availability/permissions; hugepage size.
Use `stage0/dist_ingest/topology.py`. Same node list for every cell.
**Full effective affinity + node-local mask verified per claimer + prep helper.**

## rental-core — exact manifest + counts: **670 runs**
`(4 baseline + 6 distributed) x 5 Q = 50 mode/quantum configs`.
Node list = complete discovered physical list; `Q` ∈ {256K,512K,1M,2M,4M};
ring capacity 4 MiB/node; `slots_per_node=4MiB/Q`; uma_direct total-slots
parity; identical input pattern + schedule + **256 KiB producer writes**;
randomized balanced order (`--seed`); raw evidence preserved; any invalid
run → nonzero.

### 14.1 primary continuous diagnostic — **500**
`10 families × 5 Q × {1GiB,4GiB} × continuous × 256KiB feeder × 5 reps = 500`.
diagnostic integrity. identical input/schedule/feeder/nodes/ring/consumer.

### 14.2 full-integrity correctness — **50**
`10 × 5 Q × 1 × 256MiB × continuous × 256KiB × full integrity = 50`.
independent known-answer checksums + exact accounting. correctness/placement
evidence, not throughput. placement sampling optional w/ separate accounting.

### 14.3 feeder granularity sensitivity — **120**
`10 × {256K,2M} × {1GiB,4GiB} × continuous × 4MiB producer writes × 3 = 120`.
diagnostic. compare feeder generation/write-flush/input-wait/throughput
separately; not attributing feeder effects to FAA claim size.
**rental-core total = 500+50+120 = 670.**

## rental-extended — prepared; NOT executed; preserve exact manifest; mark incomplete if not run
Everything in rental-core PLUS:
### 14.4 schedule sensitivity
`continuous + burst-gap + bursty-variable`; ≥ Q{256K,2M,4M}; all 10 families;
1GiB; continuous 1 + burst schedules 3 reps/cell (+ feeder schedule...).
If rental time/resources prevent, preserve exact manifest + mark incomplete;
do not silently drop cells.
### 14.5 THP + placement sensitivity
Default-THP vs `MADV_NOHUGEPAGE` placement-focused; **≥ 256K + 2M**; PWRITE +
MMAP; all preparation strategies; `--placement-sampling`. Actual page-residency
samples, errors, unknown counts, query overhead. **Not primary throughput
evidence** unless sampling overhead excluded or separately accounted.
System-default vs nohugepage runtime comparison.
**rental-extended exact counts in `manifest.json`.**

## Execution safety — external process-group watchdog (REQUIRED)
Outer watchdog covers Python driver + synchronous feeder writes + prototype
children + any helpers; **all child processes remain in supervised process
group**; **do NOT use `timeout --foreground`**. Appropriate configurable limit
(NOT dangerously short). NOT relying on `communicate(timeout=...)` alone.
```bash
timeout --signal=TERM --kill-after=10s 2h \
  python3 .../distributed_faa_bench.py --profile rental-core --execute --out "$OUT" \
  --nodes "$NODES" --seed 1234 --timeout 600 ...
# NOTE: rental-core is NOT launched by default; --execute is the explicit opt-in.
# Without --execute (or with --dry-run/--manifest-only) it prints the full matrix
# + count and exits 0 WITHOUT running. This work order does NOT run a physical rental.
```
### Watchdog test (must exercise actual SIGKILL escalation)
A child that **ignores SIGTERM and blocks on stdin**: `timeout` sends TERM,
child ignores, after `--kill-after` sends **SIGKILL** to process group.
Verify timeout status + **no orphaned descendants** remain (`ps`, `pgrep`,
process-group check). Record results (see `SANITIZER_EVIDENCE.md` /
`CLOSEOUT.md` "external timeout smoke results").

## Analysis requirements
Report ALL 50 mode/quantum configs + extended. Per condition: run count +
validity; median/min/max/stdev/CV; median throughput; per-node throughput +
bytes; FAA op count + claim time; prep + materialization cost; input wait +
slot wait; overlap union wall; feeder metrics; node distribution + completion
imbalance; placement evidence + limitations; PWRITE vs MMAP; lazy vs serial
vs pipeline; baseline vs distributed. **Paired comparisons by repetition
where ordering allows.** No winner on throughput alone: consider memory
placement, policy-call count, correctness, claim overhead, input/compute
overlap, ring capacity, tail behavior, implementation complexity. Answer the
15 questions in the work order §15. **No universal optimum claim.**
