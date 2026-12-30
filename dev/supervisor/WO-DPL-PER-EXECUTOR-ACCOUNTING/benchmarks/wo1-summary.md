# Serial paired benchmark summary

| case | arm | n | median ms | min | max | spread % | stdev ms | vs baseline |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| discard-high-n8-q64K | baseline | 5 | 3558.782 | 3556.987 | 3676.306 | 3.35 | 45.950 | - |
| discard-high-n8-q64K | candidate | 5 | 3580.091 | 3574.624 | 3654.842 | 2.24 | 30.608 | +0.599% |
| discard-high-n8-q2M | baseline | 5 | 1663.344 | 1641.947 | 1705.707 | 3.83 | 21.403 | - |
| discard-high-n8-q2M | candidate | 5 | 1655.043 | 1648.940 | 1708.902 | 3.62 | 21.873 | -0.499% |
| discard-low-n2-q2M | baseline | 5 | 1886.638 | 1865.749 | 1909.357 | 2.31 | 16.883 | - |
| discard-low-n2-q2M | candidate | 5 | 1872.338 | 1847.323 | 1908.732 | 3.28 | 25.355 | -0.758% |
| json-scan-n4-q2M | baseline | 5 | 6322.862 | 6285.925 | 6350.092 | 1.01 | 24.894 | - |
| json-scan-n4-q2M | candidate | 5 | 6312.506 | 6266.316 | 6343.130 | 1.22 | 24.939 | -0.164% |
