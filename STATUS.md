# Status

| # | Milestone | State |
|---|---|---|
| 0 | Repo, CMake, CI | done |
| 1 | Matching engine and reference engine | done |
| 2 | Raft core and simulator | next |

**Next step:** write `include/rex/raft.hpp` (I/O-free core), then `sim/`.

Notes: `emi.nasdaq.com` is blocked from the development workspace but reachable from GitHub Actions
(`probe` workflow), so every step that needs Nasdaq data runs there.
