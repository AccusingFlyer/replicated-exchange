#!/usr/bin/env bash
# Prints the environment a result was measured in, as JSON.  env_json.sh [CXX] [FLAGS]
cxx=${1:-g++}
flags=${2:--O3 -DNDEBUG}
cat <<EOF
{
  "commit": "$(git rev-parse HEAD)",
  "tag": "$(git describe --tags --exact-match 2>/dev/null || true)",
  "date_utc": "$(date -u +%Y-%m-%dT%H:%M:%SZ)",
  "cpu": "$(sed -n 's/^model name[^:]*: //p' /proc/cpuinfo | head -1)",
  "logical_cpus": $(nproc),
  "memory_kb": $(sed -n 's/^MemTotal: *\([0-9]*\).*/\1/p' /proc/meminfo),
  "os": "$(. /etc/os-release && echo "$PRETTY_NAME"), kernel $(uname -r)",
  "compiler": "$($cxx --version | head -1)",
  "flags": "$flags",
  "runner": "${GITHUB_ACTIONS:+GitHub Actions standard runner, run $GITHUB_RUN_ID}"
}
EOF
