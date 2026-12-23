# Decisions

One or two lines each: what was chosen, and why the alternative lost.

## Engine
- **Sorted array per book side, best price last.** Most activity is near the best price, so inserts and searches touch the end of one contiguous array. A `std::map` allocates and chases pointers; a direct price ladder wastes memory across thousands of symbols.
- **Sender-chosen 64-bit order ids, unique among resting orders.** The Nasdaq replay needs feed ids to pass straight through. An id may be reused once its order is gone.
- **At a capacity limit the order still trades; only an unstorable remainder is canceled.** Rejecting up front would refuse orders that never needed storage.
- **Replace always loses queue priority; a partial cancel keeps it.** Same as Nasdaq's rules, and it keeps replace equal to cancel plus new.
- **Self-trade prevention is out of scope.** The engine has no notion of beneficial owner.
- **Events have no hidden padding**, so "byte-identical" is a `memcmp`, not a field-by-field comparison.

## Consensus
- **The Raft core and the replica do no I/O.** The simulator then tests the code that runs in the server, not a model of it.
- **The core holds back every message that promises something about its disk** until the driver confirms the write. Leaving that rule to each driver means writing it, and getting it wrong, twice.
- **Leader sends entries before its own fsync finishes** and counts its own copy only once durable. This is safe (Raft thesis 10.2.1) and overlaps the disk writes of leader and followers.
- **Pre-vote and check-quorum.** A node returning from a partition does not depose a working leader, and a leader without a majority stops accepting orders.
- **Reads go through the log**, so they are linearizable with no extra argument. ReadIndex would be cheaper, but reads are not this system's bottleneck. Per-node statistics are labelled possibly stale.
- **Heartbeats are answered at once even while the disk is busy**, with a reply that promises nothing about stored entries. Found by the first cluster benchmark on GitHub's runners: a disk stall longer than the election timeout made the leader step down, turning a slow disk into an outage.
- **Snapshots are staggered across nodes, and old log entries are freed 64 at a time.** Together they caused pauses of about 40 ms on all three nodes at once (development machine, 50,000 requests per second).
- **Snapshots are one message.** Chunking matters for gigabytes; this state is megabytes.
- **Append messages carry a round number.** Found necessary by the simulator: without it, a reordering network set off a retransmission storm.
- **Election timeouts double after repeated failures, until a commit is seen.** A long campaign found clusters whose disks were slower than their timeout: every candidate gave up just before its votes arrived. Raft assumes this away; one mis-set parameter should not stop an exchange for good.
- **Membership changes are out of scope.**

## Storage
- **One append-only file per generation; a snapshot starts a new file.** Old files go only after the new one and its directory entry are synced. No rename step, no separate snapshot and log to keep consistent.
- **Recovery rewrites state into a fresh file** instead of truncating a torn tail, so the crash-during-recovery case is the same code as the snapshot case.
- **Log files are extended with zeros in 1 MiB steps.** Syncing a file that has just grown also commits its new size to the filesystem journal. Writing over existing bytes avoids that and halved the median sync time on the development machine.
- **A failed fsync ends the process.** The kernel may have dropped the dirty pages, so retrying can report success for lost data.

## Exactly-once execution
- **Client sessions with contiguous sequence numbers.** The server keeps the last N results per client, and a client never has more than N requests outstanding, so a retry always finds its result.
- **Results are fixed-size summaries with a digest of every event**, because one order can cause any number of fills and all of them would have to be stored for retries.
- **The leader answers retries of executed requests directly and ignores retries already in its log.** Found necessary by the simulator: retries used to grow the log faster than a slow network drained it.
- **Sessions never expire.** Expiry needs a replicated clock; the table is bounded and refuses new clients when full.

## Processes
- **Three threads: network, engine, log.** One slow fsync then delays acknowledgements but not heartbeats or replication.
- **Blocking wake-ups with optional spinning.** The benchmark machines have 4 virtual CPUs for three nodes and a client, so permanent spinning would starve the others.

## Simulator
- **State-aware faults.** Purely random crashes almost never hit the windows behind Figure 8 or a forgotten vote (several minutes of runs found neither). Crashing nodes right after they vote or win finds both within a few thousand seeds.

## Performance
- **Expanding search from the best price, then bisection.** Profiling put 40% of instructions and 62% of simulated last-level read misses in the linear scan it replaced.
- **2 MiB pages for order nodes, levels and the id index only.** The per-side price arrays stay on 4 KiB pages, because most of that space is never touched and huge pages would commit all of it.
- **`apply_batch` prefetches id lookups six commands ahead.** It is a throughput figure and is reported separately from one-at-a-time matching.

## Publishing
- **The benchmark workflow runs on three separate runners, and all three are published.** GitHub assigns machines whose CPUs and disks differ several-fold. The headline is the run with the middle durable p99 at 10,000 requests per second, a rule chosen after seeing the first run (which was a fast machine) and before the other two.
