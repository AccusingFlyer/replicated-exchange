# Status

| # | Milestone | State |
|---|---|---|
| 0 | Repo, CMake, CI | done |
| 1 | Matching engine and reference engine | done |
| 2 | Raft core and simulator, planted bugs | done |
| 3 | Exchange on Raft, sessions, snapshots | done |
| 4 | TCP cluster, `kill -9` test | done |
| 5 | Nasdaq parser and validation | code done, waiting for a real-data run |
| 6 | Profile and optimize | not started |
| 7 | Final campaigns and benchmarks | not started |
| 8 | README, study guide, resume bullets | not started |

**Next step:** run the `nasdaq` workflow with a small `max_bytes`, then for the whole day; start a `campaign`.
Results arrive on the `results-inbox` branch.

Notes: `emi.nasdaq.com` is blocked from the development workspace but reachable from GitHub Actions, so every step
that needs Nasdaq data runs there.
