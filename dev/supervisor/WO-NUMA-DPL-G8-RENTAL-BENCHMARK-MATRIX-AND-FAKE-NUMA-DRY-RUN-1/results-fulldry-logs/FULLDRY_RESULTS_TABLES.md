# FULLDRY benchmark results — all measurements (dev host i9-7940X, fake-NUMA 4, 28 threads)

Median bytes/s per cell over measured reps. MB/s = median(bytes_per_second)/1e6.
Integrity = all measured reps integrity_status true. mlbench rows: headline rate is the bench's own light-row timing (see ANALYZE_FULLDRY.md).

## Phase 1 — stage0 (23 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| stage0-base-lazy-n2 | 1 | 0,1 | - | 2,856 | 2,432 | 3,202 | 5 | OK |
| stage0-base-lazy-n2-fullinteg | 1 | 0,1 | - | 470 | 470 | 523 | 5 | OK |
| stage0-base-pipeline_madvise-n2 | 1 | 0,1 | - | 5,476 | 5,326 | 5,509 | 5 | OK |
| stage0-base-serial_madvise-n2 | 1 | 0,1 | - | 3,526 | 3,251 | 3,581 | 5 | OK |
| stage0-base-uma_direct-n2 | 1 | 0,1 | - | 2,572 | 2,546 | 2,621 | 5 | OK |
| stage0-dist-mmap-lazy-n2-q1M | 1 | 0,1 | 1M | 3,983 | 3,845 | 4,231 | 5 | OK |
| stage0-dist-mmap-lazy-n4-q1M | 1 | 0,1,2,3 | 1M | 7,140 | 6,588 | 7,241 | 5 | OK |
| stage0-dist-mmap-lazy-n4-q1M-fullinteg | 1 | 0,1,2,3 | 1M | 498 | 470 | 498 | 5 | OK |
| stage0-dist-mmap-lazy-n4-q256K | 1 | 0,1,2,3 | 0.25M | 4,006 | 3,870 | 4,064 | 5 | OK |
| stage0-dist-mmap-lazy-n4-q4096K | 1 | 0,1,2,3 | 4M | 5,343 | 5,206 | 5,394 | 5 | OK |
| stage0-dist-mmap-pipeline_madvise-n2-q1M | 1 | 0,1 | 1M | 5,231 | 4,830 | 5,277 | 5 | OK |
| stage0-dist-mmap-pipeline_madvise-n4-q1M | 1 | 0,1,2,3 | 1M | 5,815 | 5,757 | 5,845 | 5 | OK |
| stage0-dist-mmap-serial_madvise-n2-q1M | 1 | 0,1 | 1M | 3,201 | 3,167 | 3,209 | 5 | OK |
| stage0-dist-mmap-serial_madvise-n4-q1M | 1 | 0,1,2,3 | 1M | 4,762 | 4,743 | 4,931 | 5 | OK |
| stage0-dist-pwrite-lazy-n2-q1M | 1 | 0,1 | 1M | 7,498 | 7,389 | 7,695 | 5 | OK |
| stage0-dist-pwrite-lazy-n4-q1M | 1 | 0,1,2,3 | 1M | 8,325 | 7,823 | 8,376 | 5 | OK |
| stage0-dist-pwrite-lazy-n4-q1M-fullinteg | 1 | 0,1,2,3 | 1M | 490 | 490 | 523 | 5 | OK |
| stage0-dist-pwrite-lazy-n4-q256K | 1 | 0,1,2,3 | 0.25M | 7,545 | 7,314 | 7,669 | 5 | OK |
| stage0-dist-pwrite-lazy-n4-q4096K | 1 | 0,1,2,3 | 4M | 8,324 | 8,231 | 8,394 | 5 | OK |
| stage0-dist-pwrite-pipeline_madvise-n2-q1M | 1 | 0,1 | 1M | 3,908 | 3,699 | 4,166 | 5 | OK |
| stage0-dist-pwrite-pipeline_madvise-n4-q1M | 1 | 0,1,2,3 | 1M | 4,013 | 3,566 | 4,402 | 5 | OK |
| stage0-dist-pwrite-serial_madvise-n2-q1M | 1 | 0,1 | 1M | 3,121 | 3,045 | 3,167 | 5 | OK |
| stage0-dist-pwrite-serial_madvise-n4-q1M | 1 | 0,1,2,3 | 1M | 3,967 | 3,730 | 3,985 | 5 | OK |

## Phase 2 — core01 (47 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| cleanroom-pylocked-ml-light-p2g-dpl-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 797 | 787 | 817 | 5 | OK |
| cleanroom-pylocked-ml-light-p2g-legacy-n4-w28 | 28 | 0,1,2,3 | - | 788 | 781 | 811 | 5 | OK |
| cleanroom-pylocked-ml-medium-p2g-dpl-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 941 | 925 | 943 | 5 | OK |
| cleanroom-pylocked-ml-medium-p2g-legacy-n4-w28 | 28 | 0,1,2,3 | - | 944 | 918 | 949 | 5 | OK |
| cleanroom-pylocked-ml-medium-yyjson-p2g-dpl-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 1,346 | 1,295 | 1,351 | 5 | OK |
| discard-bash-w1-large-dpl-blind-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 5,594 | 5,451 | 5,597 | 5 | OK |
| discard-bash-w1-large-dpl-blind-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 5,453 | 5,451 | 5,597 | 5 | OK |
| discard-bash-w1-large-dpl-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 5,188 | 5,188 | 5,451 | 5 | OK |
| discard-bash-w1-large-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 5,188 | 5,188 | 5,317 | 5 | OK |
| discard-bash-w1-large-legacy-n4-w14 | 14 | 0,1,2,3 | - | 4,178 | 4,021 | 4,346 | 5 | OK |
| discard-bash-w1-large-uma-w14 | 14 | 0 | - | 3,807 | 3,614 | 3,947 | 5 | OK |
| discard-pylocked-w1-large-dpl-blind-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 6,597 | 6,294 | 6,615 | 5 | OK |
| discard-pylocked-w1-large-dpl-blind-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 6,454 | 6,338 | 6,554 | 5 | OK |
| discard-pylocked-w1-large-dpl-blind-zc-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 5,568 | 5,488 | 5,765 | 5 | OK |
| discard-pylocked-w1-large-dpl-blind-zc-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 5,559 | 5,522 | 5,645 | 5 | OK |
| discard-pylocked-w1-large-dpl-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 6,618 | 6,548 | 6,694 | 5 | OK |
| discard-pylocked-w1-large-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 6,613 | 6,435 | 6,634 | 5 | OK |
| discard-pylocked-w1-large-dpl-zc-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 5,216 | 5,165 | 5,246 | 5 | OK |
| discard-pylocked-w1-large-dpl-zc-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 5,146 | 5,123 | 5,218 | 5 | OK |
| discard-pylocked-w1-large-dpl-zc-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 5,136 | 5,133 | 5,147 | 5 | OK |
| discard-pylocked-w1-large-uma-w14 | 14 | 0 | - | 2,629 | 2,602 | 2,648 | 5 | OK |
| plugin-bash-ml-heavy-p2g-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 874 | 858 | 876 | 5 | OK |
| plugin-bash-ml-heavy-p2g-uma-w14 | 14 | 0 | - | 997 | 976 | 1,021 | 5 | OK |
| plugin-bash-ml-light-p2g-dpl-blind-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 939 | 919 | 958 | 5 | OK |
| plugin-bash-ml-light-p2g-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 946 | 928 | 949 | 5 | OK |
| plugin-bash-ml-light-p2g-legacy-n4-w14 | 14 | 0,1,2,3 | - | 948 | 922 | 951 | 5 | OK |
| plugin-bash-ml-light-p2g-uma-w14 | 14 | 0 | - | 1,041 | 1,020 | 1,074 | 5 | OK |
| plugin-bash-ml-medium-p2g-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 961 | 943 | 963 | 5 | OK |
| plugin-bash-ml-medium-p2g-legacy-n4-w14 | 14 | 0,1,2,3 | - | 958 | 955 | 964 | 5 | OK |
| plugin-bash-ml-medium-p2g-uma-w14 | 14 | 0 | - | 1,052 | 1,047 | 1,075 | 5 | OK |
| plugin-bash-ml-medium-yyjson-p2g-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 1,613 | 1,602 | 1,672 | 5 | OK |
| plugin-bash-ml-medium-yyjson-p2g-uma-w14 | 14 | 0 | - | 1,751 | 1,733 | 1,814 | 5 | OK |
| plugin-pylocked-ml-heavy-p2g-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 878 | 865 | 904 | 5 | OK |
| plugin-pylocked-ml-heavy-p2g-uma-w14 | 14 | 0 | - | 908 | 898 | 927 | 5 | OK |
| plugin-pylocked-ml-light-p2g-dpl-blind-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 747 | 730 | 772 | 5 | OK |
| plugin-pylocked-ml-light-p2g-dpl-blind-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 762 | 744 | 767 | 5 | OK |
| plugin-pylocked-ml-light-p2g-dpl-blind-zc-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 733 | 725 | 749 | 5 | OK |
| plugin-pylocked-ml-light-p2g-dpl-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 748 | 709 | 775 | 5 | OK |
| plugin-pylocked-ml-light-p2g-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 745 | 730 | 758 | 5 | OK |
| plugin-pylocked-ml-light-p2g-dpl-zc-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 736 | 707 | 748 | 5 | OK |
| plugin-pylocked-ml-light-p2g-legacy-n2-w14 | 14 | 0,1,2,3 | - | 749 | 734 | 761 | 5 | OK |
| plugin-pylocked-ml-light-p2g-legacy-n4-w14 | 14 | 0,1,2,3 | - | 742 | 726 | 753 | 5 | OK |
| plugin-pylocked-ml-light-p2g-uma-w14 | 14 | 0 | - | 759 | 742 | 779 | 5 | OK |
| plugin-pylocked-ml-medium-p2g-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 826 | 819 | 849 | 5 | OK |
| plugin-pylocked-ml-medium-p2g-legacy-n4-w14 | 14 | 0,1,2,3 | - | 840 | 818 | 856 | 5 | OK |
| plugin-pylocked-ml-medium-p2g-uma-w14 | 14 | 0 | - | 845 | 835 | 865 | 5 | OK |
| plugin-pylocked-ml-medium-yyjson-p2g-dpl-blind-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 1,151 | 1,140 | 1,199 | 5 | OK |

## Phase 2 — core02 (46 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| plugin-pylocked-ml-medium-yyjson-p2g-dpl-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 1,157 | 1,145 | 1,176 | 5 | OK |
| plugin-pylocked-ml-medium-yyjson-p2g-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 1,159 | 1,148 | 1,218 | 5 | OK |
| plugin-pylocked-ml-medium-yyjson-p2g-uma-w14 | 14 | 0 | - | 1,198 | 1,183 | 1,207 | 5 | OK |
| prod-bash-w1-large-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 1,121 | 1,117 | 1,133 | 5 | OK |
| prod-bash-w1-large-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 1,037 | 1,029 | 1,037 | 5 | OK |
| prod-bash-w1-large-legacy-n2-w14 | 14 | 0,1 | - | 1,124 | 1,120 | 1,134 | 5 | OK |
| prod-bash-w1-large-legacy-n4-w14 | 14 | 0,1,2,3 | - | 1,066 | 1,063 | 1,074 | 5 | OK |
| prod-bash-w1-large-uma-w14 | 14 | 0 | - | 1,119 | 1,109 | 1,128 | 5 | OK |
| prod-bash-w2-large-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 1,755 | 1,722 | 1,768 | 5 | OK |
| prod-bash-w2-large-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 1,724 | 1,700 | 1,744 | 5 | OK |
| prod-bash-w2-large-legacy-n2-w14 | 14 | 0,1 | - | 1,784 | 1,771 | 1,820 | 5 | OK |
| prod-bash-w2-large-legacy-n4-w14 | 14 | 0,1,2,3 | - | 1,766 | 1,747 | 1,781 | 5 | OK |
| prod-bash-w2-large-uma-w14 | 14 | 0 | - | 1,778 | 1,658 | 1,830 | 5 | OK |
| prod-pylocked-w1-large-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 811 | 785 | 833 | 5 | OK |
| prod-pylocked-w1-large-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 791 | 783 | 846 | 5 | OK |
| prod-pylocked-w1-large-legacy-n2-w14 | 14 | 0,1 | - | 835 | 784 | 842 | 5 | OK |
| prod-pylocked-w1-large-legacy-n4-w14 | 14 | 0,1,2,3 | - | 832 | 796 | 841 | 5 | OK |
| prod-pylocked-w1-large-uma-w14 | 14 | 0 | - | 685 | 666 | 690 | 5 | OK |
| prod-pylocked-w2-large-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 325 | 311 | 328 | 5 | OK |
| prod-pylocked-w2-large-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 308 | 305 | 318 | 5 | OK |
| prod-pylocked-w2-large-legacy-n2-w14 | 14 | 0,1 | - | 314 | 313 | 320 | 5 | OK |
| prod-pylocked-w2-large-legacy-n4-w14 | 14 | 0,1,2,3 | - | 309 | 307 | 316 | 5 | OK |
| prod-pylocked-w2-large-uma-w14 | 14 | 0 | - | 286 | 284 | 293 | 5 | OK |
| qsweep-bash-w1-large-dpl-n2-w14-q1024K | 14 | 0,1 | 1M | 1,110 | 1,103 | 1,116 | 5 | OK |
| qsweep-bash-w1-large-dpl-n2-w14-q256K | 14 | 0,1 | 0.25M | 991 | 980 | 1,004 | 5 | OK |
| qsweep-bash-w1-large-dpl-n2-w14-q4096K | 14 | 0,1 | 4M | 1,138 | 1,130 | 1,144 | 5 | OK |
| qsweep-bash-w1-large-dpl-n4-w14-q1024K | 14 | 0,1,2,3 | 1M | 1,051 | 1,043 | 1,057 | 5 | OK |
| qsweep-bash-w1-large-dpl-n4-w14-q256K | 14 | 0,1,2,3 | 0.25M | 1,005 | 1,001 | 1,014 | 5 | OK |
| qsweep-bash-w1-large-dpl-n4-w14-q4096K | 14 | 0,1,2,3 | 4M | 944 | 939 | 952 | 5 | OK |
| scale-bash-w1-large-dpl-n4-w1-q2M | 1 | 0,1,2,3 | 2M | 483 | 482 | 484 | 5 | OK |
| scale-bash-w1-large-dpl-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 1,203 | 1,159 | 1,208 | 5 | OK |
| scale-bash-w1-large-dpl-n4-w4-q2M | 4 | 0,1,2,3 | 2M | 484 | 483 | 485 | 5 | OK |
| scale-bash-w1-large-legacy-n4-w1 | 1 | 0,1,2,3 | - | 485 | 484 | 487 | 5 | OK |
| scale-bash-w1-large-legacy-n4-w28 | 28 | 0,1,2,3 | - | 1,230 | 1,218 | 1,234 | 5 | OK |
| scale-bash-w1-large-legacy-n4-w4 | 4 | 0,1,2,3 | - | 489 | 487 | 489 | 5 | OK |
| scale-bash-w1-large-uma-w1 | 1 | 0 | - | 130 | 130 | 131 | 5 | OK |
| scale-bash-w1-large-uma-w28 | 28 | 0 | - | 1,263 | 1,259 | 1,273 | 5 | OK |
| scale-bash-w1-large-uma-w4 | 4 | 0 | - | 470 | 469 | 472 | 5 | OK |
| synth-compute-pylocked-w1-large-dpl-blind-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 571 | 570 | 650 | 3 | OK |
| synth-compute-pylocked-w1-large-dpl-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 671 | 659 | 682 | 3 | OK |
| synth-compute-pylocked-w1-large-dpl-n4-w56-q2M | 56 | 0,1,2,3 | 2M | 652 | 641 | 664 | 3 | OK |
| synth-compute-pylocked-w1-large-legacy-n4-w28 | 28 | 0,1,2,3 | - | 665 | 661 | 669 | 3 | OK |
| synth-memcpy-pylocked-w1-large-dpl-blind-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 677 | 676 | 714 | 3 | OK |
| synth-memcpy-pylocked-w1-large-dpl-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 705 | 685 | 713 | 3 | OK |
| synth-memcpy-pylocked-w1-large-dpl-n4-w56-q2M | 56 | 0,1,2,3 | 2M | 670 | 667 | 681 | 3 | OK |
| synth-memcpy-pylocked-w1-large-legacy-n4-w28 | 28 | 0,1,2,3 | - | 671 | 671 | 681 | 3 | OK |

## Phase 2 — competitors (mlbench) (8 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| histml-aware-w28 | 28 | 0,1,2,3 | - | 1,331 | 1,314 | 1,335 | 3 | OK |
| histml-comp-executor-w28 | 28 | 0,1,2,3 | - | 110 | 110 | 110 | 2 | OK |
| histml-comp-forkrun-udf-w28 | 28 | 0,1,2,3 | - | 208 | 207 | 209 | 2 | OK |
| histml-comp-hf-w28 | 28 | 0,1,2,3 | - | 13 | 12 | 13 | 2 | OK |
| histml-comp-pool-w28 | 28 | 0,1,2,3 | - | 107 | 105 | 108 | 2 | OK |
| histml-comp-serial-w28 | 28 | 0,1,2,3 | - | 16 | 16 | 16 | 1 | OK |
| histml-dpl-w28 | 28 | 0,1,2,3 | 2M | 1,253 | 1,225 | 1,267 | 3 | OK |
| histml-dpl2-w28 | 28 | 0,1,2,3 | 2M | 1,307 | 1,280 | 1,344 | 3 | OK |

## Phase 2 — ray (1 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| histml-comp-ray-w28 | 28 | 0,1,2,3 | - | 34 | 33 | 35 | 2 | OK |

## Phase 2b — pipe input (28 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| discard-bash-w1-large-dpl-blind-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 3,232 | 3,184 | 3,282 | 5 | OK |
| discard-bash-w1-large-dpl-blind-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 3,232 | 3,232 | 3,282 | 5 | OK |
| discard-bash-w1-large-dpl-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 3,282 | 3,185 | 3,333 | 5 | OK |
| discard-bash-w1-large-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 3,282 | 3,138 | 3,282 | 5 | OK |
| discard-bash-w1-large-legacy-n4-w14 | 14 | 0,1,2,3 | - | 3,049 | 3,049 | 3,185 | 5 | OK |
| discard-bash-w1-large-uma-w14 | 14 | 0 | - | 3,440 | 3,333 | 3,496 | 5 | OK |
| discard-pylocked-w1-large-dpl-blind-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 3,548 | 3,460 | 3,729 | 5 | OK |
| discard-pylocked-w1-large-dpl-blind-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 3,748 | 3,577 | 3,785 | 5 | OK |
| discard-pylocked-w1-large-dpl-blind-zc-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 3,905 | 3,777 | 3,933 | 5 | OK |
| discard-pylocked-w1-large-dpl-blind-zc-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 4,028 | 3,830 | 4,061 | 5 | OK |
| discard-pylocked-w1-large-dpl-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 3,615 | 3,383 | 3,660 | 5 | OK |
| discard-pylocked-w1-large-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 3,521 | 3,487 | 3,637 | 5 | OK |
| discard-pylocked-w1-large-dpl-zc-n2-w14-q2M | 14 | 0,1,2,3 | 2M | 3,923 | 3,822 | 4,048 | 5 | OK |
| discard-pylocked-w1-large-dpl-zc-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 3,835 | 3,712 | 3,933 | 5 | OK |
| discard-pylocked-w1-large-dpl-zc-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 3,845 | 3,642 | 3,850 | 5 | OK |
| discard-pylocked-w1-large-uma-w14 | 14 | 0 | - | 2,490 | 2,436 | 2,511 | 5 | OK |
| inputplace-pylocked-discard-dpl-blind-block-cold-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 2,334 | 2,224 | 2,348 | 3 | OK |
| inputplace-pylocked-discard-dpl-blind-block-warm-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 2,283 | 2,251 | 2,286 | 3 | OK |
| inputplace-pylocked-discard-dpl-block-cold-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 2,285 | 2,233 | 2,306 | 3 | OK |
| inputplace-pylocked-discard-dpl-block-warm-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 2,298 | 2,241 | 2,300 | 3 | OK |
| synth-compute-pylocked-w1-large-dpl-blind-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 570 | 528 | 652 | 3 | OK |
| synth-compute-pylocked-w1-large-dpl-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 658 | 656 | 664 | 3 | OK |
| synth-compute-pylocked-w1-large-dpl-n4-w56-q2M | 56 | 0,1,2,3 | 2M | 635 | 609 | 657 | 3 | OK |
| synth-compute-pylocked-w1-large-legacy-n4-w28 | 28 | 0,1,2,3 | - | 650 | 649 | 667 | 3 | OK |
| synth-memcpy-pylocked-w1-large-dpl-blind-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 669 | 665 | 692 | 3 | OK |
| synth-memcpy-pylocked-w1-large-dpl-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 663 | 647 | 680 | 3 | OK |
| synth-memcpy-pylocked-w1-large-dpl-n4-w56-q2M | 56 | 0,1,2,3 | 2M | 663 | 636 | 671 | 3 | OK |
| synth-memcpy-pylocked-w1-large-legacy-n4-w28 | 28 | 0,1,2,3 | - | 664 | 645 | 668 | 3 | OK |

## Phase 4 — wscale (21 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| wscale-pylocked-discard-dpl-blind-n2-w28 | 28 | 0,1,2,3 | 2M | 6,168 | 6,152 | 6,234 | 3 | OK |
| wscale-pylocked-discard-dpl-blind-n4-w14 | 14 | 0,1,2,3 | 2M | 6,240 | 6,203 | 6,398 | 3 | OK |
| wscale-pylocked-discard-dpl-blind-n4-w28 | 28 | 0,1,2,3 | 2M | 6,309 | 6,260 | 6,358 | 3 | OK |
| wscale-pylocked-discard-dpl-blind-n4-w56 | 56 | 0,1,2,3 | 2M | 6,064 | 6,061 | 6,170 | 3 | OK |
| wscale-pylocked-discard-dpl-blind-zc-n2-w28 | 28 | 0,1,2,3 | 2M | 5,312 | 5,280 | 5,332 | 3 | OK |
| wscale-pylocked-discard-dpl-blind-zc-n4-w28 | 28 | 0,1,2,3 | 2M | 5,322 | 5,321 | 5,344 | 3 | OK |
| wscale-pylocked-discard-dpl-n2-w28 | 28 | 0,1,2,3 | 2M | 6,413 | 6,335 | 6,468 | 3 | OK |
| wscale-pylocked-discard-dpl-n4-w14 | 14 | 0,1,2,3 | 2M | 6,356 | 6,276 | 6,377 | 3 | OK |
| wscale-pylocked-discard-dpl-n4-w28 | 28 | 0,1,2,3 | 2M | 6,228 | 6,168 | 6,308 | 3 | OK |
| wscale-pylocked-discard-dpl-n4-w56 | 56 | 0,1,2,3 | 2M | 6,123 | 6,070 | 6,170 | 3 | OK |
| wscale-pylocked-discard-dpl-zc-n2-w28 | 28 | 0,1,2,3 | 2M | 4,945 | 4,897 | 4,958 | 3 | OK |
| wscale-pylocked-discard-dpl-zc-n4-w28 | 28 | 0,1,2,3 | 2M | 4,915 | 4,902 | 4,929 | 3 | OK |
| wscale-pylocked-discard-legacy-n4-w14 | 14 | 0,1,2,3 | - | 4,259 | 4,255 | 4,302 | 3 | OK |
| wscale-pylocked-discard-legacy-n4-w28 | 28 | 0,1,2,3 | - | 4,138 | 4,075 | 4,213 | 3 | OK |
| wscale-pylocked-discard-legacy-n4-w56 | 56 | 0,1,2,3 | - | 3,878 | 3,861 | 3,949 | 3 | OK |
| wscale-pylocked-yyjson-dpl-blind-n4-w14 | 14 | 0,1,2,3 | 2M | 1,137 | 1,131 | 1,173 | 3 | OK |
| wscale-pylocked-yyjson-dpl-blind-n4-w28 | 28 | 0,1,2,3 | 2M | 1,285 | 1,273 | 1,307 | 3 | OK |
| wscale-pylocked-yyjson-dpl-blind-n4-w56 | 56 | 0,1,2,3 | 2M | 1,270 | 1,259 | 1,300 | 3 | OK |
| wscale-pylocked-yyjson-dpl-n4-w14 | 14 | 0,1,2,3 | 2M | 1,170 | 1,142 | 1,205 | 3 | OK |
| wscale-pylocked-yyjson-dpl-n4-w28 | 28 | 0,1,2,3 | 2M | 1,255 | 1,220 | 1,293 | 3 | OK |
| wscale-pylocked-yyjson-dpl-n4-w56 | 56 | 0,1,2,3 | 2M | 1,260 | 1,247 | 1,277 | 3 | OK |

## Phase 4 — qsweep (18 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| qsweep2-pylocked-discard-dpl-blind-n4-w28-q1024K | 28 | 0,1,2,3 | 1M | 6,547 | 6,534 | 6,562 | 3 | OK |
| qsweep2-pylocked-discard-dpl-blind-n4-w28-q16384K | 28 | 0,1,2,3 | 16M | 6,007 | 5,980 | 6,012 | 3 | OK |
| qsweep2-pylocked-discard-dpl-blind-n4-w28-q2048K | 28 | 0,1,2,3 | 2M | 6,263 | 6,014 | 6,284 | 3 | OK |
| qsweep2-pylocked-discard-dpl-blind-n4-w28-q256K | 28 | 0,1,2,3 | 0.25M | 4,709 | 4,680 | 4,713 | 3 | OK |
| qsweep2-pylocked-discard-dpl-blind-n4-w28-q4096K | 28 | 0,1,2,3 | 4M | 5,915 | 5,904 | 5,992 | 3 | OK |
| qsweep2-pylocked-discard-dpl-blind-n4-w28-q8192K | 28 | 0,1,2,3 | 8M | 5,993 | 5,963 | 6,049 | 3 | OK |
| qsweep2-pylocked-discard-dpl-n4-w28-q1024K | 28 | 0,1,2,3 | 1M | 5,880 | 5,878 | 5,888 | 3 | OK |
| qsweep2-pylocked-discard-dpl-n4-w28-q16384K | 28 | 0,1,2,3 | 16M | 5,952 | 5,788 | 6,042 | 3 | OK |
| qsweep2-pylocked-discard-dpl-n4-w28-q2048K | 28 | 0,1,2,3 | 2M | 6,342 | 6,327 | 6,396 | 3 | OK |
| qsweep2-pylocked-discard-dpl-n4-w28-q256K | 28 | 0,1,2,3 | 0.25M | 4,702 | 4,696 | 4,704 | 3 | OK |
| qsweep2-pylocked-discard-dpl-n4-w28-q4096K | 28 | 0,1,2,3 | 4M | 6,033 | 5,969 | 6,047 | 3 | OK |
| qsweep2-pylocked-discard-dpl-n4-w28-q8192K | 28 | 0,1,2,3 | 8M | 6,097 | 6,063 | 6,144 | 3 | OK |
| qsweep2-pylocked-yyjson-dpl-blind-n4-w28-q16384K | 28 | 0,1,2,3 | 16M | 1,286 | 1,265 | 1,292 | 3 | OK |
| qsweep2-pylocked-yyjson-dpl-blind-n4-w28-q2048K | 28 | 0,1,2,3 | 2M | 1,308 | 1,284 | 1,315 | 3 | OK |
| qsweep2-pylocked-yyjson-dpl-blind-n4-w28-q256K | 28 | 0,1,2,3 | 0.25M | 1,215 | 1,183 | 1,227 | 3 | OK |
| qsweep2-pylocked-yyjson-dpl-n4-w28-q16384K | 28 | 0,1,2,3 | 16M | 1,328 | 1,283 | 1,336 | 3 | OK |
| qsweep2-pylocked-yyjson-dpl-n4-w28-q2048K | 28 | 0,1,2,3 | 2M | 1,319 | 1,248 | 1,322 | 3 | OK |
| qsweep2-pylocked-yyjson-dpl-n4-w28-q256K | 28 | 0,1,2,3 | 0.25M | 1,201 | 1,171 | 1,216 | 3 | OK |

## Phase 4 — repeat (6 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| discard-bash-w1-large-legacy-n4-w14 | 14 | 0,1,2,3 | - | 3,947 | 3,875 | 4,022 | 5 | OK |
| discard-bash-w1-large-uma-w14 | 14 | 0 | - | 3,613 | 3,553 | 3,740 | 5 | OK |
| discard-pylocked-w1-large-dpl-blind-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 6,159 | 6,076 | 6,285 | 5 | OK |
| discard-pylocked-w1-large-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 6,296 | 6,239 | 6,337 | 5 | OK |
| plugin-bash-ml-light-p2g-legacy-n4-w14 | 14 | 0,1,2,3 | - | 953 | 932 | 958 | 5 | OK |
| plugin-pylocked-ml-light-p2g-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 740 | 731 | 762 | 5 | OK |

## Phase 5 — medium (54 cells)

| Cell | W | Nodes | Q | med MB/s | min MB/s | max MB/s | reps | OK |
|---|---:|---|---|---:|---:|---:|---:|:--:|
| prod-bash-w1-medium-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 649 | 644 | 650 | 5 | OK |
| prod-bash-w1-medium-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 647 | 647 | 652 | 5 | OK |
| prod-bash-w1-medium-legacy-n2-w14 | 14 | 0,1 | - | 647 | 645 | 651 | 5 | OK |
| prod-bash-w1-medium-legacy-n4-w14 | 14 | 0,1,2,3 | - | 643 | 563 | 643 | 5 | OK |
| prod-bash-w1-medium-uma-w14 | 14 | 0 | - | 642 | 639 | 648 | 5 | OK |
| prod-bash-w2-medium-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 854 | 741 | 866 | 5 | OK |
| prod-bash-w2-medium-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 735 | 731 | 740 | 5 | OK |
| prod-bash-w2-medium-dpl-noncontig13-w14-q2M | 14 | 4 | 2M | 860 | 735 | 862 | 5 | OK |
| prod-bash-w2-medium-legacy-n2-w14 | 14 | 0,1 | - | 851 | 841 | 855 | 5 | OK |
| prod-bash-w2-medium-legacy-n4-w14 | 14 | 0,1,2,3 | - | 852 | 731 | 859 | 5 | OK |
| prod-bash-w2-medium-uma-w14 | 14 | 0 | - | 845 | 743 | 850 | 5 | OK |
| prod-bash-w3-medium-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 742 | 734 | 859 | 5 | OK |
| prod-bash-w3-medium-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 645 | 641 | 740 | 5 | OK |
| prod-bash-w3-medium-legacy-n2-w14 | 14 | 0,1 | - | 860 | 858 | 868 | 5 | OK |
| prod-bash-w3-medium-legacy-n4-w14 | 14 | 0,1,2,3 | - | 858 | 735 | 868 | 5 | OK |
| prod-bash-w3-medium-uma-w14 | 14 | 0 | - | 849 | 740 | 860 | 5 | OK |
| prod-bash-w4-medium-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 50 | 47 | 51 | 5 | OK |
| prod-bash-w4-medium-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 43 | 43 | 44 | 5 | OK |
| prod-bash-w4-medium-legacy-n2-w14 | 14 | 0,1 | - | 51 | 51 | 51 | 5 | OK |
| prod-bash-w4-medium-legacy-n4-w14 | 14 | 0,1,2,3 | - | 45 | 44 | 45 | 5 | OK |
| prod-bash-w4-medium-uma-w14 | 14 | 0 | - | 52 | 47 | 53 | 5 | OK |
| prod-pylocked-w1-medium-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 747 | 736 | 774 | 5 | OK |
| prod-pylocked-w1-medium-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 765 | 717 | 787 | 5 | OK |
| prod-pylocked-w1-medium-legacy-n2-w14 | 14 | 0,1 | - | 752 | 743 | 787 | 5 | OK |
| prod-pylocked-w1-medium-legacy-n4-w14 | 14 | 0,1,2,3 | - | 750 | 743 | 768 | 5 | OK |
| prod-pylocked-w1-medium-uma-w14 | 14 | 0 | - | 656 | 647 | 683 | 5 | OK |
| prod-pylocked-w2-medium-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 298 | 290 | 306 | 5 | OK |
| prod-pylocked-w2-medium-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 281 | 280 | 291 | 5 | OK |
| prod-pylocked-w2-medium-dpl-noncontig13-w14-q2M | 14 | 4 | 2M | 280 | 274 | 290 | 5 | OK |
| prod-pylocked-w2-medium-legacy-n2-w14 | 14 | 0,1 | - | 286 | 278 | 297 | 5 | OK |
| prod-pylocked-w2-medium-legacy-n4-w14 | 14 | 0,1,2,3 | - | 289 | 283 | 295 | 5 | OK |
| prod-pylocked-w2-medium-uma-w14 | 14 | 0 | - | 288 | 285 | 290 | 5 | OK |
| prod-pylocked-w4-medium-dpl-n2-w14-q2M | 14 | 0,1 | 2M | 137 | 133 | 137 | 5 | OK |
| prod-pylocked-w4-medium-dpl-n4-w14-q2M | 14 | 0,1,2,3 | 2M | 132 | 130 | 133 | 5 | OK |
| prod-pylocked-w4-medium-legacy-n2-w14 | 14 | 0,1 | - | 137 | 137 | 139 | 5 | OK |
| prod-pylocked-w4-medium-legacy-n4-w14 | 14 | 0,1,2,3 | - | 130 | 127 | 132 | 5 | OK |
| prod-pylocked-w4-medium-uma-w14 | 14 | 0 | - | 136 | 135 | 137 | 5 | OK |
| prod-pystream-w2-medium-dpl-n4-w14 | 14 | 0,1,2,3 | 2M | 296 | 292 | 340 | 5 | OK |
| prod-pystream-w2-medium-legacy-n4-w14 | 14 | 0,1,2,3 | - | 312 | 282 | 328 | 5 | OK |
| qsweep-bash-w4-medium-dpl-n2-w14-q1024K | 14 | 0,1 | 1M | 49 | 49 | 50 | 5 | OK |
| qsweep-bash-w4-medium-dpl-n2-w14-q256K | 14 | 0,1 | 0.25M | 47 | 47 | 47 | 5 | OK |
| qsweep-bash-w4-medium-dpl-n2-w14-q4096K | 14 | 0,1 | 4M | 48 | 48 | 50 | 5 | OK |
| qsweep-bash-w4-medium-dpl-n4-w14-q1024K | 14 | 0,1,2,3 | 1M | 43 | 43 | 43 | 5 | OK |
| qsweep-bash-w4-medium-dpl-n4-w14-q256K | 14 | 0,1,2,3 | 0.25M | 41 | 41 | 41 | 5 | OK |
| qsweep-bash-w4-medium-dpl-n4-w14-q4096K | 14 | 0,1,2,3 | 4M | 43 | 41 | 45 | 5 | OK |
| scale-bash-w4-medium-dpl-n4-w1-q2M | 1 | 0,1,2,3 | 2M | 15 | 15 | 15 | 5 | OK |
| scale-bash-w4-medium-dpl-n4-w28-q2M | 28 | 0,1,2,3 | 2M | 49 | 49 | 50 | 5 | OK |
| scale-bash-w4-medium-dpl-n4-w4-q2M | 4 | 0,1,2,3 | 2M | 15 | 15 | 15 | 5 | OK |
| scale-bash-w4-medium-legacy-n4-w1 | 1 | 0,1,2,3 | - | 15 | 15 | 16 | 5 | OK |
| scale-bash-w4-medium-legacy-n4-w28 | 28 | 0,1,2,3 | - | 49 | 49 | 50 | 5 | OK |
| scale-bash-w4-medium-legacy-n4-w4 | 4 | 0,1,2,3 | - | 15 | 15 | 16 | 5 | OK |
| scale-bash-w4-medium-uma-w1 | 1 | 0 | - | 4 | 4 | 4 | 5 | OK |
| scale-bash-w4-medium-uma-w28 | 28 | 0 | - | 50 | 42 | 51 | 5 | OK |
| scale-bash-w4-medium-uma-w4 | 4 | 0 | - | 16 | 16 | 16 | 5 | OK |

## Phase 3 — resilience (added after external review)

| Suite | Tests | Wall | Result |
|---|---:|---:|---|
| test_resilience_headline | 1 | 22 s | OK — forkrun_clean=749 MB/s, forkrun_killed=481 MB/s, processpool_clean=447 MB/s, max_recovery_gap=0.130 s, kills=6, size=548,888,890 B |
| test_resilience_mtbf | 3 | 206 s + 74 s rerun | 2 OK; 1 ERROR on dev host = EDQUOT copying fixture (env), rerun with TMPDIR=/dev/shm OK (73.6 s). Map baseline 1559 MB/s |
| test_dpl_frontend_parity | 8 | 1 s | OK |
| test_numa_recovery | 8 | 1 s | OK |
| test_dpl_zero_copy | 6 | 1 s | OK |
| test_dpl_numa_blind | 5 | 59 s | OK |
| soak_exactness (diag) | 300 iters | 32 s | 300/300 exact, fails=0, seed=7 |
