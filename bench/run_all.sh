#!/usr/bin/env bash
# Runs every local benchmark and writes JSON.  run_all.sh BUILD_DIR OUT_DIR [RUNS]
# Matching only, durable round trip and non-durable round trip are different things and go to different files.
set -euo pipefail
build=$1 out=$2 runs=${3:-5}
data=$(mktemp -d)
mkdir -p "$out"
"$build/engine_bench" --runs "$runs" --json "$out/matching_only.json"
"$build/fsync_bench" --dir "$data/f" --json "$out/fsync_alone.json"
for rate in 1000 5000 10000 20000 50000 100000 200000; do
  "$build/cluster_bench" "$build/rex_server" --fsync 1 --rate $rate --runs "$runs" --dir "$data/c" --json "$out/replicated_durable_$rate.json" || echo "rate $rate failed"
  "$build/cluster_bench" "$build/rex_server" --fsync 0 --rate $rate --runs "$runs" --dir "$data/c" --json "$out/replicated_not_durable_$rate.json" || echo "rate $rate failed"
done
if command -v valgrind > /dev/null; then
  valgrind --tool=cachegrind --cache-sim=yes --cachegrind-out-file=/dev/null "$build/engine_bench" --runs 1 --commands 1000000 --resting 200000 \
    2> "$out/cachegrind_simulated.txt" > /dev/null || true
fi
rm -rf "$data"
