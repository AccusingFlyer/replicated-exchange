# Engineering rules

- C++20, CMake, no runtime dependencies. No existing matching-engine, Raft or consensus library.
- The matching engine and Raft core are deterministic: no wall clock, randomness (seeds are inputs), pointer
  order or hash iteration order may influence output. No floating point for prices or quantities.
- The Raft core does no I/O, uses no threads and reads no clock. Inputs in, actions out. The simulator and the
  real server run the same core.
- Never weaken an invariant, skip a seed or raise a tolerance to make a test pass. Find the cause. If the test
  was wrong, explain why in the commit.
- Every published number traces to a file in `results/` with commit, CPU, cores, OS, compiler, flags, workload,
  seed and run count. Never estimate or round up.
- Never mix these numbers: matching only (one process); replicated with fsync on a majority; replicated without
  fsync (not durable).
- The cluster is three processes on one machine. Never describe it otherwise.
- "Zero orders lost" is always stated with the number of runs and faults tested. Do not write "proven" or
  "guaranteed" about the system.
- Never commit, upload or cache Nasdaq data, not even a sample. Publish computed statistics only.
- ASan + UBSan on everything, TSan on threaded code.
- No heap allocation on the matching hot path after construction (enforced by a test).
- Work reaches `main` through a pull request after CI is green. No force-push to `main`.
- Keep `STATUS.md` current. Log technical choices in `docs/DECISIONS.md` in one or two lines.
