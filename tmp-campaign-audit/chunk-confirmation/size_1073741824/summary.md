# Prefault pipeline campaign (fake-NUMA / dev workstation)

NOT physical-NUMA evidence; NOT production; no improvement threshold.

## continuous schedule=continuous reps=5
- **uma_direct**: median_e2e_Bps=1550197605.2  median_overlap_summed_ns=0  median_prepared_ratio=0.0000  valid=10/10
- **lazy**: median_e2e_Bps=1757132049.5  median_overlap_summed_ns=0  median_prepared_ratio=0.0000  valid=10/10
- **serial_madvise**: median_e2e_Bps=1860138586.3  median_overlap_summed_ns=0  median_prepared_ratio=1.0000  valid=10/10
- **pipeline_madvise**: median_e2e_Bps=2328246096.6  median_overlap_summed_ns=71344744  median_prepared_ratio=1.0000  valid=10/10
