# WO-NATIVE-PERF-PROFILING — Final report

## 1. Executive summary

Native `perf` profiling was completed on six canonical G8 benchmark cases
(DPL regular-file discard with shard/worker contrasts, DPL regular-file
real plugin workload, DZC pipe discard, and DZC pipe real plugin workload).
All six profiles produced complete DWARF-unwound native C call stacks with
resolved forkrun engine symbols, and every benchmark arm passed the existing
correctness/digest validation.

Main conclusions:

1. **DPL file discard is kernel-memory/contention bound, not forkrun C
   compute bound.** 71–74% of CPU samples are kernel; self samples in
   `libforkrun_python.so` are only 6.6–8.7% (mostly scanner
   `scan_batch_avx2`, 4.5–5.6%). `rep_movs_alternative` alone is 25.6% of
   samples in `dpl-discard-n4-w14`, split across ingest read (9.8%),
   scanner pread (8.0%), materialization pwrite (6.8%), and indexer pread
   (0.5%).
2. **The strongest specific bottleneck candidate is fallow
   `fallocate(PUNCH_HOLE)` versus pwrite inode-rwsem contention on the one
   shared memfd.** In `dpl-discard-n4-w14`, `__x64_sys_fallocate` is 12.9%
   inclusive and fallow's `rwsem_spin_on_owner` is 8.8% of all samples; pwrite
   adds another 2.7% `osq_lock` / 1.1% rwsem wait. Combined inode-rwsem
   wait/spin samples are 13.4% of samples (9.3–10.1% in the other discard
   variants). This is a whole-inode lock conflict (`shmem_fallocate` versus
   `shmem_file_write_iter`), even though the punched range is already
   consumed.
3. **Scaling DPL discard with more shards or workers does not improve wall
   time; it only adds CPU overhead.** Unprofiled medians are flat:
   2 nodes/14 workers 1651 ms, 4 nodes/14 workers 1659 ms, 4 nodes/28 workers
   1637 ms (~6.1–6.6 GB/s for 10 GiB). 28 versus 14 workers raises task-clock
   10.0 → 13.4 s (+34%), cycles 37.1 → 48.1 B (+30%), and context switches
   144k → 267k (+85%) with no wall gain. Worker-role samples grow 32.1% →
   54.3%; workers spend CPU in `fr_py_claim_wait_poll`/eventfd/poll wakeups
   and repeated `getenv()` calls, not payload work.
4. **Real plugin workload is worker-payload + parent-output-collection bound;
   forkrun engine self is only 1.6%.** 79.4% of samples are inside
   `fr_py_plugin_call` (plugin `find_field` 20.9%, libc `memcmp`/`printf`/
   `strtoll` etc. called from the plugin). In addition, the canonical G8
   driver's `b"".join(bytes(x) for x in out)` parent output collection is
   **39–40% of `G8_MAP_NS`** (1.15–1.28 s of a 2.88–2.91 s timed run; separate
   split diagnostic). File versus pipe plugin profiles are nearly identical
   because plugin + parent output dominate; DZC pipe acquisition is hidden.
5. **DZC pipe discard is ~1.7× slower than DPL file discard** (2.84 s vs
   1.66 s; 3.8 vs ~6.1–6.6 GB/s) and spends CPU in pipe/producer overhead:
   kernel 75.1%, `cat` producer 15.2% of samples, pipe page allocation/free
   (`kernel_init_pages` 7.8%, `__list_del...` 2.8%),
   `memcpy_orig` 6.1% under `iter_file_splice_write` / `splice`, and
   `fr_dist_transfer_pipe_chunk` 19.2% inclusive. No large forkrun C compute
   hotspot exists on this path.
6. **Off-CPU/scheduler tracing is blocked by permissions** (tracefs
   root-only; `perf sched record` cannot read trace events; `bpftrace`
   requires root; `bpf-offcputime` fails EPERM / no kernel BTF). No privilege
   or sysctl changes were made. This remains an explicitly capability-limited
   follow-up.

## 2. Environment and methodology

### 2.1 Host and tooling

- Kernel/distro: `7.1.10-200.numa_emu.fc44.x86_64`, Fedora 44.
- CPU: Intel i9-7940X, 14 cores / 28 threads, one socket; L3 19.3 MiB.
- NUMA: **fake NUMA 4 nodes (`numa=fake=4`), every node's cpulist is 0–27,
  distances all 10.** No physical multi-socket locality conclusions apply.
- THP: `enabled=[always]`, `shmem_enabled=[always]`.
- `perf`: `/usr/bin/perf`, `perf version 7.3.8-200.fc44.x86_64`;
  `kernel.perf_event_paranoid=1`, `kernel.kptr_restrict=0`; `cycles` event
  and DWARF call graphs work unprivileged.
- FlameGraph: `/mnt/ramdisk/FlameGraph` at git SHA
  `41fee1f99f9276008b7cd112fca19dc3ea84ac32`; scripts unmodified.
- Compiler: `gcc (GCC) 16.2.1 20261029 (Red Hat 16.2.1-3)`, Python 3.14.10.
- Initial load average ~1.5 with normal desktop processes; no profiling or
  benchmark job ran concurrently. All case phases ran sequentially.

### 2.2 Baseline and worktree hygiene

Active `/mnt/ramdisk/forkrun` was on an older branch
(`WO-NUMA-ONE-SHOT-RENTAL-PREPARATION-C4-C5-CORRECTIONS-4` @ `a1db06a0`)
and dirty (deleted session files, untracked artifacts). It was left
untouched. The clean integration branch
`WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1` was verified
against `origin` at:

- **Starting/source commit:** `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
- **Profiling branch:** `WO-NATIVE-PERF-PROFILING`
  (`/tmp/opencode/worktrees/WO-NATIVE-PERF-PROFILING`)

No protected files (`forkrun_ring.c`, `forkrun_ring.h`,
`forkrun_substrate.h`, `substratestubs.c`, stage0 `dist_ingest.*`),
`frun.bash`, `ring_loadables/*`, or FlameGraph files were modified.
No scanner/DPL/DZC/worker/queue/output algorithm was changed.

### 2.3 Symbol readiness and profiling build

The normal substrate is built `-O1` without debug info; tracked x86
loadables have symbols but no DWARF and are embedded in `frun.bash`.
The profiling build was made **in-place in the profiling worktree** with:

```sh
CFLAGS='-O1 -fPIC -Wall -Wextra -g' make -f Makefile.substrate python-substrate
```

Effective flags preserve the normal optimized build plus `-g` and the normal
reproducibility flags (`-ffile-prefix-map=.`, pinned `__DATE__`/`__TIME__`,
`-DSHELL -DHAVE_CONFIG_H`, bash header includes, `-Wl,--no-undefined -ldl
-lrt -pthread -Wl,--build-id=none`). The profiling `.so` has
`.debug_*` sections and full symtab; its `.text` section SHA-256
`e42ff6e31c8ab0832f33571f6b13eb3296caea183f4545c0807764263b6b3d9f` is
**byte-identical to the normal baseline build's `.text`**. Thus `-g` did
not change code generation. Profiling substrate sha256
`2db1df20aba3215d81507316359624386e35374486bdeee81f2dd40c487801f4`.
A smoke `perf report` verified native symbols (e.g. `fr_dist_executor`,
`fr_dist_pwrite_full_ctx`, `fr_py_ack_core`, `scan_batch_avx2`) before the
campaign. Full build output is in `profiling-build.log` and identities in
`metadata.json`.

Bash frontend was not profiled: its embedded loadable blob lacks DWARF and
this WO forbids changing `frun.bash`/loadables behavior merely to profile.
The Python-locked canonical cells exercise the same C engine through the
debug substrate.

### 2.4 Canonical cases and validation

Cases are existing G8 manifest cells, driven by the existing G8
`py_command()` driver template and `build_plugins()` (unchanged), wrapped by
`perf_harness.py` (`cases.json` records exact manifest path/benchmark_id,
fixture identity, expected output digest and DPL report fields):

| case | phase / G8 cell | input and config | validation |
|---|---|---|---|
| `dpl-discard-n4-w14` | Case 1a `discard-pylocked-w1-large-dpl-n4-w14-q2M` (FULLDRY) | W1 10 GiB, DPL, 4 nodes, 14 workers, Q=2 MiB, discard | report totals=10 GiB, failed/cancelled=0; output 0 B; DPL `transfer=read_pwrite` |
| `dpl-discard-n4-w28` | Case 1b `wscale-pylocked-discard-dpl-n4-w28` (FULLDRY) | W1 10 GiB, 4 nodes, 28 workers, discard | same, `transfer=read_pwrite` |
| `dpl-discard-n2-w14` | Case 1c `discard-pylocked-w1-large-dpl-n2-w14-q2M` (RENTAL; t10g fixture = existing W1-large same size/hash) | W1 10 GiB, DPL, 2 nodes, 14 workers, discard | same, `executor_count=2` |
| `dpl-real-plugin-n4-w14` | Case 2 `plugin-pylocked-ml-light-p2g-dpl-n4-w14-q2M` (FULLDRY) | ML-LIGHT 2 GiB, C plugin `ml_process_light`, 4 nodes, 14 workers | report totals=2 GiB; output 1,417,026,827 B, xxh3 `8456a29e…` |
| `dzc-pipe-discard-n4-w28` | Case 3 `discard-pylocked-w1-large-dpl-zc-n4-w28-q2M` + `--pipe-input` (FULLDRY) | W1 10 GiB via real pipe (`cat` producer), DZC, 4 nodes, 28 workers | report `zero_copy=true`, `transfer=splice`, `zc_pipe_chunks=5120`, fallbacks=0; output 0 B |
| `dzc-pipe-real-plugin-n4-w14` | Case 4 `plugin-pylocked-ml-light-p2g-dpl-zc-n4-w14-q2M` + `--pipe-input` (FULLDRY) | ML-LIGHT 2 GiB via pipe, DZC, C plugin, 4 nodes, 14 workers | same output digest; report `zero_copy=true`, `transfer=splice`, `zc_pipe_chunks=1024`, fallbacks=0 |

Fixtures: `W1-large.bin` 10,737,418,240 B xxh3
`c8472ff045b0da8a7c698c56181dc9ca`; `ML-LIGHT-p2g.bin` 2,147,483,648 B
xxh3 `159712659f19b08de5ee8b4824888e55`. Expected existing G8 baselines and
provenance are recorded per case in `cases.json` (e.g. G8 dry-run medians
~6.3–6.6 GB/s for DPL discard W1, ~745 MB/s for ML-LIGHT plugin, ~3.85 GB/s
for zc pipe discard).

Every run validates: rc=0, fixture size/hash, DPL JSON report fields,
acquired/materialized totals == input size, and output byte count + full
xxh3_128 digest. **All 84 benchmark command invocations** (18 unprofiled
runs, 12 `perf stat` invocations × 5 runs = 60, 6 `perf record` runs)
passed validation.

### 2.5 Profiling collection

- Unprofiled: 3 repeats per case, fresh G8 driver process per run, timing
  the canonical `G8_MAP_NS` (`forkrun.map` + output consumption).
- `perf stat`: 5 repeated runs in one invocation per event set, for both
  `perf stat -d -r 5 -- <driver>` and explicit
  `-e cycles,instructions,branches,branch-misses,cache-references,cache-misses,task-clock,context-switches,cpu-migrations,page-faults`.
- `perf record`: one representative run per case:
  `perf record -F 99 -e cycles --call-graph dwarf,16384 --inherit -o
  perf.data -- <driver>`. DWARF was chosen because the optimized `-O1`
  build omits frame pointers; stacks resolve both user and kernel frames
  and include inherited descendants (scanner/indexer/ingest/workers).
- Flamegraph: `perf script -i perf.data -F
  comm,pid,tid,time,event,ip,sym,dso` → FlameGraph `stackcollapse-perf.pl`
  → `flamegraph.pl --title '<case> — native CPU samples' --countname samples`.
  The field list omits sample period (and `trace`, rejected for hardware
  events by this perf) so stackcollapse weights each sample as 1: **sample
  counts are the weighting basis**, not sampled cycle periods.
- `perf report --stdio --sort comm,pid,dso,symbol`: self and inclusive
  summaries; this perf 7.3.8 lacks a `tid` sort key (`comm,pid,dso,symbol`
  used instead). Per-PID role labels in this report come from explicit stack
  markers (e.g. `fr_dist_executor`, `core_scanner_loop`,
  `fr_py_plugin_invoke`, `ring_fallow_phys_main`), not from TID ordering;
  they are a coarse CPU-sample attribution, not per-thread call timing.

## 3. Timing, overhead, and hardware counters

### 3.1 Unprofiled baseline and profiler overhead

Measured `G8_MAP_NS` (`forkrun.map` + output consumption), ms:

| case | unprofiled median (range) | MB/s | stat(-d) med | stat(selected) med | perf record | record delta |
|---|---:|---:|---:|---:|---:|---:|
| `dpl-discard-n4-w14` | 1658.9 (1652.8–1662.7) | 6473 | 1640.0 | 1634.5 | 1628.9 | −1.81% |
| `dpl-discard-n4-w28` | 1636.9 (1634.3–1653.1) | 6560 | 1650.0 | 1645.2 | 1640.1 | +0.20% |
| `dpl-discard-n2-w14` | 1651.1 (1642.3–1667.8) | 6503 | 1642.0 | 1660.0 | 1633.4 | −1.07% |
| `dpl-real-plugin-n4-w14` | 3025.7 (2938.3–3028.2) | 710 | 2969.8 | 2941.4 | 2879.5 | −4.83% |
| `dzc-pipe-discard-n4-w28` | 2835.1 (2823.0–2873.4) | 3787 | 2846.8 | 2874.7 | 2813.3 | −0.77% |
| `dzc-pipe-real-plugin-n4-w14` | 2900.4 (2849.1–3010.6) | 740 | 3010.4 | 2966.7 | 3045.3 | +5.00% |

`perf record` map-phase deltas are within normal run-to-run variation
(±5%) at 99 Hz; the perf tool's own startup/write adds ~1.4–1.8 s external
wall outside the workload's timed map region (record wall 3.2–6.1 s vs
unprofiled 1.7–3.5 s). `perf stat` runs 5 in-process repetitions per
invocation; per-run elapsed from its logs is ~1.70–1.71 s for discard,
~3.55 s for file plugin, ~2.93 s for pipe discard, ~3.61 s for pipe plugin,
matching unprofiled wall within ~1%. Profiling did not distort the
measurement materially; profiled timings are not used as production
throughput results.

### 3.2 Hardware/software counters

From `perf-stat/*.stat-selected.log` (5 runs, `+-` variation in raw logs):
cycles enabled 66.5–66.9 %, instructions/branches/cache events enabled
82.9–83.5 %; counts are kernel-scaled for multiplexing and are approximate.
`perf stat -d` logs are also retained but had heavier multiplexing
(cycles/instructions ~37–38% enabled, branches ~25%, some events `<not
counted>`) and are not used for exact comparisons.

| case | cycles (B) | instr (B) | IPC | branch miss | cache miss / ref | task-clock (s) | ctx switches | migrations | page faults |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| dpl-discard-n4-w14 | 37.07 | 20.15 | 0.54 | 0.46% | 49.6% | 10.02 | 144,355 | 760 | 20,889 |
| dpl-discard-n4-w28 | 48.10 | 22.65 | 0.47 | 0.72% | 48.9% | 13.40 | 266,621 | 17,701 | 28,974 |
| dpl-discard-n2-w14 | 41.64 | 23.09 | 0.55 | 0.61% | 37.2% | 11.69 | 259,576 | 326 | 16,939 |
| dpl-real-plugin-n4-w14 | 109.31 | 231.84 | 2.12 | 0.59% | 47.8% | 27.20 | 52,645 | 715 | 724,241 |
| dzc-pipe-discard-n4-w28 | 55.63 | 36.68 | 0.66 | 0.61% | 26.4% | 14.92 | 232,904 | 1,203 | 27,960 |
| dzc-pipe-real-plugin-n4-w14 | 115.79 | 234.37 | 2.02 | 0.59% | 45.9% | 28.81 | 55,394 | 972 | 723,300 |

Reading: branch mispredicts are low everywhere (<0.72%), so branch cost is
not a limiter. DPL discard has low IPC 0.47–0.55 with high cache-miss ratios
and high kernel copy share — consistent with memory-copy/page-operation
cost rather than instruction throughput. Real plugin workloads have IPC
~2.0–2.1 and ~232–234 B instructions — CPU/instruction-bound in the plugin;
pipe discard uses ~1.8× the instructions and ~1.5× task-clock of file
discard for the same 10 GiB (pipe/cat/splice/page churn). `perf stat -d`
additionally reports L1d-load-misses 1.68 B (36.4%) / LLC-loads 269 M (62.8%
miss) for n4w14, but those are heavily multiplexed; treat as directional.

## 4. Sample attribution (self vs inclusive)

Self percentages are samples whose leaf frame is that category/symbol;
inclusive samples are samples with that symbol/DSO anywhere in the stack
(categories can overlap, so inclusive DSO percentages may sum >100%).
Full tables are in `analysis-tables.md` and `results-summary.json`; the
six committed SVGs are in `flamegraphs/`.

### 4.1 Self samples by DSO category (%)

| case | samples | kernel | libc | python | forkrun engine | plugin | ctypes | cat |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| dpl-discard-n4-w14 | 1307 | 71.2 | 3.0 | 12.8 | 8.7 | 0 | 3.9 | 0 |
| dpl-discard-n4-w28 | 3127 | 73.7 | 3.8 | 13.1 | 6.6 | 0 | 2.4 | 0 |
| dpl-discard-n2-w14 | 1319 | 74.2 | 3.4 | 10.9 | 8.5 | 0 | 2.7 | 0 |
| dpl-real-plugin-n4-w14 | 2749 | 19.2 | 44.8 | 1.1 | 1.6 | 33.1 | 0.2 | 0 |
| dzc-pipe-discard-n4-w28 | 1739 | 75.1 | 3.0 | 12.1 | 7.4 | 0 | 2.0 | 0.1 |
| dzc-pipe-real-plugin-n4-w14 | 3034 | 21.3 | 45.2 | 0.8 | 1.6 | 30.9 | 0.1 | 0 |

### 4.2 CPU-sample share by process role (%)

Roles are inferred per PID from distinct stack markers (scanner, ingest,
fallow, orderer, indexer, worker, cat, parent); all samples in a PID share
its role.

| case | worker | dpl_ingest | scanner | fallow | cat | orderer | indexer | parent |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| dpl-discard-n4-w14 | 32.1 | 30.0 | 18.2 | 13.1 | 0 | 3.2 | 2.4 | 1.1 |
| dpl-discard-n4-w28 | 54.3 | 23.2 | 12.4 | 5.8 | 0 | 2.6 | 1.3 | 0.4 |
| dpl-discard-n2-w14 | 44.3 | 20.5 | 15.5 | 12.7 | 0 | 3.9 | 2.1 | 1.0 |
| dpl-real-plugin-n4-w14 | 81.8 | 3.4 | 4.7 | 1.0 | 0 | 2.1 | 0.1 | 6.9 |
| dzc-pipe-discard-n4-w28 | 38.4 | 20.0 | 12.9 | 9.1 | 15.2 | 2.2 | 1.4 | 0.9 |
| dzc-pipe-real-plugin-n4-w14 | 78.8 | 3.9 | 4.6 | 1.1 | 2.6 | 2.4 | 0.3 | 6.4 |

For plugin cases most of the worker-role "libc" samples are inside
`fr_py_plugin_call` (plugin-issued `memcmp`/`printf`/`strtoll`); the role
matrix is CPU-sample attribution, not wall-time share.

## 5. Profile interpretation by case

### 5.1 DPL regular-file discard (n4w14 / n4w28 / n2w14)

Top self symbols (`dpl-discard-n4-w14`): `rep_movs_alternative` 25.6%,
`rwsem_spin_on_owner` 9.9%, `scan_batch_avx2` 5.6%, `kernel_init_pages`
4.7%, `osq_lock` 3.4%, `entry_SYSRETQ_unsafe_stack` 2.6%,
`_PyEval_EvalFrameDefault.cold` 1.8%, `syscall_return_via_sysret` 1.7%.
Top inclusive engine paths: `fr_dist_executor` 30.0%,
`fr_dist_pwrite_full_ctx` 15.8%, `fr_dist_read_claim` 13.5%,
`ring_fallow_phys_main` 13.1%, `core_scanner_loop`/`ring_numa_scanner_main`
18.1%, `scan_batch_avx2` 5.7%, worker ack/claim `fr_py_complete` 7.5% /
`fr_py_claim` 5.4%, orderer `ring_order_main` 3.2%, indexer
`ring_indexer_numa_main` 2.4%.

Kernel copy attribution (`rep_movs_alternative`, 334 samples = 25.6%):
- `fr_dist_read_claim` (ingest read source→staging): 128 (9.8%)
- `core_scanner_loop` (scanner pread memfd→buffer): 105 (8.0%)
- `fr_dist_pwrite_full_ctx` (staging→memfd pwrite): 89 (6.8%)
- `ring_indexer_numa_main` (indexer pread): 7 (0.5%)
`kernel_init_pages` (61 = 4.7%) is 58 samples under pwrite (memfd page
allocation/zeroing for newly written pages; THP already enabled).

Fallow/pwrite inode-rwsem contention:
- Fallow `ring_fallow_phys_main` inclusive 168 samples (12.9%); its self
  work is dominated by `rwsem_spin_on_owner` 115 (8.8%) and `osq_lock` 10
  (0.8%) inside `shmem_fallocate` invoked by `fallocate_punch_checked`.
- pwrite (`fr_dist_pwrite_full_ctx`) also waits on the same inode rwsem:
  `rwsem_spin_on_owner` 15 + `osq_lock` 35 = 50 samples (3.8%).
- Combined rwsem wait/spin samples: 175/1307 = 13.4% (n2w14 132/1319 =
  10.0%; n4w28 292/3127 = 9.3%). Stack evidence shows both
  `shmem_fallocate` and `shmem_file_write_iter` calling
  `rwsem_down_write_slowpath` on the shared memfd inode. This is the
  clearest specific contention signal in the profiles.

Worker/shards contrast:
- Wall time is essentially identical across n2w14 / n4w14 / n4w28
  (1651 / 1659 / 1637 ms median), while 28 workers add 34% task-clock,
  30% cycles, and 85% context switches with no throughput gain.
- At w28 the worker role reaches 54.3% of samples: `native_queued_spin_lock_slowpath`
  165 (5.3%, mostly `remove_wait_queue`/`eventfd_read` under
  `fr_py_claim_wait_poll`), `entry_SYSRETQ_unsafe_stack` 151 (4.8%), and
  `getenv` 45 (1.4%, inside `fr_py_claim` 27, `fr_py_ack_core` 11,
  `fr_py_maybe_die_before_notify` 7). `fr_py_claim` inclusive rises to 26.9%
  and `fr_py_claim_wait_poll` 21.7%. At w14 worker role is 32.1% and
  `getenv` 9 (0.7%). More workers waste CPU on claim/ack/poll machinery
  while ingest/scanner/fallow kernel work limits wall.

### 5.2 DPL regular-file real plugin workload (ML-LIGHT 2 GiB, 14 workers)

Self categories: libc 44.8%, plugin `ml_plugin_light.so` 33.1%, kernel
19.2%, forkrun engine 1.6%, Python 1.1%, ctypes 0.2%. Top self symbols:
`find_field` 20.9%, `__memcmp_evex_movbe` 12.3% (plugin-called), `__printf_buffer`
8.6%, `process_once` 7.8%, `strtoll_l_internal` 5.2%, `rep_movs_alternative`
4.8%, `__printf_buffer_write` 3.9%, `emit_light` 3.5%, `__strchrnul_evex`
3.4%, `__memmove...` 3.1%, `_itoa_word` 2.7%. Top engine inclusive:
`fr_py_plugin_call` 79.4% / `fr_py_plugin_invoke` 79.3% (includes the
plugin and libc calls under it), scanner 4.7%, ingest 3.4%, orderer 2.1%,
fallow 1.0%, engine self only 1.6% (`scan_batch_avx2` 1.4%).
Parent role is 6.9% of CPU samples, and those samples are dominated by
`bytes()`/`b"".join` copying in the G8 driver's output consumption
(`stringlib_bytes_join`/`PyBuffer_ToContiguous`/`memcpy` and page faults).

**Important benchmark envelope finding:** a split diagnostic of the
same generated driver (canonical driver source unchanged; one-off timing
around `forkrun.map` vs the subsequent `b"".join(bytes(x)...)`):

| case | map phase | parent bytes()+join | total |
|---|---:|---:|---:|
| `dpl-real-plugin-n4-w14` | 1.760 s | 1.147 s (39.4%) | 2.907 s |
| `dzc-pipe-real-plugin-n4-w14` | 1.775 s | 1.106 s (38.4%) | 2.881 s |

The canonical G8 Python driver measures map **plus** full output
materialisation; the worker-payload phase is ~1.76 s, and ~1.1–1.15 s
(serial single-threaded) is parent output copy. Forkrun engine self is
small, plugin/libc does the dominant worker work, and the parent output
collection is a large serial component of the reported benchmark time.
This is a property of the canonical driver/API usage, not of the C engine.

### 5.3 DZC pipe discard (W1 10 GiB, 28 workers, `--pipe-input`)

Report attests `zero_copy=true`, `transfer=splice`, `zc_pipe_chunks=5120`,
`zc_fallbacks=0`. Self categories: kernel 75.1%, Python 12.1%, engine 7.4%,
libc 3.0%, ctypes 2.0%, cat 0.1%. Role share: worker 38.4% (claim/ack
overhead), ingest 20.0%, cat producer 15.2%, scanner 12.9%, fallow 9.1%,
orderer 2.2%, indexer 1.4%, parent 0.9%.

Top self symbols: `rep_movs_alternative` 9.8% (cat source read 5.0% +
scanner pread 4.1% + indexer 0.6%), `kernel_init_pages` 7.8% (cat pipe page
allocation 72 = 4.1%, splice/shmem page allocation 64 = 3.7%),
`memcpy_orig` 6.1% (all 106 under `fr_dist_transfer_pipe_chunk` via
`iter_file_splice_write`), `rwsem_spin_on_owner` 5.5% (fallow 86),
`native_queued_spin_lock_slowpath` 5.2%, `scan_batch_avx2` 3.8%,
`__list_del_entry_valid_or_report` 2.8% (pipe page alloc/free lists).
Engine inclusive: `fr_dist_executor` 20.0%, `fr_dist_transfer_pipe_chunk`
19.2%, `fr_py_claim` 15.0%, scanner 12.9%, fallow 9.1%.

Compared with DPL file discard: 2.835 s vs 1.659 s for the same 10 GiB
(3.79 vs 6.47 GB/s), +~49% task-clock per byte (14.9 s vs 10.0 s), more
instructions (36.7 B vs 20.1 B) and higher IPC (0.66 vs 0.54). The
canonical `cat` producer accounts for 15.2% of samples and its kernel pipe
page allocation/free work is visible separately; the DZC splice still does a
kernel copy into memfd (`iter_file_splice_write` → `memcpy_orig`). No large
forkrun C compute hotspot exists.

### 5.4 DZC pipe real plugin (ML-LIGHT 2 GiB, 14 workers, `--pipe-input`)

Profiles are nearly identical to file plugin: worker 78.8%, parent 6.4%,
scanner 4.6%, ingest 3.9%, cat 2.6%, orderer 2.4%, fallow 1.1%;
`fr_py_plugin_call` 77.0%; self categories libc 45.2%, plugin 30.9%, kernel
21.3%, engine 1.6%. Unprofiled median 2900 ms vs file 3026 ms (within run
variation); split map phase 1.775 vs 1.760 s, parent join 1.106 vs 1.147 s.
The pipe/cat cost is hidden under the dominant plugin/worker and parent-join
workload; no meaningful pipe-vs-file profile difference at this workload.

## 6. Answers to the Phase E questions

1. **Largest self/inclusive native costs:** Discard: kernel
   `rep_movs_alternative` (25.6% self n4w14), `rwsem_spin_on_owner` (9.9%),
   scanner `scan_batch_avx2` (5.6%), `kernel_init_pages` (4.7%). Inclusive:
   ingest `fr_dist_executor` 30.0%, scanner path 18.1%, pwrite 15.8%, read
   13.5%, fallow 13.1%. Plugin: `find_field` 20.9%, `memcmp` 12.3%,
   `__printf_buffer` 8.6%, `process_once` 7.8%, plugin call inclusive 79.4%.
   Pipe discard: copy/page/rwsem kernel symbols plus cat 15.2%.
2. **Attribution across categories:** Discard DPL: ~71–74% kernel, ~3–4%
   libc, ~11–13% Python runtime, ~6.6–8.7% forkrun engine, ~2–4% ctypes
   bridge. Plugin: ~45% libc (mostly called from plugin), ~31–33% plugin
   payload, ~19–21% kernel, ~1.6% engine, ~1% Python, ~6.4–6.9% parent
   samples. No Bash shell runtime appears in these Python-locked cells.
3. **Dominant paths:** DPL discard is dominated by ingest/scanner/fallow
   kernel memory operations (copy, page allocation/zeroing, fallocate rwsem
   contention) and worker claim/ack overhead; plugin real workload is
   dominated by worker payload (plugin + libc called by plugin) and
   parent-side output materialization; pipe discard adds producer/pipe
   allocation and splice copy.
4. **DPL file vs DZC pipe difference:** Expected difference is visible in
   acquisition: DPL file uses serialized read→staging→pwrite copies
   (`fr_dist_read_claim` + `fr_dist_pwrite_full_ctx` each ~13–16% inclusive;
   `rep_movs` 25.6%) while DZC pipe attests splice and shows
   `fr_dist_transfer_pipe_chunk` 19.2% inclusive with `memcpy_orig` 6.1%,
   plus cat producer 15.2% and pipe page allocation/free; pipe discard is
   ~1.7× slower. In the real plugin workload, this acquisition difference is
   masked by plugin + parent-output work (profiles nearly identical).
5. **Worker/shard contrast:** DPL discard wall is flat from 2→4 shards
   (1651→1659 ms) and 14→28 workers (1659→1637 ms). More workers add large
   CPU/context-switch cost in claim/ack/poll and getenv paths (worker role
   32.1%→54.3%); shard reduction cuts scanners/indexers but wall stays flat.
   The profile distribution shifts toward worker overhead, not toward useful
   payload work.
6. **Hardware counters:** DPL discard: IPC 0.47–0.55, branch misses <0.7%,
   high cache-miss ratios (~37–50%), high kernel copy share → memory/copy/
   page-operation pressure, not branch or instruction execution. Plugin:
   IPC ~2.0–2.1 with ~232 B instructions → CPU instruction-bound in payload.
   Pipe discard: IPC 0.66, ~1.8× instructions of file discard, more kernel
   page/pipe work. Counts are multiplexed/scaled (enabled ~66% cycles, ~83%
   other selected events; `-d` worse); treat as approximate.
7. **Off-CPU evidence:** Not collectable unprivileged on this host; see §8.
   CPU profiles expose spin/syscall frames (rwsem, poll/eventfd) and direct
   timing split exposes parent-join serialization, but sleeping-wait time
   cannot be quantified here.
8. **Hot path vs limiter:** `rep_movs_alternative` is the widest symbol but
   is three distinct copy paths, not one target; fallow/rwsem contention is
   the best evidence-backed limiter candidate for discard. More workers are
   a large CPU consumer but not a wall-time limiter on discard. Plugin/profile
   CPU work is a real limiter in the map phase, while the canonical driver's
   parent join is a separate large serial consumer that does not help the
   C-engine attribution.

## 7. Ranked findings and recommended follow-ups

1. **F1 — Fallow `fallocate(PUNCH_HOLE)` inode-rwsem contention with pwrite
   (DPL file discard).**
   - Evidence: `dpl-discard-n4-w14`: `shmem_fallocate`/fallow inclusive
     12.9%; fallow `rwsem_spin_on_owner` 115 samples (8.8%); pwrite waits
     50 samples (3.8%) on the same inode rwsem; combined 13.4% of samples.
     n2w14 10.0%, n4w28 9.3%. Flat wall across shards/workers is consistent
     with a shared-resource serialization, though not proof alone.
   - Confidence: medium-high for contention existence (stack-exact);
     medium for end-to-end throughput impact (fake NUMA, no off-CPU,
     needs intervention).
   - Hypothesis: every `fallocate(PUNCH_HOLE)` takes the memfd inode write
     rwsem while concurrent `pwrite`/read operations need the same inode
     lock, even though the punched range is already consumed; spin/wait and
     serialization limit materialization throughput.
   - Smallest next experiment: on a bounded 10 GiB fixture, A/B DPL discard
     with fallow hole-punch temporarily disabled or coalesced into larger
     intervals (separate test build/WO) and compare wall, cycles,
     `rwsem_spin_on_owner` samples, and peak RSS; then verify memory bound
     and consumed-before-reclaim semantics. If wall does not improve,
     fallow contention is a CPU consumer, not the limiter.
   - Merit: **yes — separate WO** (experiment first, then any cadence/
     interval-punch change with reclamation invariant tests).
2. **F2 — Python-frontend worker claim/ack/poll and repeated `getenv()`
   overhead scales with workers.**
   - Evidence: w28 vs w14 discard adds 3.4 s task-clock (+34%), 122k context
     switches (+85%), cycles 37.1→48.1 B, worker role 32.1→54.3%; w28
     `fr_py_claim` inclusive 26.9%, `fr_py_claim_wait_poll` 21.7%,
     `native_queued_spin_lock_slowpath` 5.3% under
     `poll_freewait`/`eventfd_read`, `getenv` 45 samples (1.4%, in
     `fr_py_claim` 27 / `fr_py_ack_core` 11 /
     `fr_py_maybe_die_before_notify` 7); source confirms test-hook
     `getenv()` calls per claim/ack path. Wall unchanged on discard.
   - Confidence: high for CPU overhead; medium for throughput impact on
     other workloads (not observed on discard wall; could matter for high
     batch-rate/CPU contention).
   - Hypothesis: per-batch ctypes round trips, eventfd/poll wakeups, and
     uncached test-hook `getenv` calls waste CPU; reducing test-hook
     lookups and worker wake/spin overhead lowers CPU per batch and improves
     throughput when workers/payload are not the limiter.
   - Smallest next experiment: A/B with test-hook env lookups cached once at
     process init (or a measurement-only build) and a worker poll/backoff
     sweep on discard w14/w28 plus plugin w14/w28; measure wall, task-clock,
     context switches, and `getenv`/claim samples.
   - Merit: **yes — small separate WO** for env caching; worker-wait
     protocol needs a separate carefully proved WO.
3. **F3 — Real plugin benchmark is payload + parent-output-collection
   limited; engine attribution is small.**
   - Evidence: `fr_py_plugin_call` 79.4% inclusive; plugin 33.1% + libc
     44.8% self; engine self 1.6%; parent split diagnostic: map 1.760 s vs
     `bytes()+join` 1.147 s (39.4% of timed run) for file, 1.775 vs 1.106 s
     for pipe.
   - Confidence: high for sample/split attribution; high that the canonical
     driver's parent copy is a large serial cost.
   - Hypothesis: the canonical Python `map()` benchmark measures full output
     materialization in addition to forkrun engine work; worker plugin
     parsing/formatting (`find_field`, `memcmp`, `printf`, `strtoll`,
     `emit_light`) is the real CPU consumer in the map phase.
   - Smallest next experiment: measure map-only vs view/stream consumer vs
     `bytes()` copy on the same plugin cell; establish whether a production
     user needs bytes materialization or can consume memoryview/stream; if
     plugin speed matters, optimize plugin formatting/parsing as a separate
     payload WO (not forkrun engine).
   - Merit: **yes — benchmark/production-API clarification WO**; plugin
     changes only if the real plugin path is in scope.
4. **F4 — Default DPL read+pwrite does multiple full-corpus copies; profile
   supports a controlled transfer-mode comparison, not an automatic change.**
   - Evidence: n4w14 `rep_movs_alternative` 25.6% self: ingest read 9.8%
     (`fr_dist_read_claim`), pwrite 6.8% (`fr_dist_pwrite_full_ctx`),
     scanner pread 8.0% (`core_scanner_loop`); `kernel_init_pages` 4.7%
     (pwrite). DZC pipe discard shows splice still incurs kernel copy
     (`memcpy_orig` 6.1%, `iter_file_splice_write`).
   - Confidence: high for copy cost presence; low that a specific
     zero-copy variant is faster here (CFR fails to EXDEV on this
     host/filesystems and double-splice has been measured slower; existing
     G8 pread file cell is ~6610 MB/s, roughly comparable to default, while
     G8 zc file cells show host/condition-dependent outcomes).
   - Hypothesis: reducing ingest copy count (a working CFR/splice or
     pread-v1) could remove ~7–10% sample cost if transfer remains
     contiguous; but on this host CFR may fall back to serialized splice and
     lose more than it saves.
   - Smallest next experiment: controlled paired A/B of existing canonical
     DPL discard cells (`read_pwrite` vs `pread-v1` vs `zero-copy`) with
     perf stat/profile on a filesystem where CFR is verified working (rental
     or ext4/ZFS check); keep the separate DPL-vs-DZC comparison distinct
     from these three profiling WOs.
   - Merit: **yes — separate controlled benchmark WO**, no code change from
     this profile alone.
5. **F5 — DZC pipe discard pays producer/pipe page churn and splice copy.**
   - Evidence: cat producer 15.2% samples; pipe page allocation/free
     `kernel_init_pages` 72 samples from cat main + `__list_del...` 29;
     `memcpy_orig` 106 (6.1%) under `fr_dist_transfer_pipe_chunk`;
     `fr_dist_transfer_pipe_chunk` 19.2% inclusive; pipe discard 2.835 s vs
     file discard 1.659 s; real plugin pipe pays only 2.6% cat cost because
     plugin/parent dominate.
   - Confidence: medium-high; producer shape (`cat` from G8 `--pipe-input`)
     is part of the canonical benchmark and changes measured cost.
   - Hypothesis: for pipe discard, the `cat` producer copy and pipe buffer
     page allocation/free plus splice copy limit throughput more than DZC
     engine logic; if pipe workloads matter, reduce producer/buffer churn
     or evaluate transfer rung with the existing pipe matrix producer shape.
   - Smallest next experiment: profile the existing `run_pipe_dzc_matrix.py`
     producer shape (in-process feeder, 1 GiB) against the canonical G8
     `cat` pipe shape under identical DZC config to isolate producer cost;
     test splice/direct/splice rung only as a bounded experiment (existing
     measurement history says double-splice is faster here).
   - Merit: **yes — small profiling/measurement WO** if DZC pipe throughput
     is a target; no immediate code change.
6. **F6 — Scanner SIMD (`scan_batch_avx2`) + scanner pread is the largest
   actual forkrun C hotspot, but not the aggregate limiter.**
   - Evidence: discard `scan_batch_avx2` 4.5–5.6% self; scanner role
     12.9–18.2% (including pread copy); plugin scanner 4.7% inclusive,
     `scan_batch_avx2` 1.4%; n2 vs n4 discard wall flat despite halving
     scanner processes, so aggregate scanner CPU is not controlling wall.
   - Confidence: high for CPU attribution; low for throughput priority.
   - Hypothesis: scanner SIMD is already AVX2 and pread copies dominate its
     role; scanner mmap/in-place scanning might remove its copy (~8% CPU
     in discard) but would require careful fallow/hole-punch lifetime
     reasoning and is not justified until F1/F2/F4 are tested.
   - Smallest next experiment: only if F1/F4 show limiters elsewhere or
     scanner is hot in a real workload; compare scanner pread vs
     pread-aligned/mmap in a separate correctness-first WO.
   - Merit: **low priority / defer**.

### Rejected / deprioritized hypotheses

- **WO1/WO2/WO3 micro-optimizations (accounting atomics, known-size FAA,
  admission-window fast path):** engine self samples are only 6.6–8.7%
  discard / 1.6% plugin, and these functions do not appear as hot self
  symbols; the earlier admission-window measurement (<0.41% worst case) is
  consistent. No reason to revisit them as throughput levers.
- **Branch misprediction / instruction execution:** branch miss rates are
  <0.72%; plugin already reaches IPC ~2.1; no branch hotspot.
- **Python import/startup as a major cost:** parent role is 1.1% of discard
  samples; plugin parent CPUs are dominated by the end-of-run output join,
  not import.
- **Adding workers on discard:** w28 did not improve wall and added 34%
  task-clock / 85% context switches; not a lever.
- **File-versus-pipe difference on real plugin workload:** profiles and
  split timings are nearly identical; plugin + parent collection hide the
  acquisition difference. Do not attribute plugin-case throughput to DPL/DZC
  transfer choice.

## 8. Off-CPU / scheduler capability limits

Attempted unprivileged probes (no sysctl/permission changes):

- `perf sched record -o ... -- sleep 0.2` → `event syntax error:
  'sched:sched_switch' ... can't access trace events`; tracefs
  `/sys/kernel/tracing` is mode 0700 root, `/sys/kernel/debug/tracing`
  permission denied.
- `bpftrace --info` / `bpftrace -e 'BEGIN {...}'` → "currently only supports
  running as the root user".
- `bpf-offcputime` exists (`/usr/sbin/bpf-offcputime`) but loading BPF fails:
  `libbpf: kernel BTF is missing at '/sys/kernel/btf/vmlinux'` and
  `bpf_object__probe_loading(): -EPERM`.
- `kernel.perf_event_paranoid=1` permits process-scoped user+kernel CPU
  sampling (used here) but not reading root-only tracefs tracepoints.

**Least-privilege follow-up:** an operator-approved controlled session can
either (a) grant `CAP_PERFMON` / tracefs read access for a scoped
`perf sched` or `bpf-offcputime` capture, or (b) install a kernel with BTF
and run under approved BPF capabilities, or (c) run a separately approved
root trace; do not lower `perf_event_paranoid` to 0/-1 or run benchmark
workloads as root just for profiling. Until then, off-CPU sleep/wait
quantification remains a capability-limited gap.

## 9. Artifacts, reproducibility, and delivery

- Persistent raw artifacts (private, not uploaded/committed):
  `/home/anthony/forkrun-perf-artifacts/04c912de/` — **217 files, apparent
  total 267,850,961 bytes** including six `perf.data`, six `perf.script`,
  six `stacks.folded`, full `perf-report` text/logs, DPL reports, run logs,
  build log, `campaign-results.json`, `parent-join-split.json`, profiling
  `.so`. `artifacts-manifest.json` records every file's absolute path, size,
  and SHA-256.
- Committed under `dev/supervisor/WO-NATIVE-PERF-PROFILING/`:
  `README.md`, `cases.json`, `perf_harness.py`, `analyze_profiles.py`,
  `flamegraphs/<case>.cpu.svg` (6), `perf-reports/<case>.self.txt` and
  `.inclusive.top.txt`, `perf-stat/<case>.stat-{d,selected}.log`,
  `analysis-tables.md`, `results-summary.json`, `metadata.json`,
  `profiling-build.log`, `parent-join-split.json`, `artifacts-manifest.json`,
  and this report.
- Workload validation: all 84 command invocations passed; no excluded
  benchmark runs. All six flamegraphs contain resolved native forkrun symbols
  and descendant processes/threads (no `[unknown]` dominance); sample-count
  basis used as required. Perf script and SVGs were built with the supplied
  FlameGraph scripts unmodified.
- Source/branch: starting/integration commit
  `04c912ded9fbb6184e5acac4d1110b293c6a30aa`; branch
  `WO-NATIVE-PERF-PROFILING`; worktree clean after delivery commit.
  This branch is pushed to `origin/WO-NATIVE-PERF-PROFILING` and verified
  `HEAD == origin/WO-NATIVE-PERF-PROFILING`; it is **not merged** into the
  integration branch.
- Residual limitations: fake single-socket NUMA; no off-CPU trace; 5-run
  `perf stat` multiplexing; sample percentages not durations; canonical G8
  Python driver includes parent output copy; Bash embedded frontend not
  profiled (Python-locked canonical cells used); physical multi-socket
  validation remains a rental-hardware follow-up.
