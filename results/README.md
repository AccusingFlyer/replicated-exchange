# Results

Raw output of the runs that the documentation quotes. Each folder has `env.json` or `env_*.json` with commit, CPU, core
count, OS, compiler and flags. Workload, seed and run count are in the result files.

| Folder | What | Commit |
|---|---|---|
| `bench-1`, `bench-2`, `bench-3` | the same benchmarks on three different runners: matching only, durable round trip, non-durable round trip, `fsync` alone. `bench-3` is the headline (rule in `docs/DECISIONS.md`) | `570c612` |
| `nasdaq` | full-day replay: `validate.json` against the exchange's choices, `book.json` applying the feed as it is | `570c612` |
| `nasdaq-bench` | matching only, before and after optimization, on order flow derived from the Nasdaq day (`synthetic/`: on synthetic flow) | `d0454aa` and `570c612` |
| `campaign` | final fault simulation (5 hours on each of three runners), planted bugs, repeated leader kills | `570c612` |
| `history` | runs that found problems: the early campaign that stopped on a real bug, the clean one after the fix, the cluster benchmark before the disk-stall fix, the first profile | in each file |

"Matching only", "durable" and "not durable" are three different measurements. Do not compare them with each other as if
they were one. Cache figures named `cachegrind_simulated` or `callgrind` are simulated, not measured by hardware.
