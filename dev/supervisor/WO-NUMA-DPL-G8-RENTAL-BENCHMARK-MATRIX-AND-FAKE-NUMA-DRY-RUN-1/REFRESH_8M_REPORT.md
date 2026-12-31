# G8 baseline refresh — physical-Fallow 8 MiB default (2026-12-30/31)

Targeted refresh of the fake-NUMA i9 dry-run baseline after the Fallow
coalescing integration (`d647a0bd`, `d1cf70f9`) and the physical-Fallow
default change from 4 KiB to **8 MiB** (`a04e1097`), plus the DPL
claim-capacity/atomic fix (`8071a0f4`) and G8 protocol hardening.

The old `results-fulldry-*` directories are retained unchanged as the
pre-refresh historical baseline. New measurements are in
`results-refresh8m-{prod1,prod2,pipe}/`, with logs/tables/deltas in
`results-refresh8m-logs/`. All measurements ran at commit
`f7256b25e0c8a0c17a09753ffb31c33cd89bb576` with a clean worktree,
rebuilt Python substrate, and CI-built Bash loadables.

## Scope and method

- Host: i9-7940X, 14c/28t, single socket, `numa=fake=4`; THP
  `enabled=[always]` and `shmem_enabled=[always]`; kernel as in the
  original dry run.
- Runtime settings: `FORKRUN_FALLOW_QUANTUM` unset → **8 MiB default**;
  `FORKRUN_FALLOW_TELEMETRY` unset; `--thp-expected always`;
  `--cooldown-s 1`; seed `20261210`; fixtures reused (hashes verified,
  `xxh3_128`).
- Refreshed **169 of 171** affected multi-node production cells from
  `BENCHMARK_MANIFEST_FULLDRY.json`: all DPL + legacy multi-node cells,
  both Bash and Python, file input, including full DPL discard/plugin
  matrices, blind/ZC/pinonly/pread, cleanroom, worker-scaling, Q-sweep,
  synth, medium, and block-warm input-placement cells.
- Refreshed the full **42-cell pipe-input subset** (`--pipe-input`) in a
  separate outdir.
- Skipped:
  - 2 cold-cache block cells (`inputplace-pylocked-discard-dpl[-blind]-block-cold-n4-w28-q2M`):
    `drop_caches` is not writable here (same limitation as the original
    dry run; those old cold rows were already condition-invalid).
  - Unaffected/out-of-scope: 23 Stage0 cells (independent binary tree),
    27 UMA cells (nodes=1 uses logical ring_fallow, not physical
    fallow_phys), and 12 mlbench competitor/historical-ML cells
    (non-forkrun competitors unchanged; ML corpus pregen out of scope).
- Timing:
  - prod1 (161 cells, 1023 rows): 22:27:16–00:08:23 (101.1 min)
  - prod2 (8 W2-large cells, 56 rows): 00:08:23–00:31:36 (23.2 min)
  - pipe (42 cells, 274 rows): 00:31:36–01:06:18 (34.7 min)
  - Total detached driver wall: ~2h39m (started 22:16; the first
    attempt was killed by a 10-minute shell timeout after 13 cells and
    resumed from the runs.jsonl done-set with no data loss; detached
    driver log in `results-refresh8m-logs/driver.log`).
- Integrity: **1353 total rows / 931 measured rows, 0 integrity
  failures, 0 exit failures**; every refreshed cell has its exact
  manifest rep count. `analyze_runs.py` reports 0 placement-condition
  exclusions, 0 blind-attestation misses (refresh file analysis in
  `results-refresh8m-logs/ANALYZE_REFRESH8M_FILE.md`).

## Measured deltas (old dry-run file-input median → new)

`results-refresh8m-logs/REFRESH8M_DELTA.md` has every cell; summary of
the paired change (%):

| Group | cells | median Δ | p10..p90 | notes |
|---|---:|---:|---:|---|
| DPL (all file) | 127 | +0.04% | −2.6%..+20.0% | discard-heavy cells dominate upside |
| Legacy (all file) | 42 | −0.77% | −3.4%..+2.8% | roughly parity |
| — discard cells | 16 | **+18.5%** | +10.2%..+24.0% | DPL discard gains; Bash/Python, aware/blind/ZC |
| — plugin cells | 24 | −1.03% | −2.7%..+1.1% | parity/no material regression |
| — cleanroom | 5 | −3.02% | −6.4%..−1.9% | small observed slowdown; all integrity clean |
| — qsweep | 30 | +0.79% | −4.3%..+15.4% | DPL discard Q-sweep cells +11–20% |
| — wscale | 33 | +3.52% | −1.2%..+21.0% | DPL discard workers-sweep +12–24% |
| — prod W1/W2/W3/W4 | 48 | −0.79% | −4.7%..+1.2% | medium cells include startup/quant noise |
| — synth | 10 | −1.72% | −4.4%..+3.9% | one blind-compute outlier +13.9% |
| Pipe input (all) | 42 | +1.9% (DPL) / +3.9% (legacy) | — | pipe copy dominates; plugin +1.7%, synth +5.1% |

The large DPL discard gains are consistent with the Fallow WO's
primary result (~13% faster on 10 GiB n4/w14): the measured dry-run
cells move +10–25% (e.g. Python DPL discard n4/w14 6.44→7.69 GB/s,
+19.5%; Bash DPL discard n4/w14 5.19→6.43 GB/s, +24.0%). Pipeline
cells (plugin/yyjson/medium) are within noise/parity. Cleanroom cells
are modestly slower (−2..−6%) in this refresh; keep that as an
observation, not a new performance claim (fake-NUMA i9 only).

## n4/w28 refresh (including previously thin coverage)

The old baseline did have n4/w28 data, but mostly from the 3-rep
wscale/synth sweeps or cleanroom/scale cells; those cells were
re-measured here at the same sizes/conditions. Headline n4/w28 values
(old ref → new):

| Cell | old MB/s | new MB/s | Δ |
|---|---:|---:|---:|
| wscale-pylocked-discard-dpl-n4-w28 | 6227.6 | **7289.9** | +17.1% |
| wscale-pylocked-discard-dpl-blind-n4-w28 | 6309.2 | **7181.9** | +13.8% |
| wscale-pylocked-discard-dpl-zc-n4-w28 | 4914.7 | **6109.4** | +24.3% |
| wscale-pylocked-discard-dpl-blind-zc-n4-w28 | 5321.5 | **6441.9** | +21.1% |
| wscale-pylocked-discard-legacy-n4-w28 | 4138.2 | 4322.5 | +4.5% |
| wscale-pylocked-yyjson-dpl-n4-w28 | 1255.0 | 1299.2 | +3.5% |
| wscale-pylocked-yyjson-dpl-blind-n4-w28 | 1284.9 | 1269.7 | −1.2% |
| cleanroom-pylocked-ml-light-p2g-dpl-n4-w28 | 789.8 | 764.9 | −3.2% |
| cleanroom-pylocked-ml-medium-p2g-dpl-n4-w28 | 941.1 | 912.7 | −3.0% |
| cleanroom-pylocked-ml-medium-yyjson-p2g-dpl-n4-w28 | 1346.4 | 1260.6 | −6.4% |
| scale-bash-w1-large-dpl-n4-w28-q2M | 1202.6 | 1187.4 | −1.3% |
| scale-bash-w1-large-legacy-n4-w28 | 1230.0 | 1225.2 | −0.4% |
| discard-pylocked-w1-large-dpl-zc-n4-w28-q2M | 5135.7 | 6110.4 | +19.0% |
| discard-pylocked-w1-large-dpl-pinonly-n4-w28-q2M | 6381.7 | 7194.5 | +12.7% |
| discard-pylocked-w1-large-dpl-pread-n4-w28-q2M | 6609.9 | 7283.0 | +10.2% |

The full 55-cell file n4/w28 set is in `REFRESH8M_DELTA.md`; all
reps passed integrity. The n4/w28 Q-sweep cells all improved (+11–20%
for discard; yyjson within noise). Pipe n4/w28 synth cells were +0.7–6.3%
and plugin yyjson −1%..−1.2% (all in `REFRESH8M_RESULTS_TABLES.md`).

## Updated files

- **`fulldry_cell_rates.json`**:
  - Updated all 169 refreshed file-input medians (median of fresh
    measured file-only rows; no longer mixing pipe/duplicate outdir rows
    into a cell's rate).
  - Added 8 cells that were previously missing/fallback: pinonly/pread/zc
    discard/synth/yyjson entries.
  - Updated fallback entries where the old value was an exact refreshed
    representative (`discard|W1`, `dpl|W1`, `dpl|W2`, `dpl|W4`,
    `legacy|W1`, `legacy|W2`, `legacy|W4`, `plugin_cleanroom|ML-MEDIUM`,
    `plugin|ML-LIGHT`).
  - File now has 230 cell rates (3 non-forkrun competitor cells remain
    on fallback); `source` string records the 8 MiB refresh and commit.
- **`BENCHMARK_MANIFEST_FULLDRY.json`**: regenerated at
  `f7256b25` with `gen_manifest.py --rental --cores 28 --phys-nodes 4`;
  same 233 cells/sizes, only `source_commit` (and the generator's
  `dpl_nodes`/`legacy_nodes` rental metadata) changed.
- **`BENCHMARK_MANIFEST_RENTAL.json`**: intentionally **not regenerated
  on this host**. Its runtime-targeted fixture live set is ~130.3 GiB
  (vs 70.3 GiB in the old committed placeholder) because refreshed
  faster DPL rates plus the extended t20g/t40g bucket grid push more
  cells to larger buckets; that exceeds the dev host's 40% memory
  budget, and the runbook already requires regenerating this manifest
  on the rental box from diag topology. On the C7a (384 GiB class,
  40% ≈153 GiB) regenerate with `--runtime-target --rates
  fulldry_cell_rates.json --rate-scale <rental STREAM/47.23>`; if
  available memory is below ~325 GiB, the guard will refuse and
  suggest a lower `--target-s` (record the choice).
- New artifacts: `results-refresh8m-prod1/`, `results-refresh8m-prod2/`,
  `results-refresh8m-pipe/` (runs/summary/env/drivers/plugins, tmp
  scratch removed), and `results-refresh8m-logs/` (batch logs, driver
  log, refreshed results tables, delta table, summary JSON, analysis,
  and the processing/refresh scripts).

## Verification run

- `make -f Makefile.substrate python-substrate`: rebuilt cleanly from
  current source; worktree remained clean.
- Refresh integrity: 1353 rows total / 931 measured, 0 failures;
  all refreshed cells have exact expected rep counts; `analyze_runs.py`
  shows 0 placement-condition exclusions and 0 blind-attestation
  misses for refreshed cells.
- Resilience smoke at current HEAD (logs in `results-refresh8m-logs/`):
  `test_resilience_headline` 1/1 OK (`max_recovery_gap=0.167s`),
  `test_resilience_mtbf` 3/3 OK, `test_dpl_frontend_parity` 8/8 OK,
  `test_numa_recovery` 8/8 OK, `test_dpl_zero_copy` 6/6 OK,
  `test_dpl_numa_blind` 5/5 OK, `soak_exactness --iterations 300`
  300/300 exact (0 fails).
- `diag/run_protocol_tests.sh`: run after doc/manifest edits (see
  `results-refresh8m-logs/protocol_tests.log`).

## Residual notes / not refreshed

- `FORKRUN_FALLOW_QUANTUM` is still not recorded/pinned by
  `run_g8_benchmarks.py`/`env.json`; this refresh ran with it unset
  (default 8 MiB). Before the rental, ensure it is unset (or record any
  deliberate override in STATUS/env) and decide whether a per-cell
  quantum sweep is wanted on physical hardware; the current matrix only
  exercises the 8 MiB default.
- The two cold-cache block cells were not refreshed (cache drop
  unavailable locally); they remain excluded as before.
- Stage0/UMA/non-forkrun competitor cells were not re-measured; their old
  rows are retained as valid unaffected baseline (Stage0 independent
  binary; UMA logical fallow unchanged; competitors unrelated).
- No physical multi-socket NUMA validation was performed; the 8 MiB
  default remains provisional pending the rental.
