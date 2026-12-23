# Status

The project is complete. All milestones are done and nothing is running.

| # | Milestone | State |
|---|---|---|
| 0 | Repo, CMake, CI | done |
| 1 | Matching engine and reference engine | done |
| 2 | Raft core, simulator, planted bugs | done |
| 3 | Exchange on Raft, sessions, snapshots | done |
| 4 | TCP cluster, `kill -9` test | done |
| 5 | Nasdaq parser and validation | done |
| 6 | Profile and optimize | done |
| 7 | Final campaigns and benchmarks | done, all measured at commit `570c612` |
| 8 | README, study guide, resume bullets | done |

## For the owner, tomorrow

- This session may push branches but not tags (HTTP 403), so the measured commit has no version tag. Results name the
  commit instead. Creating a `v1.0` release on commit `570c612` is optional.

## Resume bullets

<!-- BULLETS -->
- Built a C++20 matching engine processing 7.6M orders/sec at 621 ns p99 on one core, with zero heap allocations on the hot path
  (order flow derived from a real Nasdaq day; `results/nasdaq-bench/after_1.json`)
- Implemented Raft consensus from scratch across a 3-node cluster with exactly-once order execution, recovering from leader failure
  in 134.1 ms (median)  (300 kills; three processes on one machine, so do not say "three machines")
- Developed a deterministic simulator that ran 30.5M seeded crash and network partition scenarios with zero acknowledged orders
  lost, catching 12 of 12 planted bugs  (eleven planted, one a real bug put back)
- Replayed 268M real Nasdaq messages, matching the exchange's choice of resting order in 98.39% of 5.8M executions
<!-- /BULLETS -->

"Orders" in the first bullet means order commands: new orders, cancels and replaces, as they come in the feed. The raw files
behind every number are listed in `results/README.md`.

## Notes

- `emi.nasdaq.com` is blocked from the development workspace but reachable from GitHub Actions, so every step that needs
  Nasdaq data runs there.
