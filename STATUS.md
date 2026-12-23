# Status

| # | Milestone | State |
|---|---|---|
| 0 | Repo, CMake, CI | done |
| 1 | Matching engine and reference engine | done |
| 2 | Raft core and simulator, planted bugs | done |
| 3 | Exchange on Raft, sessions, snapshots | done |
| 4 | TCP cluster, `kill -9` test | done |
| 5 | Nasdaq parser and validation | full-day run done, 98.40% (5,729,527 of 5,822,741); final run at the tag pending |
| 6 | Profile and optimize | done |
| 7 | Final campaigns and benchmarks | measured commit `570c612`; workflows below |
| 8 | README, study guide, resume bullets | drafted; `{{...}}` markers wait for final numbers |

**Actions runs**, all with input `ref=570c6121d71d7a4e7873d0060ff6f89f96bc5a41`, results in `final-*` on the `results-inbox` branch. If one is missing there
and not running, dispatch it: `bench` (started 02:10 UTC), `campaign` (300 min, starts once `final-bench` looks right; expected
to end about 07:00 UTC), `nasdaq`, then `nasdaq-bench` (before=d0454aa).

**Next step:** when `final-bench`, `final-nasdaq` and `final-nasdaq-bench` have arrived, copy them into `results/`, run
`tools/make_charts.py`, and replace every `{{...}}` in README and the study guide. Write `docs/FAULT_REPORT.md` when
`final-campaign` arrives. Then check a clean clone, merge, and cancel remaining check-ins.

## For the owner, tomorrow

- This session may push branches but not tags (HTTP 403), so the measured commit has no `v1.0` tag yet. All results name
  the commit instead. Creating the tag is optional.

Notes: `emi.nasdaq.com` is blocked from the development workspace but reachable from GitHub Actions, so every step
that needs Nasdaq data runs there.
