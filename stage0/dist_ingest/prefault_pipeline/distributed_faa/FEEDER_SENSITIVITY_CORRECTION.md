# WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-FEEDER-SENSITIVITY-CORRECTION-1

## Changed-file list
- `stage0/dist_ingest/prefault_pipeline/distributed_faa/benchmarks/distributed_faa_bench.py` (modified)
- `stage0/dist_ingest/prefault_pipeline/distributed_faa/tests/test_feeder_sensitivity.py` (added)
- this closeout (added)

## Hashes (sha256)
- `benchmarks/distributed_faa_bench.py` `64ccd471073179c5c17b2ef5c03ea1b6cd49300335b2247dfe86481d5e425d5f`
- `tests/test_feeder_sensitivity.py` `4dca665b967f38455e045d767c0770ef095afe0d2c1189751088bd2b6c2eeb58`
- `distributed_faa.c` UNCHANGED `21109a265413d317f2d8835d82eeacb2c7171c52ed77850b0f60cdbb11e143c7`

## Preserved (byte-identical)
- `stage0/dist_ingest/prefault_pipeline/prefault_pipeline.c` `04d568fce84d76c929b9478abe2605818d0892ec`
- `stage0/dist_ingest/prefault_pipeline/benchmarks/prefault_bench.py` `39020d35678e70793f85d4e2e00e8c088e278256`
- `distributed_faa.c`, production/frozen files, primary + full-integrity campaign definitions. No production integration, no merge, no physical rental, no Gate 1.

## Corrections
1. `run_baseline_cell()` passes cell's actual `continuous_chunk_size` via `--continuous-chunk-size`.
2. baseline run records report actual feeder chunk size used (`continuous_chunk_size`, passed through unchanged).
3. validation requires reported feeder chunk size == requested cell value; rejects missing/mismatched metadata; **no inference from missing counters**; **no substitution** for absent producer measurements; preserves exact requested==received==materialized==published==consumed + `broken_pipe_count==0` + `total_bytes==requested`.
4. same hardening applied to distributed `new_run_valid`; my feeder emits `continuous_chunk_size`; distributed + baseline agree on requested producer write granularity.

## Tests
`tests/test_feeder_sensitivity.py` (13): baseline 256K uses 256K writes; baseline 4M sensitivity uses 4M writes; mismatched/missing feeder-size invalidates; missing broken-pipe counter invalidates; missing `total_bytes` not substituted; broken-pipe invalidates; short input invalidates; distributed matching/missing chunk size; real `run_baseline_cell` 256K + 4M; distributed/baseline agreement.
Full suite **77/77**. 50/50 local matrix. ASan/UBSan/LSan + TSan re-checked (C source unchanged).

## Proof baseline driver received + executed requested 4 MiB feeder
```
CMD: python3 prefault_bench.py ... --continuous-chunk-size 4194304 ... --schedules continuous ...
continuous_chunk_size=4194304
num_chunks=1 total_bytes=4194304 broken_pipe_count=0
total_received=4194304 total_consumed=4194304
baseline_run_valid(...requested_chunk_size=4194304)=True
raw artifacts preserved (campaign.json + run_*.json + .feeder.json + .stderr.log + summary.md)
```
## Exact commands run
- `python3 -m unittest discover -s tests -p "test_feeder_sensitivity.py"` → 13 OK
- `python3 -m unittest discover -s tests -p "test_*.py"` → 77 OK
- `distributed_faa_bench.py --profile local-smoke ...` → 50/50
- `prefault_bench.py ... --continuous-chunk-size 4194304 ...` (via `run_baseline_cell`, abs paths) → `continuous_chunk_size=4194304 num_chunks=1`, valid
