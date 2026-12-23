#!/usr/bin/env bash
# Copies a directory into NAME/ on the results-inbox branch.  push_results.sh DIR NAME
# Used by workflows; nothing but computed statistics and logs may go through here.
set -euo pipefail
dir=$(realpath "$1") name=$2 branch=results-inbox
work=$(mktemp -d)
url=$(git remote get-url origin)
auth=$(git config --get-all http.https://github.com/.extraheader || true)
git init -q "$work" && cd "$work"
git remote add origin "$url"
[ -n "$auth" ] && git config http.https://github.com/.extraheader "$auth"
git config user.name "github-actions[bot]"
git config user.email "41898282+github-actions[bot]@users.noreply.github.com"
for attempt in 1 2 3 4 5 6; do
  if git fetch -q --depth 1 origin $branch 2>/dev/null; then
    git checkout -q -B $branch FETCH_HEAD
  else
    git checkout -q --orphan $branch
  fi
  mkdir -p "$name" && cp -r "$dir"/. "$name"/
  git add -A && git commit -q -m "Results: $name" || exit 0
  git push -q origin $branch && exit 0
  git checkout -q --detach && git branch -q -D $branch
  sleep $((attempt * 5))
done
exit 1
