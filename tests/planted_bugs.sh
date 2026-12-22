#!/usr/bin/env bash
# Runs every sim_bug_* binary until it catches its planted bug and writes a JSON table.
#   planted_bugs.sh BUILD_DIR OUT.json [MAX_SEEDS] [THREADS]
set -u
build=$1 out=$2 max=${3:-200000} threads=${4:-4}
tmp=$(mktemp -d)
missed=0
first=1
echo '[' > "$out"
for bin in "$build"/sim_bug_*; do
  bug=${bin##*/sim_bug_}
  if "$bin" --start 1 --seeds "$max" --threads "$threads" --expect-bug 1 --json "$tmp/r.json" > "$tmp/log" 2>&1; then
    caught=true
  else
    caught=false missed=$((missed + 1))
  fi
  seed=$(sed -n 's/.*"violation_seed": \([0-9]*\).*/\1/p' "$tmp/r.json")
  invariant=$(sed -n 's/.*"invariant": "\(.*\)".*/\1/p' "$tmp/r.json")
  [ $first = 1 ] || echo ',' >> "$out"
  first=0
  # Seeds start at 1 and all smaller seeds passed, so the failing seed is also the number of seeds needed.
  printf '  {"bug": "%s", "caught": %s, "seeds_needed": %s, "invariant": "%s"}' "$bug" $caught "${seed:-null}" "$invariant" >> "$out"
  printf '%-28s caught=%s seeds=%s  %s\n' "$bug" $caught "${seed:--}" "$invariant"
done
printf '\n]\n' >> "$out"
rm -rf "$tmp"
exit $((missed > 0))
