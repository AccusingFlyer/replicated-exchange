# Fault report

What was thrown at the system, what broke, and how we know the tests can notice.

## Final campaign

<!-- CAMPAIGN_TABLE -->
Commit `4f9433b`, source `results/history/campaign-2`.

| | |
|---|---|
| Seeds | 6,556,422, in 3 shards starting at 20,000,000,000, 21,000,000,000, 22,000,000,000 |
| Simulated time | 7,695 hours |
| Node crashes | 80,472,063, of which 53,648,818 power losses and 9,414,875 in the middle of a disk operation |
| Crashes aimed at a vote or a fresh leader | 22,028,000 |
| Partitions | 22,089,438 two-way, 30,978,858 one-way |
| Messages | 82,534,803,133 sent, 2,003,720,536 dropped, 2,002,416,031 duplicated, 1,597,000,137 blocked by partitions |
| Unsynced data lost | 1,110,589,241 bytes, 6,829,530 torn log tails, 27,849,282 lost directory changes |
| Terms with a leader | 30,056,715 |
| Snapshots received by followers | 1,260,069 |
| Requests acknowledged | 1,229,926,614, of which 775,192,895 while faults were active |
| Duplicate requests that reached the state machine and were not executed again | 8,152,818 |
| Runs in which nothing was acknowledged during faults | 2,158,290 (all of them recovered and finished afterwards) |
| **Acknowledged requests lost** | **0** |
| **Requests executed twice** | **0** |
| **Invariant violations** | **0** |
<!-- /CAMPAIGN_TABLE -->

Every run checks the invariants listed in the [study guide](STUDY_GUIDE.md#7-the-simulator) after each step and at the
end, and every acknowledged request is compared with an independent reference engine. A campaign stops at the first
violation. This is evidence about the faults that were modelled. It does not show that the system is free of errors.

About a third of the runs acknowledged nothing while faults were active: their seeds drew faults so dense that no leader
lasted. They still test safety and recovery, but not acknowledged orders under fire. The other two thirds do that.

Reproduce any seed with `build/sim --seed N`; add `--trace 1` to see every message.

## Killing real processes

<!-- KILL_TABLE -->
Three server processes on one machine, about 5,000 requests per second from five clients. Commit `4f9433b`.

| | |
|---|---|
| Leader kills (`kill -9`) | 100 |
| Requests acknowledged | 582,875 |
| Lost / executed twice | 0 / 0 |
| Recovery | median 136.6 ms, min 101.4 ms, max 262.7 ms |
<!-- /KILL_TABLE -->

Four of the five clients keep a ledger: each request removes exactly one unit from one order, and each reply must show
the exact remaining quantity. One lost or repeated request would make every later reply wrong. `kill -9` leaves the
operating system running, so this does not test power loss; the simulated disk does.

Recovery is the time from the kill to the first acknowledgement of a request sent after it. The election timeout, 100 to
200 ms, is most of it.

## Can the tests fail?

Each of these is a separate build of the simulator with one deliberate bug. Eleven were planted. The last,
`RETRANSMIT_STORM`, is a real bug that the simulator had found, put back.

<!-- BUG_TABLE -->
| Bug | What it does | Caught | Seeds needed | Invariant that noticed |
|---|---|---|---:|---|
| `ACK_BEFORE_DURABLE` | votes and acknowledges before its own disk write finished | yes | 11 | leader completeness |
| `ALWAYS_TRUNCATE` | a late append cuts off entries that already match | yes | 3 | progress |
| `COMMIT_PAST_MATCH` | a follower commits entries the leader has not confirmed | yes | 28 | state machine safety |
| `FIGURE8` | commits an old-term entry by counting replicas | yes | 240 | leader completeness |
| `FORGET_VOTE` | forgets its vote after a restart | yes | 667 | election safety |
| `IGNORE_CHECKSUM` | trusts torn log records | yes | 407 | log matching |
| `NO_DEDUP` | executes retried requests again | yes | 1 | stable result |
| `RETRANSMIT_STORM` | resends the whole window for every late rejection | yes | 56 | progress |
| `SKIP_FSYNC` | reports writes as durable without syncing | yes | 2 | leader completeness |
| `SNAPSHOT_DROPS_SUFFIX` | installing a snapshot discards acknowledged later entries | yes | 2,219 | progress |
| `SNAPSHOT_WITHOUT_SESSIONS` | snapshots leave out client sessions | yes | 3 | identical state |
| `VOTE_IGNORES_LOG` | votes for candidates with an outdated log | yes | 2 | leader completeness |

Seeds are tried in order from 1, so "seeds needed" is also the seed that reproduces it.
<!-- /BUG_TABLE -->

Two of them, `FIGURE8` and `FORGET_VOTE`, were **not** caught by the first version of the simulator in several minutes of
running. That led to faults that look at the state of the cluster: crash a node right after it votes, or cut off a new
leader and crash it before it has committed anything.

## Violations found and fixed

| Found by | Problem | Fix |
|---|---|---|
| review while writing | A delayed snapshot would have discarded later entries that the node had already acknowledged | Keep the log if it already contains the snapshot's last entry. Kept as planted bug `SNAPSHOT_DROPS_SUFFIX` |
| simulator, seed 5 (at that time) | **Retransmission storm.** On a reordering network, each early message caused a rejection, and a late success after it resent the whole window | Appends carry a round number; answers from before the last rewind are ignored |
| simulator, seed 61 (at that time) | Retries of waiting requests were added to the log again and again, faster than a slow network drained it | The leader ignores retries that are already in its log and answers executed ones directly |
| campaign, 3 of 1.29 million seeds: 570759, 1000548101, 2000173341 at commit `692cede` | **Elections that never end.** With disks slower than the election timeout, every candidate gave up just before winning | Timeouts double after repeated failures until something commits |
| directed test of that fix | The first version of the fix reset the timeout too early | Reset on a commit, not on hearing a leader |
| benchmark on a GitHub runner | **Slow disk taken for a dead cluster.** Followers answered heartbeats only after their disk caught up, so the leader stepped down | Answer at once, promising nothing about stored entries |
| `kill -9` test, first run | The server exited with an error on shutdown: `errno` was overwritten before it was checked | Check it first |

Wrong tests, fixed as such. No invariant was relaxed.

| Symptom | Cause |
|---|---|
| "Log matching" violation, seed 110 | A weak hash in the checker gave two different positions the same key |
| "Progress" violation, seed 3225 | The simulated client ignored the leader's address during a short pause, which the real client does not |
| Leader kills with 2 ms "recovery" | The test killed a node that had just stopped being leader. It now asks the nodes first |
| Kill test sent about 7 times the intended load | A 32-bit overflow in its pacing |
