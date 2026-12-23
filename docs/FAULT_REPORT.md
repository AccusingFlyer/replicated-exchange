# Fault report

What was thrown at the system, what broke, and how we know the tests can notice.

## Final campaign

<!-- CAMPAIGN_TABLE -->
Commit `570c612`, source `results/campaign`.

| | |
|---|---|
| Seeds | 30,555,158, in 3 shards starting at 1, 1,000,000,001, 2,000,000,001 |
| Simulated time | 35,812 hours |
| Node crashes | 375,566,413, of which 250,372,692 power losses and 43,856,245 in the middle of a disk operation |
| Crashes aimed at a vote or a fresh leader | 103,183,695 |
| Partitions | 102,971,348 two-way, 144,821,182 one-way |
| Messages | 383,376,590,049 sent, 9,326,047,148 dropped, 9,320,914,309 duplicated, 7,452,103,868 blocked by partitions |
| Unsynced data lost | 5,113,358,932 bytes, 31,751,014 torn log tails, 130,971,460 lost directory changes |
| Terms with a leader | 139,831,795 |
| Snapshots received by followers | 8,189,467 |
| Requests acknowledged | 5,725,147,813, of which 3,606,245,792 while faults were active |
| Duplicate requests that reached the state machine and were not executed again | 37,165,247 |
| Runs in which nothing was acknowledged during faults | 10,175,013 (all of them recovered and finished afterwards) |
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
Three server processes on one machine, about 5,000 requests per second from five clients. Commit `570c612`.

| | |
|---|---|
| Leader kills (`kill -9`) | 300 |
| Requests acknowledged | 1,730,495 |
| Lost / executed twice | 0 / 0 |
| Recovery | median 134.1 ms, min 102.0 ms, max 314.1 ms |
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
| `ACK_BEFORE_DURABLE` | votes and acknowledges before its own disk write finished | yes | 2 | leader completeness |
| `ALWAYS_TRUNCATE` | a late append cuts off entries that already match | yes | 3 | leader completeness |
| `COMMIT_PAST_MATCH` | a follower commits entries the leader has not confirmed | yes | 45 | state machine safety |
| `FIGURE8` | commits an old-term entry by counting replicas | yes | 932 | leader completeness |
| `FORGET_VOTE` | forgets its vote after a restart | yes | 324 | election safety |
| `IGNORE_CHECKSUM` | trusts torn log records | yes | 76 | log matching |
| `NO_DEDUP` | executes retried requests again | yes | 1 | stable result |
| `RETRANSMIT_STORM` | resends the whole window for every late rejection | yes | 56 | progress |
| `SKIP_FSYNC` | reports writes as durable without syncing | yes | 2 | leader completeness |
| `SNAPSHOT_DROPS_SUFFIX` | installing a snapshot discards acknowledged later entries | yes | 203 | progress |
| `SNAPSHOT_WITHOUT_SESSIONS` | snapshots leave out client sessions | yes | 3 | identical state |
| `VOTE_IGNORES_LOG` | votes for candidates with an outdated log | yes | 3 | leader completeness |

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
