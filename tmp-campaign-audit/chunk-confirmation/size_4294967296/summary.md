# Prefault pipeline campaign (fake-NUMA / dev workstation)

NOT physical-NUMA evidence; NOT production; no improvement threshold.

## continuous schedule=continuous reps=5
- **uma_direct**: median_e2e_Bps=1595682139.8  median_overlap_summed_ns=0  median_prepared_ratio=0.0000  valid=10/10
- **lazy**: median_e2e_Bps=1756506400.4  median_overlap_summed_ns=0  median_prepared_ratio=0.0000  valid=10/10
- **serial_madvise**: median_e2e_Bps=1843335278.0  median_overlap_summed_ns=0  median_prepared_ratio=1.0000  valid=10/10
- **pipeline_madvise**: median_e2e_Bps=2272745450.0  median_overlap_summed_ns=298262342  median_prepared_ratio=1.0000  valid=10/10
