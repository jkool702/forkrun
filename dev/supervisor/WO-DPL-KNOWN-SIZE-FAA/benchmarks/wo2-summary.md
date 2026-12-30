# Serial paired benchmark summary

| case | arm | n | median ms | min | max | spread % | stdev ms | vs baseline |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| discard-low-n2-q64K | baseline | 5 | 4887.453 | 4741.641 | 4991.094 | 5.10 | 98.905 | - |
| discard-low-n2-q64K | candidate | 5 | 4747.997 | 4725.791 | 4870.113 | 3.04 | 53.778 | -2.853% |
| discard-med-n4-q64K | baseline | 5 | 3544.923 | 3524.483 | 3553.524 | 0.82 | 10.622 | - |
| discard-med-n4-q64K | candidate | 5 | 3540.654 | 3531.174 | 3557.054 | 0.73 | 8.624 | -0.120% |
| discard-high-n8-q64K | baseline | 5 | 3506.765 | 3494.031 | 3533.123 | 1.11 | 15.495 | - |
| discard-high-n8-q64K | candidate | 5 | 3512.445 | 3501.329 | 3517.360 | 0.46 | 5.480 | +0.162% |
| discard-high-n8-q2M | baseline | 5 | 1657.060 | 1610.917 | 1684.179 | 4.42 | 23.842 | - |
| discard-high-n8-q2M | candidate | 5 | 1652.608 | 1636.670 | 1668.295 | 1.91 | 11.272 | -0.269% |
| json-scan-n4-q2M | baseline | 5 | 6349.804 | 6251.112 | 6410.538 | 2.51 | 67.566 | - |
| json-scan-n4-q2M | candidate | 5 | 6383.764 | 6264.595 | 6498.053 | 3.66 | 74.948 | +0.535% |
