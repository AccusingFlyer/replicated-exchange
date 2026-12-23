# Status

| # | Milestone | State |
|---|---|---|
| 0 | Repo, CMake, CI | done |
| 1 | Matching engine and reference engine | done |
| 2 | Raft core and simulator, planted bugs | done |
| 3 | Exchange on Raft, sessions, snapshots | done |
| 4 | TCP cluster, `kill -9` test | done |
| 5 | Nasdaq parser and validation | full-day run done, 98.40% (5,729,527 of 5,822,741); final run at the tag pending |
| 6 | Profile and optimize | done; before/after on recorded flow running (`nasdaq-bench-1` on `results-inbox`) |
| 7 | Final campaigns and benchmarks | `campaign-2` running (60 min, started 00:51 UTC) to confirm the election fix |
| 8 | README, study guide, resume bullets | drafted; `{{...}}` markers wait for final numbers |

**Next step:** if `campaign-2` passes, tag `v1.0` on `main` and dispatch `campaign` (300 min), `bench`, `nasdaq`,
`nasdaq-bench` with `ref=v1.0` and names `final-*`. Copy the output from `results-inbox` into `results/`, write
`docs/FAULT_REPORT.md`, run `tools/make_charts.py`, and replace every `{{...}}` in README and the study guide.

Notes: `emi.nasdaq.com` is blocked from the development workspace but reachable from GitHub Actions, so every step
that needs Nasdaq data runs there.
