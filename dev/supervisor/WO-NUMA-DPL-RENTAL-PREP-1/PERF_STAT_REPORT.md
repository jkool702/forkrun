# Perf-stat diagnostic report — G8 C7a rental

Diagnostic CPU-counter/core-utilization study on the AWS C7a.metal-48xl (2 physical NUMA nodes / 192 logical CPUs, NPS1-class, THP=always, `FORKRUN_FALLOW_QUANTUM` unset → 8 MiB default). All numbers below are script-computed from the committed `results-rental-perf-stat*` and `results-rental-instrumented-w4` artifacts; profile/counter timings are diagnostic and never headline throughput.

## Method

- `perf stat` events: `cycles,instructions,cache-misses,cache-references,context-switches,cpu-migrations,page-faults` via `diag/perf_wrap.sh`; counter wrapper adds negligible work; run in measurement gaps only.
- Core utilization = (`seconds user` + `seconds sys`) / `seconds time elapsed`, and % of 192 logical CPUs. `perf stat` counts the driver process and its worker descendants.
- Rows with `perf stat` on plugin workloads include the driver's post-map result join/output write in `elapsed`; the G8 timed `G8_MAP_NS` is captured where available. The W4 supplemental w192 cell wrote output to `/dev/null` to avoid a 10 GiB tmpfs echo inside the counter window.

## flamegraph-4-workloads

| workload | rep | elapsed s | G8_MAP s | forkrun.map s | CPU-s (user+sys) | avg busy cores | % of 192 | idle | IPC | eff GHz | input MB/s | user share |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| discard-dpl-aware | m0 | 7.552 | — | — | 238.8 | 31.62 | 16.5% | 83.5% | — | — | — | 7.3% |
| discard-dpl-aware | m1 | 7.594 | — | — | 240.0 | 31.60 | 16.5% | 83.5% | — | — | — | 7.2% |
| discard-dpl-blind | m0 | 9.281 | — | — | 298.8 | 32.20 | 16.8% | 83.2% | — | — | — | 6.4% |
| discard-dpl-blind | m1 | 9.763 | — | — | 311.0 | 31.86 | 16.6% | 83.4% | — | — | — | 6.1% |
| discard-legacy | m0 | 6.387 | — | — | 367.2 | 57.48 | 29.9% | 70.1% | — | — | — | 3.7% |
| discard-legacy | m1 | 6.523 | — | — | 373.0 | 57.18 | 29.8% | 70.2% | — | — | — | 3.8% |
| yyjson-dpl-aware | m0 | 2.781 | — | — | 30.4 | 10.95 | 5.7% | 94.3% | — | — | — | 58.0% |
| yyjson-dpl-aware | m1 | 2.775 | — | — | 28.7 | 10.34 | 5.4% | 94.6% | — | — | — | 57.8% |

Perf event medians (measured reps):

| workload | cycles | instructions | IPC | cache-miss % | ctx switches | page faults |
|---|---:|---:|---:|---:|---:|---:|
| discard-dpl-aware | 856.0e9 | 172.4e9 | 0.20 | 7.0% | 713k | 129k |
| discard-dpl-blind | 1106.2e9 | 194.3e9 | 0.18 | 6.9% | 733k | 135k |
| discard-legacy | 1343.1e9 | 143.5e9 | 0.11 | 7.3% | 651k | 140k |
| yyjson-dpl-aware | 99.1e9 | 216.3e9 | 2.18 | 4.5% | 56k | 711k |

## heavy-json-tokenization

| workload | rep | elapsed s | G8_MAP s | forkrun.map s | CPU-s (user+sys) | avg busy cores | % of 192 | idle | IPC | eff GHz | input MB/s | user share |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| heavy-json-w14 | m0 | 4.073 | — | — | 46.6 | 11.45 | 6.0% | 94.0% | 2.52 | 3.63 | 1054.4 | 89.4% |
| heavy-json-w14 | m1 | 4.074 | — | — | 46.7 | 11.46 | 6.0% | 94.0% | 2.52 | 3.63 | 1054.1 | 89.4% |
| heavy-json-w192-t20g | m0 | 7.658 | — | — | 268.7 | 35.09 | 18.3% | 81.7% | 2.25 | 3.56 | 2804.3 | 79.9% |
| heavy-json-w192-t20g | m1 | 7.583 | — | — | 267.6 | 35.29 | 18.4% | 81.6% | 2.25 | 3.56 | 2831.9 | 80.4% |

Perf event medians (measured reps):

| workload | cycles | instructions | IPC | cache-miss % | ctx switches | page faults |
|---|---:|---:|---:|---:|---:|---:|
| heavy-json-w14 | 169.4e9 | 426.3e9 | 2.52 | 3.5% | 174k | 274k |
| heavy-json-w192-t20g | 953.8e9 | 2146.0e9 | 2.25 | 5.0% | 321k | 1442k |

## w4-cpu-burn

| workload | rep | elapsed s | G8_MAP s | forkrun.map s | CPU-s (user+sys) | avg busy cores | % of 192 | idle | IPC | eff GHz | input MB/s | user share |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| w4-burn-w14-py-t512m | m0 | 2.621 | 2.564 | 2.219 | 29.2 | 11.15 | 5.8% | 94.2% | 4.71 | 3.64 | 204.9 | 94.9% |
| w4-burn-w14-py-t512m | m1 | 2.667 | 2.610 | 2.277 | 29.0 | 10.88 | 5.7% | 94.3% | 4.74 | 3.64 | 201.3 | 94.9% |
| w4-burn-w192-t10g | m0 | 16.733 | 15.985 | 5.458 | 819.8 | 48.99 | 25.5% | 74.5% | 4.42 | 2.76 | 641.7 | 96.9% |
| w4-burn-w192-t10g | m1 | 11.893 | 11.761 | 5.504 | 816.5 | 68.66 | 35.8% | 64.2% | 4.43 | 2.76 | 902.8 | 97.5% |

Harness collect/join decomposition (G8_MAP_NS = forkrun.map + `bytes()+join`; join CPU-seconds approximated as 1 core × join wall):

| workload | rep | forkrun.map s | join/bytes s | total CPU-s | est map-phase busy cores | est map-phase % of 192 |
|---|---:|---:|---:|---:|---:|---:|
| w4-burn-w14-py-t512m | m0 | 2.219 | 0.344 | 29.2 | 13.0 | 6.8% |
| w4-burn-w14-py-t512m | m1 | 2.277 | 0.333 | 29.0 | 12.6 | 6.6% |
| w4-burn-w192-t10g | m0 | 5.458 | 10.527 | 819.8 | 148.3 | 77.2% |
| w4-burn-w192-t10g | m1 | 5.504 | 6.256 | 816.5 | 147.2 | 76.7% |

Perf event medians (measured reps):

| workload | cycles | instructions | IPC | cache-miss % | ctx switches | page faults |
|---|---:|---:|---:|---:|---:|---:|
| w4-burn-w14-py-t512m | 106.0e9 | 500.8e9 | 4.73 | 4.5% | 95k | 166k |
| w4-burn-w192-t10g | 2260.4e9 | 10011.3e9 | 4.43 | 6.0% | 429k | 4228k |

## Instrumented W4 w192 run (forkrun decision trace)

Run: cell `supp-w4-burn-dpl-n8-w192-t10g`, rc=0, wall=11.5961 s, G8_MAP_NS=11.4673 s, input_bytes=10737418240, Q=2097152.

### Worker-count / topology decisions

- `resolve_workers_call`: `{"args": ["192"], "kind": "resolve_workers_call", "kwargs": {}}`
- `resolve_workers_ret`: `{"kind": "resolve_workers_ret", "result": "192"}`
- `resolve_workers_numa_call`: `{"args": ["192", "8"], "kind": "resolve_workers_numa_call", "kwargs": {}}`
- `resolve_workers_numa_ret`: `{"kind": "resolve_workers_numa_ret", "result": "192"}`
- `build_numa_map_call`: `{"args": ["'@8'"], "kind": "build_numa_map_call", "kwargs": {}}`
- `build_numa_map_call`: `{"args": ["'@8'"], "kind": "build_numa_map_call", "kwargs": {}}`
- `build_numa_map_ret`: `{"kind": "build_numa_map_ret", "result": "('0,1,0,1,0,1,0,1', 8, [[0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95], [96, 97, 98, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 149, 150, 151, 152, 153, 154, 155, 156, 157, 158, 159, 160, 161, 162, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172, 173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191], [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,"}`
- `build_numa_map_ret`: `{"kind": "build_numa_map_ret", "result": "('0,1,0,1,0,1,0,1', 8, [[0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95], [96, 97, 98, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 149, 150, 151, 152, 153, 154, 155, 156, 157, 158, 159, 160, 161, 162, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172, 173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191], [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,"}`
- `distribute_workers_call`: `{"args": ["192", "8"], "kind": "distribute_workers_call", "kwargs": {}}`
- `distribute_workers_ret`: `{"kind": "distribute_workers_ret", "result": "[(0, 24), (1, 24), (2, 24), (3, 24), (4, 24), (5, 24), (6, 24), (7, 24)]"}`
- `wid_to_node_call`: `{"args": ["192", "8"], "kind": "wid_to_node_call", "kwargs": {}}`
- `wid_to_node_ret`: `{"kind": "wid_to_node_ret", "result": "[0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7]"}`
- `dpl_cfg_call`: `{"args": ["{'nodes': '@8', 'workers': 192, 'dpl': True, 'dpl_nodes': '', 'dpl_q': '2097152', 'dpl_numa_blind': False, 'dpl_zero_copy': False, 'dpl_pread_only': False, 'order': 'index'}", "8"], "kind": "dpl_cfg_call", "kwargs": {}}`
- `dpl_cfg_ret`: `{"kind": "dpl_cfg_ret", "result": "{'nodes': '', 'q': 2097152, 'blind': False, 'zero_copy': False, 'pread_only': False}"}`
- `gate_constants`: `{"GATE_BATCHES_PER_WORKER": 4, "GATE_MIN_BATCHES": 4, "GATE_POLL_MAX_S": 0.004, "GATE_POLL_MIN_S": 0.0005, "GATE_SUPERVISE_EVERY": 10, "GATE_WAIT_FULL_S": 0.05, "STALL_FORK_AFTER": 0.0, "dpl_env": null, "fallow_quantum_env": null, "fallow_telemetry_env": null, "kind": "gate_constants"}`
- `forkrun_map_enter`: `{"kind": "forkrun_map_enter", "kwargs": {"collect": null, "dpl": true, "dpl_nodes": "", "dpl_numa_blind": false, "dpl_pread_only": false, "dpl_q": "2097152", "dpl_zero_copy": false, "mode": null, "nodes": "@8", "orchestrator": null, "order": "index", "workers": 192}, "payload_repr": "<function _burn at 0x7e0bdebac1a0>", "source": "/dev/shm/g8-bench-inputs/W2-t10g.bin"}`
- `forkrun_map_return`: `{"elapsed_s": 5.452945, "kind": "forkrun_map_return", "result_len": 20767, "result_type": "list"}`
- `fork_workers_for_node`: 8 calls, nodes [0, 1, 2, 3, 4, 5, 6, 7], need per node [24, 24, 24, 24, 24, 24, 24, 24]

### Worker forks

- workers spawned: **192**; per node: {0: 24, 1: 24, 2: 24, 3: 24, 4: 24, 5: 24, 6: 24, 7: 24}
- first spawn at **16.4 ms**, last spawn at **185.8 ms** after `forkrun.map()` entry; fork time total 137.6 ms, median 0.693 ms, max 1.123 ms
- spawn_summary: `{"by_node": {"0": 24, "1": 24, "2": 24, "3": 24, "4": 24, "5": 24, "6": 24, "7": 24}, "first_spawn_ms": 16.41, "last_spawn_ms": 185.829, "max_fork_ms": 1.123, "n_spawns": 192, "total_fork_ms": 137.55}`

### Worker batch sizes (first 3 batches per worker process)

- batch_seen records: 576 across 192 worker pids
- byte_length distribution: {32768: 51, 65536: 21, 524288: 504}
- line_count distribution: {256: 51, 512: 21, 4096: 504}
- sample record: `{"batch_index": 1, "byte_length": 32768, "kind": "batch_seen", "line_count": 256, "offset": 8421376, "pid": 154417, "t_rel": 0.046057, "t_wall": 1798920034.251161, "worker_pid": 154417}`

### DPL report summary

| field | value |
|---|---|
| mode | distributed-pwrite-lazy |
| executor_count | 8 |
| num_nodes | 8 |
| Q | 2097152 |
| total_claims | 5120 |
| total_acquired | 10737418240 |
| total_materialized | 10737418240 |
| failed | 0 |
| placement_mode | numa-aware |
| placement_degraded | False |
| transfer | read_pwrite |
| zero_copy | False |
| zc_fallbacks | 0 |
| max_read_ahead_claims | 72 |

| node | started | claims | bytes_acquired | input_ns | materialize_ns |
|---:|---:|---:|---:|---:|---:|
| 0 | 1 | 742 | 1556086784 | 242264025 | 307625764 |
| 1 | 1 | 701 | 1470103552 | 285473735 | 315068270 |
| 2 | 1 | 68 | 142606336 | 14583286 | 10770726 |
| 3 | 1 | 720 | 1509949440 | 267651321 | 355810210 |
| 4 | 1 | 742 | 1556086784 | 251611690 | 325047455 |
| 5 | 1 | 702 | 1472200704 | 256026405 | 326027939 |
| 6 | 1 | 741 | 1553989632 | 243222585 | 319046412 |
| 7 | 1 | 704 | 1476395008 | 260785517 | 339819102 |

## Supplemental compact-summary W4 diagnostic (external-review follow-up)

Same W4 per-line compute as the heavy run, but worker payload returns a compact `records:bytes:hash` summary instead of echoing the 10 GiB input; explicit phase boundaries and `task-clock` in perf stat. Output collection is therefore tiny and map-phase utilization is measured directly.

| phase | seconds |
|---|---:|
| forkrun.map() | 4.647061 |
| result materialization (`b"".join(out)`) | 0.001673 |
| sink write (/dev/null) | 6.8e-05 |

- rc=0, exactness_ok=True (records=83886080 vs expected 83886080; bytes=10737418240 vs expected 10737418240; blobs=21226)
- perf: elapsed=4.71399921 s, user=836.504042 s, sys=9.827824 s, IPC=4.61, busy cores whole-process=179.54 (93.5% of 192), map-phase est=182.12 (94.9% of 192), map input throughput=2310.6 MB/s

## External-review follow-ups and shard-imbalance analysis

- **Harness double copy:** the G8 Python driver builds output with `b"".join(bytes(_x) for _x in _out)`, which copies every result once into `bytes` and again into the joined buffer. Verified on this box's Python 3.14 that `b"".join(memoryviews)` works directly (`b'abcd'` test), so the `bytes(_x)` copy can be removed for future harness runs. Official protocol machinery was NOT edited mid-campaign; the full-output collection path is kept as its own legitimate cost.
- **Compact-summary saturation:** with the 10 GiB echo replaced by a tiny summary, W4 w192 reaches ~179.5–182 busy cores (93.5–94.9% of 192 physical CPUs), IPC 4.61, ~2.31 GB/s input throughput, with exact coverage of all 83,886,080 records and 10,737,418,240 bytes. The earlier ~77% map-phase estimate was therefore a lower bound: even inside `forkrun.map()`, echoing/allocating the 10 GiB output costs additional worker/parent memory work.
- **Shard-imbalance investigation (code facts + data):** Python workers claim only from their own logical shard: `do_lockfree_claim` uses `local_state = &state[my_numa_node]` and a per-node escrow pipe; there is no cross-shard work stealing. DPL ingest runs `num_nodes=8` executor threads which dynamically acquire global chunks via FAA and assign `target_node = own logical node` (M1), publishing into that node's queue; `fr_dist_publish_locked` is single-flight so one thread can spend its time as the publisher walker rather than acquiring claims. DPL reports intermittently show one logical node acquiring ~1/10th the claims of its peers (e.g. W4 w192 63–68 claims vs ~700–745; 81/122 core-02 DPL reports had min/max claim ratio <0.25; spot n2 node0 2,093 vs node1 18,387). A starved shard's 24 workers cannot take work from the other shards, capping utilization near 168/192 = 87.5% while it lasts. In the compact-summary run 182.1 busy cores were observed (>168), so that run was not shard-starved. Fix direction (not applied mid-campaign): fair target-node assignment independent of claiming thread, or cross-shard stealing/fallback.
- **Future methodology:** preserve three timings independently (forkrun.map wall, output materialization, sink write); add a summary-output mode plus an integrity check for CPU-saturation tests and keep full-output tests separate; use `perf stat` control FIFO/task-clock for phase-scoped counters; add static 192-way partitioning / GNU Parallel / xargs -P baselines on identical W4/heavy-JSON work without giant output joins before claiming a scheduler advantage.

## Key findings (computed)

- Flamegraph workloads: discard-dpl-aware avg busy cores 31.6 (16.5% of 192); discard-dpl-blind avg busy cores 32.0 (16.7% of 192); discard-legacy avg busy cores 57.3 (29.9% of 192); yyjson-dpl-aware avg busy cores 10.6 (5.5% of 192)
- Heavy JSON tokenization: heavy-json-w14 busy cores 11.5 (6.0%), IPC 2.52; heavy-json-w192-t20g busy cores 35.2 (18.3%), IPC 2.25
- W4 CPU burn: w4-burn-w14-py-t512m busy cores 11.0 (5.7%); w4-burn-w192-t10g busy cores 58.8 (30.6%)
- Compact-summary W4 w192 (no giant output): map=4.647061 s, join=0.001673 s, busy cores=179.5 (93.5% of 192), exactness_ok=True
- W4 estimated **map-phase** busy cores (excluding single-threaded `bytes()+join` collection): w4-burn-w14-py-t512m: 12.8 (6.7% of 192); w4-burn-w192-t10g: 147.7 (76.9% of 192)
- Key mechanism: the G8 Python driver timed region (`G8_MAP_NS`) includes `_data = b"".join(bytes(_x) for _x in _out)`, which copies every output record twice and joins them single-threaded. For verbose outputs (W4 echoes its whole 10 GiB input; ML plugin outputs several GiB) this collection step dominates wall time and depresses whole-process CPU utilization; during `forkrun.map()` itself W4 w192 drives ~3/4 of the box busy. Worker config is not clamped: 192 requested = 192 effective, 24 per logical node, all 192 forked within ~200 ms; worker batches are 512 KiB (4096 lines) for most claims (Q=2 MiB is the DPL claim granularity, subdivided for Python workers).
- Interpretations and constraints are discussed in STATUS.md; profile/counter numbers are diagnostic only and are not used as headline throughput.

