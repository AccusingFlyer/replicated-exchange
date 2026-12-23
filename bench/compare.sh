#!/usr/bin/env bash
# Builds engine_bench at two commits and runs both on the same input, alternating to spread out machine noise.
#   compare.sh BEFORE AFTER OUT_DIR [engine_bench arguments...]
set -euo pipefail
before=$1 after=$2 out=$3
shift 3
mkdir -p "$out"
root=$(git rev-parse --show-toplevel)
for side in before after; do
  dir=$(mktemp -d)
  git -C "$root" worktree add -q --detach "$dir" "${!side}"
  cmake -S "$dir" -B "$dir/build" > /dev/null
  cmake --build "$dir/build" --target engine_bench > /dev/null
  cp "$dir/build/engine_bench" "$out/bench_$side"
  git -C "$root" rev-parse "${!side}^{commit}" > "$out/$side.commit"
  git -C "$root" worktree remove --force "$dir"
done
for pass in 1 2; do
  for side in before after; do
    "$out/bench_$side" "$@" --json "$out/${side}_$pass.json" > /dev/null
  done
done
rm "$out"/bench_*
