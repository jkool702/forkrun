# G7B — Production metadata-ring wrap-around

**Disposition: [G7B PASS]**

## Source audit (derived values)

- `META_RING_SIZE=4096`, `META_RING_MASK=4095` (forkrun_ring.c:1578).
  `meta_ring[4096]` (global, major-indexed, `major & MASK`);
  per-node `chunk_queue[4096]` (queue-indexed by cumulative per-node
  head/tail u64, masked at access). Same size, different recycling:
  queue slots recycle when tail passes them (scanner claim), meta slots
  recycle only under the F-NUMA1 window guarantee (publish frontier
  < oldest+2048 over unfinished nodes; INVARIANTS §17).
- DPL majors are absolute claim indices (attach seeds at P); EOF
  sentinel is a meta entry at major=total_claims. G1 reconcile is
  wrap-safe: heads are cumulative u64, terminal major H−1 read at
  `(H−1)&MASK` (standalone H=5000 synthetic existed; production was
  the gap).

## Test

12000 claims (49,152,000 B @ Q=4096) = majors 0..11999, 2.93 ring
traversals; slot reuse triples (m, m+4096, m+8192) = 3808/3808 possible.
F-hold episode (scanner-0 progress held; verified F block at major 2048,
Qn<4, oldest=0, /proc-verified poll block) = window pressure with a
deliberately slowed downstream; Python cells also sleep 20 ms/payload
batch (slow workers). Kill-after-wrap: SIGSTOP at trace-observed
frontier ≥4800, exact frontier recorded, SIGKILL, one production
attach, replacement crosses the 8192 wrap. (An earlier fast-poll kill
variant raced to completion in Python — frontier outran the poll;
the STOP-frozen variant is deterministic and is what passed.)

## Results (all byte-exact, EOF_PUBLISH=1, unions complete)

| Cell | F block | Kill frontier (stop) | Gen1 majors | Gen2 majors | Max q_idx/node | rc |
|---|---|---|---|---|---|---|
| Bash stock (g7b-bash2) | seq1175-type, verified | 5025 | 0..5025 (5026) | 5026..11999 (6974) | 6312 / 5686-class | 0 |
| Python locked (g7b-pylocked3) | verified 2048 | 4800 | 0..4800 (4801) | 4801..11999 (7199) | 5265 / 6733-class | 0 |
| Python stream (g7b-pystream1) | verified 2048 | 4800 | 4801 | 7199 | 6292 / 5706 | 0 |

Bash handler frontier at reap (first bash run, kill at 11537 by race):
`heads=0:6178,1:5359 queue_items=11537 sentinel=0` — attach derivation
across wrap verified there too; deterministic cells above supersede it.
No stale/duplicate/missing claims (union-complete + byte-exact +
accounting: total_acquired==materialized==49,152,000 in Bash report).
Queue slot reuse: per-target max q_idx > 4096 in every cell.
Meta slot reuse: HEAD_PUBLISH majors at m/m+4096/m+8192 all present
(3808 triples) with correct downstream data — no premature overwrite
observed (output byte-exact under window pressure).

## Coverage notes / limitations

- Evidence runs use the g6 test build (observer trace + F interlock);
  production-artifact fresh 12000-claim runs are covered in G7D matrix
  (large input) on synced production artifacts after G7C.
- Bash slowed consumer = F-hold episode (scanner progress held) —
  no payload sleep (printf payload); Python adds per-batch sleep.
- No protected production files modified for G7B.
