"""Median-of-trials summary of results/bench_raw.jsonl -> results/bench_summary.md (+ prints it)."""
import json
import statistics
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
rows = [json.loads(l) for l in (ROOT / "results/bench_raw.jsonl").read_text().splitlines() if l.strip()]
# Keep only trials that finished every (engine, bloom, workload) cell, so medians compare like with like.
cells = {(r["engine"], r["bloom_bits"], r["workload"]) for r in rows}
complete = [t for t in sorted({r["trial"] for r in rows})
            if {(r["engine"], r["bloom_bits"], r["workload"]) for r in rows if r["trial"] == t} == cells]
rows = [r for r in rows if r["trial"] in complete]

by = defaultdict(list)
for r in rows:
    by[(r["engine"], r["bloom_bits"], r["workload"])].append(r)

def med(key, engine, bloom, wl):
    vals = [r[key] for r in by[(engine, bloom, wl)] if key in r]
    return statistics.median(vals) if vals else None

workloads = ["fillrandom", "readrandom", "readmissing", "ycsb_a", "ycsb_b", "ycsb_c", "scan100"]
lines = ["| Workload | TinyLSM ops/s | LevelDB ops/s | TinyLSM / LevelDB | TinyLSM p99 (us) | LevelDB p99 (us) |",
         "|---|---:|---:|---:|---:|---:|"]
for wl in workloads:
    t, l = med("ops_per_sec", "tinylsm", 10, wl), med("ops_per_sec", "leveldb", 10, wl)
    tp, lp = med("p99_us", "tinylsm", 10, wl), med("p99_us", "leveldb", 10, wl)
    lines.append(f"| {wl} | {t:,.0f} | {l:,.0f} | {t / l:.2f}x | {tp:.1f} | {lp:.1f} |")

# Bloom filter ablation on missing-key reads (block reads are cumulative per run: take the delta)
def delta_block_reads(bloom):
    out = []
    for trial in sorted({r["trial"] for r in rows}):
        rs = {r["workload"]: r for r in rows if r["engine"] == "tinylsm" and r["bloom_bits"] == bloom and r["trial"] == trial}
        out.append(rs["readmissing"]["block_reads"] + rs["readmissing"]["cache_hits"]
                   - rs["readrandom"]["block_reads"] - rs["readrandom"]["cache_hits"])
    return statistics.median(out)

with_b, without_b = delta_block_reads(10), delta_block_reads(0)
ops_with, ops_without = med("ops_per_sec", "tinylsm", 10, "readmissing"), med("ops_per_sec", "tinylsm", 0, "readmissing")
wa = med("write_amp", "tinylsm", 10, "fillrandom")
n = rows[0]["ops"]
lines += ["",
          f"Bloom filters (missing-key reads, {n:,} lookups): data-block accesses {without_b:,.0f} -> {with_b:,.0f} "
          f"({100 * (1 - with_b / without_b):.1f}% fewer); throughput {ops_without:,.0f} -> {ops_with:,.0f} ops/s "
          f"({ops_with / ops_without:.1f}x).",
          f"Write amplification after fillrandom (WAL + flush + compaction bytes / user bytes): {wa:.2f}x."]
text = "\n".join(lines)
(ROOT / "results/bench_summary.md").write_text(text + "\n")
print(text)
