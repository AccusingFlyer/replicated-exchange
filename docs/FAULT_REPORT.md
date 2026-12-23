# Fault report

What was thrown at the system, what broke, and how we know the tests can notice.

## Final campaign

{{CAMPAIGN_TABLE}}

Every run checks the invariants listed in the [study guide](STUDY_GUIDE.md#7-the-simulator) after each step and at the
end, and every acknowledged request is compared with an independent reference engine. A campaign stops at the first
violation. This is evidence about the faults that were modelled. It does not show that the system is free of errors.

Reproduce any seed with `build/sim --seed N`; add `--trace 1` to see every message.

## Killing real processes

{{KILL_TABLE}}

Four of the five clients keep a ledger: each request removes exactly one unit from one order, and each reply must show
the exact remaining quantity. One lost or repeated request would make every later reply wrong. `kill -9` leaves the
operating system running, so this does not test power loss; the simulated disk does.

Recovery is the time from the kill to the first acknowledgement of a request sent after it. The election timeout, 100 to
200 ms, is most of it.

## Can the tests fail?

Each of these is a separate build of the simulator with one deliberate bug. Eleven were planted. The last,
`RETRANSMIT_STORM`, is a real bug that the simulator had found, put back.

{{BUG_TABLE}}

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
