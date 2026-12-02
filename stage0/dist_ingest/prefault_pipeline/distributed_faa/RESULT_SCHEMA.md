# Result schema — distributed_faa (schema `distributed-faa/1`)

Per-run JSON emitted by `distributed_faa --json-out` (+ per-run artifacts).
**Full ordered accounting; reserved/prepared separate; invalid evidence
preserved; fake-NUMA != physical.**

## Identity / config
`schema`, `mode`, `dest_method` (pwrite|mmap), `prep`
(lazy|serial_madvise|pipeline_madvise), `rc`, `failed`, `failed_errno`,
`fail_msg`, `cleanup_errno`, `cleanup_msg`, `claim_size`, `Q`, `slot_capacity`,
`slots_per_node`, `ring_capacity_per_node` (4MiB), `num_nodes`, `num_slots`,
`total_reserved_capacity`, `map_len`, `map_base_alignment`, `page_size`,
`memfd`, `nodes[]` (sparse ids), `numa_policy_mode_set`, `numa_policy_default`.

## Topology + policy (per claimer + per prep helper)
`faa_claimers`, `faa_claimers_created`, `prep_helpers`, `prep_helpers_created`,
`original_permitted_cpu_count`, `original_permitted_mask_hex`.
`per_node[]`: `node`,`node_index`,`claimer{...}`,`prep_helper{...}`,
`slots_free`,`slots_quarantined`,`slots_per_node`.
`claimer`/`prep_helper`: `set_mempolicy_calls`(==1), `get_mempolicy_calls`,
`mempolicy_errno`, `effective_policy`, `effective_nodemask_bit`, `affinity_ops`,
`affinity_rc`, `effective_cpu_count`, `effective_cpu_mask_hex`, `observed_cpu`,
`init_ns`, `startup_ok`, `started`, `finished`. Global `numa_mbind_calls`(==0),
`numa_set_mempolicy_calls`, `numa_get_mempolicy_calls`, `numa_affinity_ops`,
`numa_madvise_calls`.

## FAA + claims
`atomic_is_lock_free`, `next_offset_final`, `faa_ops_total`, `claims_total`,
`claims_canceled_total`, `claims_canceled_after_eof`, `missing_claims`,
`overlap_claims`, `duplicate_claims`, `out_of_range_claims`, `invalid_slots`,
`quarantined_slots`, `faa_call_ns_total`. Per node `claims`,`bytes`,`faa_ops`,
`faa_ns`,`canceled`,`canceled_after_eof`,`claim_min_ns`,`claim_median_ns`,
`claim_p95_ns`,`claim_max_ns`,`first_claim_ns`,`last_claim_ns`,
`claims_per_node_distribution`. `claims_log[]` per claim: `claim_index`,
`input_off`,`len`,`physical_slot_id`,`physical_slot_offset`,`node_id`,
`canceled`,`checksum`,`proc_ns`. `claims_log_count`.

## Input
`total_received`, per node `stdin_read_calls`,`partial_reads`,`eintr_count`,
`bytes_read`, global `stdin_read_calls`,`partial_reads`,`eintr_count`,
`eof_position`, `input_wait_ns`, `input_order_gate_wait_ns`, `slot_wait_ns`.
(Feeder metrics from driver; `broken_pipe_count` NOT backpressure.)

## Destination materialization
`total_materialized`,`total_copied`,`materialize_ns_total`. Per node
`pwrite_calls`,`pwrite_retries`,`pwrite_bytes`,`pwrite_ns`,`memcpy_ops`,
`memcpy_bytes`,`memcpy_ns`. Global `pwrite_calls`,`pwrite_retries`,`memcpy_ops`.
`hole_punch_ops_success`,`hole_punch_ns_success`,`hole_punch_fail_count`,
`hole_punch_ns_fail`. `thread_create_ns`,`thread_join_ns`
(join elapsed includes waiting; not pure syscall). Per node `hole_punch_*`.

## Preparation + overlap
`total_prep_ns`,`total_prep_ops`,`total_prep_fail`,`serial_prep_ns`,
`serial_prep_ops`, per node `serial_prep_fail`, `prep_helper.prep_*`.
`preparation_worker_busy_ns`, `overlap_summed_worker_ns`, `overlap_union_wall_ns`
(**summed != union**), `wait_union_ns`, `prep_union_ns`,
`prep_completed_during_input_wait`, `prepared_total_bytes`,
`prepared_destination_bytes`, `bytes_copied_lazy`, `bytes_copied_prepared`,
`ready_at_assign`, `prepared_ratio`, `prep_helper.max_queue_depth`
(bounded ≤ slots_per_node+1), `slot_wait_ns`, `prep_wait_ns`.

## Placement + THP
`placement_sampling`, `placement_query_available`, `placement_inconclusive`,
`placement_query_errors`, `placement_samples`, `placed_on_node`, `placed_other`,
`placed_unknown`, `placement_ns`. Per node + per prep helper same. `nohugepage`,
`nohugepage_applied`, `nohugepage_rc`, `thp_enabled`, `thp_shmem_enabled`,
`thp_defrag`, `page_size`, `map_base_alignment`. **unavailable/denied =
inconclusive, not success.**

## Integrity + accounting
`integrity_mode`(full|diagnostic), `byte_integrity_checks`, `checksums_enabled`,
`consumed_stream_checksum_enabled`, `input_checksum_ns`, `input_checksum_ops`,
`consumer_slot_checksum_ns`, `consumer_slot_checksum_ops`,
`consumer_stream_checksum_ns`, `consumer_stream_checksum_ops`,
`consumed_stream_fnv1a` (known-answer; full only; 0 diagnostic),
`total_received==total_materialized==total_published==total_consumed`,
`slots_completed`, `slots_free==num_slots`, `slots_quarantined==0`,
`slots_ready`, `hole_punch_*`, process/worker exit status (`rc`,`failed`,...).

## Campaign (`distributed-faa-campaign/1`, `matrix_manifest.json`)
`profile`,`nodes`,`num_nodes`,`claim_sizes`,`slots_per_node_table`,
`ring_capacity_per_node`,`families`,`baseline_modes`,`distributed_modes`,
`seed`,`feeder_sizes`,`integrity_mode`,`schedule`,`expected_counts`,
`cells[]`,`executed[]`,`summary{expected,actual,valid,invalid,missing,all_valid}`.
Raw per-run JSON + stderr + feeder retained. Baseline `campaign.json` raw
preserved. No improvement threshold; fake-NUMA != physical.
