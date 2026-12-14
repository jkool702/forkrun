# Rental report skeleton (fill from diag/analyze_runs.py output)

Generated analysis (tables + S10 scoring) is produced by:

```sh
python3 $G8/diag/analyze_runs.py \
  --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --diag diag.json \
  --runs results-rental/runs.jsonl results-rental-*/runs.jsonl \
  --audit placement-audit-*.json \
  --out ANALYSIS.md
```

Paste its output below verbatim; numbers are never hand-edited.
Sections not produced by the analyzer are filled by the operator.

## 1. Host truth (from diag.json, Tier-0 pack)

- Topology: <nodes, cpus/node, SMT pairs, cache/CCD map>
- VM or bare metal: <hypervisor evidence, steal time>
- Kernel confounders: numa_balancing=<>, THP=<>, governor=<>
- STREAM ceiling: single <> GB/s, parallel <> GB/s (payload)
- CFR rung on this filesystem: <from diag rung_probes + in-cell attestation>

## 2. Headline tables

<analyzer per-cell table>

## 3. S10 pre-registered criteria, scored as written

<analyzer S10-1..S10-7 output>

## 4. Deviations from protocol

<anything that differed from runbook/babysitter: skipped cells,
DEPENDENCY UNAVAILABLE, THP branch taken, manifest regenerated and
why, cells scored NOT SCORED and why>

## 5. What we now believe that we did not before

<the rental's actual findings, each tied to a cell id + analyzer line>
