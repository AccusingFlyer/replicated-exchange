#!/usr/bin/env bash
# Streams a Nasdaq sample file, decompressed, to stdout without ever storing it.
#   fetch_itch.sh FILE.gz [MAX_COMPRESSED_BYTES]
# It is fetched in ranges so that a dropped connection repeats one range, not the whole file.
set -euo pipefail
url="https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/$1"
size=$(curl -sSfI --retry 5 "$url" | tr -d '\r' | sed -n 's/^[Cc]ontent-[Ll]ength: //p' | tail -1)
max=${2:-$size}
[ "$max" -lt "$size" ] && size=$max
chunk=$((64 * 1024 * 1024))
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
for ((at = 0; at < size; at += chunk)); do
  end=$((at + chunk - 1))
  [ $end -ge $size ] && end=$((size - 1))
  curl -sSf --retry 8 --retry-all-errors --retry-delay 5 -m 1200 -r $at-$end -o "$tmp" "$url"
  [ "$(stat -c %s "$tmp")" = $((end - at + 1)) ] || { echo "short range at $at" >&2; exit 1; }
  cat "$tmp"
done | gzip -dc
