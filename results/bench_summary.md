| Workload | TinyLSM ops/s | LevelDB ops/s | TinyLSM / LevelDB | TinyLSM p99 (us) | LevelDB p99 (us) |
|---|---:|---:|---:|---:|---:|
| fillrandom | 92,696 | 181,583 | 0.51x | 16.4 | 17.0 |
| readrandom | 32,900 | 191,260 | 0.17x | 71.2 | 13.6 |
| readmissing | 616,367 | 309,001 | 1.99x | 26.4 | 5.7 |
| ycsb_a | 78,364 | 114,652 | 0.68x | 50.4 | 24.6 |
| ycsb_b | 78,616 | 239,376 | 0.33x | 51.7 | 15.1 |
| ycsb_c | 78,016 | 326,664 | 0.24x | 54.4 | 8.8 |
| scan100 | 2,297 | 41,877 | 0.05x | 926.8 | 41.7 |

Bloom filters (missing-key reads, 1,000,000 lookups): data-block accesses 2,341,795 -> 19,696 (99.2% fewer); throughput 21,344 -> 616,367 ops/s (28.9x).
Write amplification after fillrandom (WAL + flush + compaction bytes / user bytes): 5.30x.
