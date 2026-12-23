# Status

| # | Milestone | State |
|---|---|---|
| 0 | Repo, CMake, CI | done |
| 1 | Matching engine and reference engine | done |
| 2 | Raft core and simulator, planted bugs | done |
| 3 | Exchange on Raft, sessions, snapshots | done |
| 4 | TCP cluster, `kill -9` test | done |
| 5 | Nasdaq parser and validation | first full-day run done, 98.40% (5,729,527 of 5,822,741); final run at the tag pending |
| 6 | Profile and optimize | three optimizations merged; before/after on recorded flow running |
| 7 | Final campaigns and benchmarks | workflows `campaign`, `bench`, `nasdaq`, `nasdaq-bench` ready |
| 8 | README, study guide, resume bullets | in progress |

**Next step:** tag `v1.0`, start the four workflows with `ref=v1.0`, copy their output from the `results-inbox` branch
into `results/`, then fill README, `docs/FAULT_REPORT.md` and `docs/STUDY_GUIDE.md` from those files.

Notes: `emi.nasdaq.com` is blocked from the development workspace but reachable from GitHub Actions, so every step
that needs Nasdaq data runs there.
