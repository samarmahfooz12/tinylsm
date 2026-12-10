# TinyLSM

A persistent key-value storage engine in C++20, built the way LevelDB and RocksDB are: a write-ahead log, an in-memory skiplist, immutable sorted files on disk, bloom filters, and leveled compaction on a background thread.

```
 Put/Delete ──► WAL (checksummed, append-only) ──► MemTable (skiplist)
                                                       │ full
                                                       ▼
                                              Immutable MemTable ──flush──► L0 SSTables
                                                                               │ background
 Get ──► MemTable ──► Immutable ──► L0 (newest first) ──► L1 ──► L2 …   ◄──────┘ leveled compaction
            each SSTable: data blocks │ block index │ bloom filter │ footer (all CRC-checked)
```

## Results

All numbers below were measured on one Windows laptop with 1,000,000 operations per workload, 20-byte keys (`user` + 16 digits) and 100-byte values. Each figure is the median of the complete trials in `results/bench_raw.jsonl` (`python bench/summarize.py`).

**Durability.** `tools/crashtest` kills the process at random points mid-write, reopens the database, and checks that every acknowledged write is still there. It ran **10,000 kill/restart cycles covering 3.49 million acknowledged writes, with zero lost** (`results/crashtest_10000.txt`).

**Bloom filters (ablation).** These are lookups of 1,000,000 keys that are not in the database:

| | data-block reads | throughput |
|---|---:|---:|
| no bloom filter | 2,341,795 | 21,344 ops/s |
| 10 bits/key bloom filter | **19,696 (−99.2%)** | **616,367 ops/s (28.9×)** |

**Against LevelDB** (same machine, same workloads):

| Workload | TinyLSM ops/s | LevelDB ops/s | ratio |
|---|---:|---:|---:|
| fill random | 92,696 | 181,583 | 0.51× |
| read random | 32,900 | 191,260 | 0.17× |
| read missing | 616,367 | 309,001 | 1.99× |
| YCSB-A (50% update) | 78,364 | 114,652 | 0.68× |
| YCSB-B (5% update) | 78,616 | 239,376 | 0.33× |
| YCSB-C (read only) | 78,016 | 326,664 | 0.24× |
| scan 100 | 2,297 | 41,877 | 0.05× |

Write amplification after fill random is 5.3×.

**Where the gap comes from.** TinyLSM writes at half of LevelDB's speed. Reads are 3–6× slower. The likely causes, which profiling has not yet confirmed, are a small block cache and scans that re-seek each level without prefetching. Both are listed under "Next" below.

## Design notes
- **WAL** records are length-prefixed and CRC32C-checked, so a torn tail write is detected and dropped on recovery.
- **SSTables** contain data blocks with a CRC each, a block index for binary search, and one bloom filter per file. A footer with a magic number guards against truncated files.
- **Compaction**: L0 files may overlap each other. From L1 down, each level is sorted and non-overlapping, and each level is 10× the size of the one above. A manifest records the live file set atomically, which makes compaction crash-safe.
- **Deletes** write tombstones. A tombstone is dropped only when compaction reaches the bottom level.

## Build and run
```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/tinylsm_tests                          # unit + DB tests (GoogleTest)
./build/crashtest /tmp/crashdb 10000           # randomized crash-recovery harness
bash bench/run_bench.sh && python bench/summarize.py
```

## Next
- Shared LRU block cache, and a merging iterator with prefetch for scans
- Redis-protocol (RESP) front end, so `redis-cli` can talk to it
