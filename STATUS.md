# Status

Milestones 0 to 8 are done. What is left is one run in progress.

| # | Milestone | State |
|---|---|---|
| 0 | Repo, CMake, CI | done |
| 1 | Matching engine and reference engine | done |
| 2 | Raft core, simulator, planted bugs | done |
| 3 | Exchange on Raft, sessions, snapshots | done |
| 4 | TCP cluster, `kill -9` test | done |
| 5 | Nasdaq parser and validation | done |
| 6 | Profile and optimize | done |
| 7 | Final campaigns and benchmarks | all committed except the 5-hour campaign |
| 8 | README, study guide, resume bullets | done, will get the final campaign's numbers |

**In progress:** Actions workflow `campaign` at commit `570c612`, started 02:32 UTC on Dec 23, expected to end about 07:45 UTC.
Output goes to `final-campaign/` on the `results-inbox` branch.

**Next step:** copy it to `results/campaign/` and replace the campaign, kill and planted-bug numbers in `README.md` and
`docs/FAULT_REPORT.md` (between the HTML comment markers) and the bullets below. Until then they show the finished
60-minute campaign in `results/history/campaign-2`. If the campaign found a violation, fix it first.

## For the owner, tomorrow

- This session may push branches but not tags (HTTP 403), so the measured commit has no version tag. Results name the
  commit instead. Creating a `v1.0` release on commit `570c612` is optional.

## Resume bullets

<!-- BULLETS -->
- Built a C++20 matching engine processing 7.6M orders/sec at 621 ns p99 on one core, with zero heap allocations on the hot path
  (order flow derived from a real Nasdaq day; `results/nasdaq-bench/after_1.json`)
- Implemented Raft consensus from scratch across a 3-node cluster with exactly-once order execution, recovering from leader failure
  in 136.6 ms (median)  (100 kills; three processes on one machine, so do not say "three machines")
- Developed a deterministic simulator that ran 6.5M seeded crash and network partition scenarios with zero acknowledged orders
  lost, catching 12 of 12 planted bugs  (eleven planted, one a real bug put back)
- Replayed 268M real Nasdaq messages, matching the exchange's choice of resting order in 98.39% of 5.8M executions
<!-- /BULLETS -->

## Notes

- `emi.nasdaq.com` is blocked from the development workspace but reachable from GitHub Actions, so every step that needs
  Nasdaq data runs there.
