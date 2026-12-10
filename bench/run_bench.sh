#!/usr/bin/env bash
# 3 alternating trials per engine on identical workloads; raw JSON lines in results/.
set -euo pipefail
cd "$(dirname "$0")/.."
NUM=${NUM:-1000000}
DIR=${BENCH_DIR:-${TEMP:-/tmp}/tinylsm_bench}
OUT=results/bench_raw.jsonl
mkdir -p results && : > "$OUT"
for trial in 1 2 3; do
  for engine in tinylsm leveldb; do
    ./build/bench --engine=$engine --num=$NUM --dir="$DIR" | sed "s/^{/{\"trial\": $trial, \"bloom_bits\": 10, /" >> "$OUT"
  done
  ./build/bench --engine=tinylsm --num=$NUM --bloom_bits=0 --dir="$DIR" | sed "s/^{/{\"trial\": $trial, \"bloom_bits\": 0, /" >> "$OUT"
done
rm -rf "$DIR"
echo "wrote $(wc -l < "$OUT") lines to $OUT"
