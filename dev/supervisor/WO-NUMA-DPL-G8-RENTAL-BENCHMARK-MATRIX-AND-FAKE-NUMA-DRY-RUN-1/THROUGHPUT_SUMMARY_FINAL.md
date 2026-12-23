# Throughput summary — final code (2026-12-23)

Medians, MB/s. File: clean-box dress2+large runs. Pipe: final-code
dress4 run (double-splice-led ZC + windowed indexing). Full
per-cell tables: `THROUGHPUT_TABLE_POSTR5CLEAN.md` (file) and
`results-m1-postr5pipefinal/runs.jsonl` (pipe).

| Shape | File | Pipe | Pipe/File |
|---|---:|---:|---:|
| Discard ceiling — bash, medium DPL | 1240 | 1007 | 0.81 |
| Discard ceiling — bash, large DPL | 5451 | 3185 | 0.58 |
| Discard ceiling — bash, large legacy | 4097 | 3138 | 0.77 |
| Discard ceiling — bash, large UMA | 3554 | 3441 | 0.97 |
| Discard ceiling — pylocked, medium DPL | 3736 | 2465 | 0.66 |
| Discard ceiling — pylocked, large DPL | 6292 | 3451 | 0.55 |
| Discard ceiling — pylocked, large ZC | 5075 | 3827 | 0.75 |
| Discard ceiling — pylocked, large blind DPL | 6303 | 3542 | 0.56 |
| Plugin C — ml-light p2g DPL | 755 | 733 | 0.97 |
| Plugin C — ml-light p2g ZC | 742 | 735 | 0.99 |
| Plugin C — ml-medium p2g DPL | 826 | 839 | 1.02 |
| Plugin C — ml-heavy p2g DPL | 899 | 896 | 1.00 |
| Plugin C — yyjson p2g DPL | 1204 | 1168 | 0.97 |
| Plugin C — yyjson p2g ZC | 1242 | 1114 | 0.90 |
| Native py — prod W1 (upper) med DPL | 727 | 765 | 1.05 |
| Native py — prod W1 large DPL | (trimmed) | 783 | — |
| Native py — prod W2 (json) med DPL | 285 | 285 | 1.00 |
| Native bash — prod W1 med DPL | 297 | 290 | 0.98 |
| Cleanroom plugin — ml-light p2g DPL | 793 | 794 | 1.00 |

## Mode ratios (paired twins, final code)

| Comparison | Medium | p2g | Large |
|---|---:|---:|---:|
| Pipe: ZC / plain DPL | 1.095 | 1.008 | 1.103 |
| File: ZC / plain DPL | 0.889 | 0.991 | 0.840 |
| Pipe: aware / blind | — | — | 0.989 (all sizes, 47 pairs) |
| File: aware / blind | 0.992 (39 pairs, clean run) | | |

## Headline resilience (515 MB stream, 6 mid-stream SIGKILLs)

| Run | MB/s |
|---|---:|
| Forkrun clean | 732–750 |
| Forkrun under repeated kills | 393–446 |
| ProcessPool clean (no recovery capability) | 485–525 |

Byte-exact under kills; max recovery gap 14–64 ms (~100 ms fixed
cost per kill, amortizing at scale).
