# Study guide

For a reader who knows arrays, hash tables, linked lists and Big-O, but has not worked with networks, consensus or
low-latency C++. Read it with the code open. Every snippet is from this repository, sometimes shortened.

1. [The two ideas](#1-the-two-ideas)
2. [The matching engine](#2-the-matching-engine)
3. [Checking the engine](#3-checking-the-engine)
4. [Raft](#4-raft)
5. [Storage](#5-storage)
6. [Exactly-once execution](#6-exactly-once-execution)
7. [The simulator](#7-the-simulator)
8. [The server](#8-the-server)
9. [The life of one order](#9-the-life-of-one-order)
10. [The bottleneck story](#10-the-bottleneck-story)
11. [The best bug the simulator found](#11-the-best-bug-the-simulator-found)
12. [Validation against Nasdaq](#12-validation-against-nasdaq)
13. [Decisions and what they beat](#13-decisions-and-what-they-beat)
14. [Forty interview questions](#14-forty-interview-questions)
15. [Five exercises](#15-five-exercises)

---

## 1. The two ideas

**What an exchange does.** People send *orders*: "buy 100 shares at up to $10.05" or "sell 50 at $10.07 or more". Orders
that cannot trade yet wait in the *order book*. When a new order arrives that can trade, the exchange must choose which
waiting order it trades with. The usual rule is **price-time priority**: the best price first, and among equal prices the
one that has waited longest. The program that does this is the *matching engine*.

A tiny example. Sellers are waiting: A wants $10.07 for 50 (arrived first), B wants $10.06 for 30, C wants $10.07 for 40
(arrived last). A buyer sends "buy 100 at up to $10.07". The buyer gets 30 from B (best price), 50 from A (older at
$10.07), then 20 from C. C keeps waiting with 20.

**Why copies.** If the machine holding the book dies, an exchange cannot say "we forgot your orders". So we keep three
copies on three nodes. The difficulty is keeping them *identical* while machines crash and messages get lost.

**What Raft does.** The matching engine is *deterministic*: the same orders in the same sequence always give the same
book. So the nodes do not need to agree on the book. They only need to agree on **the sequence of orders**, a log. That
is *state machine replication*, and Raft is an algorithm for agreeing on a log:

- One node is the **leader**. Clients send orders to it. It gives each order a position in the log and copies it to the
  others.
- Once a **majority** (two of three) has an entry safely on disk, the entry is *committed*. It can never be lost as long
  as a majority of the disks survive.
- If the leader dies, the others notice the silence and **elect** a new one. Any two majorities of three nodes share a
  node, so the new leader's voters include someone who has every committed entry.

That last sentence is the heart of the algorithm. Everything else is about making it hold.

---

## 2. The matching engine

Files: `include/rex/types.hpp`, `book.hpp`, `engine.hpp`.

### The data structures

```
 id index (hash table)          orders (one big array)             levels (one big array)
 order id -> slot       ---->   slot: id, qty, prev, next  <--->   price, total qty, head, tail
                                                                       ^
 side (per symbol, buy or sell): sorted array of (price, level) -------+     best price at the END
```

- Orders at one price form a doubly linked list. New orders join at the tail; matching takes from the head. That *is*
  time priority.
- "Linked list" normally means slow memory allocation. Here the links are array positions, and all nodes come from one
  array reserved at start-up. This is an **intrusive list in a slab**.
- Each side is a sorted array of prices. Because the best price is at the end, adding or removing near the best price
  moves few elements.

```cpp
struct Order {
  OrderId id;
  Qty qty;
  std::uint32_t prev, next;  // neighbours in the level's FIFO; `next` also links the free list
  std::uint32_t level;
  Price price;
  std::uint32_t symbol_side;  // symbol << 1 | side
};
static_assert(sizeof(Order) == 32);
```

32 bytes means two orders share one 64-byte **cache line**, the unit in which a CPU moves memory. 32-bit positions
instead of 64-bit pointers are what makes it fit.

### Matching

```cpp
while (qty > 0) {
  const std::uint32_t l = book_.best(sym, opposite(side));
  if (l == BookStore::kNil) break;                 // nothing on the other side
  const Price price = book_.level(l).price;
  if (!crosses(side, limit, price)) break;         // best price not good enough
  const std::uint32_t slot = book_.level(l).head;  // oldest order at that price
  ...
}
```

The whole rule is in two lines: `best(...)` is price priority and `.head` is time priority.

One trick avoids writing everything twice. For buyers a higher price is better; for sellers a lower one. The array
stores a *key* that always grows as the price gets better: the price itself for buys, and `~price` (all bits flipped) for
sells. One code path then serves both sides.

### Order types

| Type | Meaning |
|---|---|
| Limit | trade what you can, the rest waits |
| IOC (immediate or cancel) | trade what you can, cancel the rest |
| FOK (fill or kill) | trade everything or nothing, so check the available quantity *before* touching the book |
| Post-only | rejected if it would trade now; for people who want to wait in the queue |

### Capacity

Everything has a fixed size, so everything can fill up. The rule is: an order may still trade when the book is full, and
only a remainder that has nowhere to wait is cancelled, with a reason. A limit that is not decided on purpose is a crash
or a wrong answer waiting for a busy day.

### Determinism

`apply()` reads its arguments and its own state, and nothing else. No clock, no random numbers, no iteration over a hash
table, no floating point. Results do not even depend on which slot an order occupies, which matters because a node that
restarts from a snapshot has its orders in different slots.

---

## 3. Checking the engine

**Differential fuzzing** (`tests/engine_fuzz.cpp`). `reference_engine.hpp` is a second engine written to be obviously
right: `std::map` of prices to `std::list` of orders, no tricks. Both get the same random commands, and every event must
be identical byte for byte. It is unlikely that two such different programs contain the same mistake.

The fuzzer also checks that it *reached* every outcome: if no order ever hit the capacity limit, the test fails, because
then it was not testing capacity.

**Allocation test** (`tests/alloc_test.cpp`). It replaces `malloc` and `free` with counting versions, first proves that
the counter works, and then requires zero calls during two million commands.

---

## 4. Raft

File: `include/rex/raft.hpp`. The paper is short and readable: <https://raft.github.io/raft.pdf>. Figure 2 is the
algorithm.

### Terms and votes

Time is divided into numbered **terms**. Each term has at most one leader. A node that hears nothing from a leader for a
while becomes a *candidate*: it increases the term, votes for itself and asks the others. Rules for granting a vote:

```cpp
const bool grant = (hs_.vote == 0 || hs_.vote == m.from) && role_ == Role::Follower && up_to_date(m);
```

1. **One vote per term.** Two leaders in a term would need two majorities, and so a node that voted twice.
2. **The candidate's log must be at least as up to date as mine.** That is what guarantees that a new leader has every
   committed entry.

The vote must be on disk *before* it is sent. Otherwise a node could vote, crash, forget, and vote again in the same term.

Election timeouts are random, so usually one node starts first and wins. There are two additions to the basic algorithm:

- **Pre-vote.** Before increasing the term, a node asks "would you vote for me?". A node that was cut off would otherwise
  come back with a huge term number and depose a healthy leader.
- **Check-quorum.** A leader that cannot hear a majority steps down, so its clients look elsewhere.

### Copying the log

The leader sends `Append` messages: "after entry 41, which had term 7, comes this". The follower accepts only if its own
entry 41 has term 7. By induction, if two logs agree at one entry, they agree on everything before it. If the check
fails, the follower says where to retry from, and the leader steps back.

The leader does not wait for each answer before sending more. That is **pipelining**.

### Committing, and Figure 8

An entry is committed once a majority has it on disk, *with one exception* that surprises everyone:

```cpp
// An old-term entry on a majority can still be overwritten (Figure 8), so only count current-term ones.
if (term_at(n) != hs_.term) return;
```

The story, with nodes S1, S2 and S3:

1. S1 leads term 2, writes entry X only to its own disk, and crashes.
2. S3 leads term 3 with S2's vote, writes entry Y only to its own disk, and crashes.
3. S1 returns, leads term 4, and copies X to S2. X is now on two of three nodes. Is it committed?
4. **No.** If S1 crashes now, S3 can win: its last entry has term 3, newer than X's term 2, so S2 votes for it. S3 then
   overwrites X with Y.

If S1 had told a client "your order X is done" at step 3, the exchange would have lied. If S1 first gets one entry of its
own term 4 onto a majority, S3 can no longer win, and X becomes safe together with it. That is why a new leader
immediately appends an empty entry.

### The core does no input or output

`Raft` never opens a socket, writes a file or reads a clock. You call `step(message)`, `tick()`, `propose(data)` or
`on_persisted(seq)`, and then `take_output()` returns what to write and what to send. This is what lets the simulator
test the real code.

The most important rule about disks also lives in the core, not in its callers:

```cpp
void send_when_durable(Message m) {
  m.from = cfg_.id;
  deferred_.push_back(Deferred{std::move(m), kUnassigned});
}
```

Votes and acknowledgements wait here until the caller reports that everything issued so far is on disk.

### Snapshots

The log cannot grow forever. Now and then a node writes down its whole state, a *snapshot*, and drops the old entries. A
follower that is too far behind gets the snapshot instead of the missing entries.

There is a trap. If a *delayed* snapshot for entry 50 reaches a node that already has entries up to 100, throwing away
51 to 100 looks harmless, since the leader could send them again. But the node already *acknowledged* them, and the
leader may have counted that towards a majority. The code keeps them.

---

## 5. Storage

File: `include/rex/storage.hpp`.

`write()` does not put data on the disk. It gives it to the operating system, which writes it out later. After a power
loss, anything not yet written is gone, or *partly* there: a **torn write**. `fdatasync()` waits until the data is really
stored.

- Every record has a length and a **checksum**. On restart we read until the first record whose checksum is wrong. That
  is where the synced data ended.
- A snapshot starts a new file. The old file is deleted only after the new one is synced, **and the directory too**: a
  file's name is stored in its directory, and a synced file whose name was lost is still lost.
- After any restart, the recovered state is written to a fresh file, so we never append after a damaged tail.
- If `fdatasync` fails, the process exits. After a failure the kernel may have thrown the data away, and a second call
  can report success for data that is gone.

---

## 6. Exactly-once execution

File: `include/rex/exchange.hpp`.

A client sends "buy 100" and the connection breaks. Did it happen? The client cannot know. If it does not retry, the order
may be lost. If it does, it may buy 200.

The answer is to make retries harmless (**idempotent**). Each client numbers its requests 1, 2, 3 and so on. The state
machine remembers, per client, the last number executed and the recent results:

```cpp
if (q.seq <= s.last_seq) {
  ++duplicates_;
  return recall(s, q);      // the stored result, nothing executed
}
```

Where this table lives matters more than the check. It is **part of the replicated state**, updated in the same step as
the book. A new leader has it, a restarted node rebuilds it, and it is inside every snapshot. Leaving it out of the
snapshot is one of the planted bugs.

A client has at most N requests outstanding and the server keeps N results, so the answer to a retry is always still
there.

---

## 7. The simulator

Files: `sim/world.hpp`, `sim/sim_disk.hpp`, `sim/checker.hpp`.

Bugs in distributed systems need rare combinations: this node crashes *after* voting and *before* the disk write, while
that message is late. With real machines you might wait years and then be unable to repeat it.

So the simulator replaces everything that is not our code: network, disks, clocks and clients. There is one thread and a
queue of events sorted by *virtual* time. Every random choice comes from one generator with one **seed**. The same seed
gives the same execution, down to the byte, on any machine. A failing seed is a perfect bug report.

**What it breaks.** Messages are dropped, delayed, reordered and duplicated. Links are cut both ways or one way. Nodes
crash at any point, including in the middle of a disk operation. A power loss drops unsynced bytes and scrambles some of
the rest. Clocks run at half to double speed.

**Targeted faults.** Purely random crashes almost never produce Figure 8. So the simulator also looks at the state and
crashes nodes at the worst moments: right after voting, or right after winning an election, sometimes after first cutting
the winner's outgoing links.

**What it checks** (`checker.hpp`):

| Invariant | In words |
|---|---|
| Election safety | at most one leader per term |
| Log matching | same position and term means same entry and same history |
| Leader completeness | a new leader has every entry committed before its term |
| State machine safety | no two nodes execute different entries at one position |
| Identical state | the same digest on every node after the same entry |
| Durability | every acknowledged request is in the final log |
| Exactly once | the final book equals the reference engine's after running each request once |
| Correct results | every reply equals what the reference engine says |
| Linearizability | the log order respects real time: if B was sent after A was answered, B comes after A |
| Progress | after faults stop, everything finishes within a time limit |

Progress matters: a cluster that never accepts anything passes every other check.

**Testing the tests.** Twelve builds each contain one deliberate bug, and the simulator must catch every one. See
[FAULT_REPORT.md](FAULT_REPORT.md).

---

## 8. The server

File: `include/rex/server.hpp`. Three threads, connected by queues:

```
            +-----------+  requests, Raft messages   +----------+  log writes   +-------+
 sockets <->|  network  | -------------------------> |  engine  | ------------> |  log  | -> disk
            |  (epoll)  | <------------------------- | (Replica)| <------------ |       |
            +-----------+  replies, Raft messages    +----------+  "durable up  +-------+
                                                                    to n"
```

- **`epoll`** lets one thread wait for many sockets at once. The kernel returns the ones that are ready.
- **Group commit.** While the log thread waits for one `fdatasync`, more orders arrive. They all go into the next one.
  The slower the disk, the bigger the groups, so throughput holds up while latency grows.
- **The queues** (`spsc_queue.hpp`) have one writer and one reader each, so they need no locks:

```cpp
slots_[t & mask_] = std::move(v);
tail_.store(t + 1, std::memory_order_seq_cst);   // publish: the item is visible before the new tail is
```

  The two counters sit on different cache lines. If they shared one, every push would take the line away from the reader
  and every pop would take it back: **false sharing**.
- **Sleeping without missing work** (`Waker`). The consumer says "I am going to sleep" and *then* looks at the queue once
  more. The producer adds work and *then* checks whether the consumer sleeps. Whatever the interleaving, at least one of
  them notices the other. This needs sequentially consistent operations; with weaker ones, both could look too early.

---

## 9. The life of one order

| Step | What happens | If the leader dies right after |
|---|---|---|
| 1 | The client gives the order number 57, keeps a copy, and sends it to the leader | Nobody has it. The client's connection breaks, it finds the new leader and sends 57 again |
| 2 | The leader's network thread checks the frame and queues it. The engine thread puts it in a log entry | Same as above |
| 3 | The leader sends the entry to both followers, and hands it to its log thread at the same time | It may be on zero, one or two followers, not acknowledged. The new leader may or may not have it. The client retries. If it survived, the session table recognises 57 and returns the stored result; if not, it runs now |
| 4 | A follower writes it, waits for `fdatasync`, then acknowledges | Same as step 3 |
| 5 | The leader counts two durable copies, its own included once its disk is done. The entry is **committed** | It is on a majority, so every possible new leader has it. The client was not told and retries, and gets the original result |
| 6 | The leader runs the order in the engine and stores the result in the session | Same as step 5: the new leader runs the same order at the same position and gets the same result |
| 7 | The leader sends the reply | The reply may be lost. The retry returns the same bytes |
| 8 | The next message to the followers says "committed up to here", and they run it too | Nothing to do |

The client is told "done" only after step 5. From there on, the order survives any single failure.

---

## 10. The bottleneck story

Files: `results/nasdaq-bench/`, `results/bench-*/matching_only.json`.

**Measure first.** `callgrind` counts instructions and simulates caches. On the first version of the engine it pointed at
one line:

```cpp
while (n > 0 && r[n - 1].key >= key) --n;   // walk from the best price to the right position
```

It took 40% of all instructions and 62% of the simulated last-level cache read misses. That was surprising, because most
orders are near the best price. On the real Nasdaq morning, about half of all new orders join the best price or improve on it,
and 94% land within 16 price levels. But a few land hundreds or thousands of levels away, and each of those walked past
every level in between.

**Fix 1: look further with every step.** Look 1 level away, then 2, then 4, then 8, until the target is passed. Then
bisect the last gap. Orders near the best price stay cheap, and one that is 1,000 levels deep takes about 20 looks.

**Fix 2: bigger pages.** The next cost was not the cache but the TLB, the CPU's small table of address translations. With
2 MiB pages, a few entries cover all the order storage.

**Fix 3: look ahead.** When the next commands are already known, the CPU can start loading the memory for the sixth one
while it works on the first. This is `apply_batch`. It only helps when orders arrive in batches, so its number is
reported separately.

**Before and after**, on 40 million commands derived from the real Nasdaq day, on the same machine, alternating between
the two versions (first pass; the second agrees):

| | Before | After |
|---|---:|---:|
| commands per second, one at a time | 6.49 M | 7.60 M |
| p99 | 752 ns | 621 ns |
| p99.9 | 1,531 ns | 942 ns |
| commands per second, in batches | not available | 11.10 M |

The tail improved most, which fits: the slow cases were the deep orders. The search mattered less than its 40% in the
synthetic profile suggested, because real orders land closer to the best price than my synthetic ones. That is why the
benchmark also exists on recorded flow.

**A second story, about tails.** The first cluster benchmark on GitHub's runners showed a p99 of about 300 ms with
`fsync`, on a machine whose disk sometimes stalled. Two things were wrong. Followers answered heartbeats only after their
disk caught up, so a slow disk looked like a dead cluster, and the leader stepped down. Also, all three nodes took their
snapshots at the same moment, and freeing 90,000 old log entries took tens of milliseconds. Now heartbeats are answered
at once with a reply that promises nothing about stored entries, the nodes take turns with snapshots, and old entries are
freed a few at a time. The average had looked fine all along. Only the percentiles showed it.

---

## 11. The best bug the simulator found

**The retransmission storm.** It was found at seed 5 of the simulator as it was then. In the current one the same bug,
put back on purpose, shows at seed 56.

*Symptom.* No safety check failed. The simulation just never finished: tens of thousands of messages at one virtual
millisecond, almost all from the leader to one follower.

*Cause.* The leader pipelines: it sends entries 1 to 100 in many messages without waiting. Suppose the network reorders
them. The message for entry 50 arrives first. The follower does not have 49, so it rejects it. The leader then steps back
and tests with a single message. But answers to *older* messages are still arriving. One late success convinces the
leader that all is well, so it resends the whole window. Those copies are reordered too. Every rejection plus one late
success creates a hundred new messages, and those create more rejections.

*Fix.* Every append carries a **round number**, and the follower echoes it. The leader increases the round when it steps
back, and ignores rejections and "all is well" signals from earlier rounds. Each round now costs at most one window.

```cpp
if (p.flow == Flow::Snapshot || m.round != p.round || m.index <= p.match) return;
```

*Lessons.* Correct is not the same as live. TCP keeps messages in order, so a test on real sockets might never have
shown it. `raft_test.cpp` now has a direct test, and that test is run against the old code to prove that it fails there.

**A second one: the election that never ends.** The first long campaign stopped on 3 of about 1.3 million seeds. The
cluster was healthy, with no faults left, and still had no leader after 30 seconds and 800 terms. One node's clock ran
fast, so its election timeout was 15 to 30 ms. Collecting votes took about 40 ms, because every vote waits for a disk.
So the candidate always gave up and started a new term just before it won. Its log was the longest, so nobody else could
win either. The paper *assumes* that timeouts are much longer than round trips. Now the timeout doubles after repeated
failures, and returns to normal once something commits. The first version of the fix returned to normal as soon as any
leader appeared. A direct test showed that this was not enough, because such leaders lost power again before
committing anything.

**Two false alarms, for honesty.** The first "log matching violation" was a weak hash in the checker that gave two
different positions the same key. Later, a "cluster does not recover" failure came from the *simulated client*, which
ignored the leader's address if it arrived at the wrong moment. Both were wrong tests. The right response was to find the
cause and fix the test, not to relax the check.

---

## 12. Validation against Nasdaq

Files: `include/rex/itch_replay.hpp`, `docs/VALIDATION.md`, `results/nasdaq/`.

Nasdaq publishes sample days of its data feed. The feed does not contain the orders that people sent. It contains what
happened: order added, order executed, order cancelled. So we rebuild the book from it. Each time the feed says "order X
was executed", we ask our engine: *given this book, which order would you have picked?*

The definition of a match and the list of what counts were committed before the first run. This matters, because it is
easy to drop awkward cases afterwards until the number looks good.

**Result: the engine picked the same order in 5,729,527 of 5,822,741 executions, 98.39%**, over 268,744,780 messages with
no inconsistency between the feed and the book. The mismatches fall into three groups:

- **Executions at another price than displayed** (`C` messages, 91,408 of them): 14.09% match. When an order was passed
  over here, the trade was nearly always at a *better* price for the incoming order than the book showed (82,345 of the
  82,376 passed-over cases among all `C` messages). That fits orders that are displayed at one price but willing to trade
  at a better one, which really do go first. The feed does not say so outright, so this is an inference.
- **Auctions** (8,509): 51.47% match. An auction trades everything at one price in a single step. It is a different
  algorithm.
- **Ordinary executions at the displayed price** (5,722,824): 99.81% match. The remaining 10,565 have an older order at
  the same price that was passed over. They are concentrated in the first half hour (85% before 10:00) and in busy
  stocks. The feed does not say why. Exchange features such as self-trade prevention could cause this, but nothing in
  the data confirms it.

---

## 13. Decisions and what they beat

| Decision | Alternative | Why it lost |
|---|---|---|
| Sorted array of prices per side | `std::map` | allocates a node per price and follows pointers all over memory |
| | an array indexed by price | instant lookup, but far too large for thousands of symbols with prices up to $200,000 |
| Fixed capacity | growing containers | growth means copying at an unpredictable moment, and every node must behave identically at the limit |
| Raft | Paxos | harder to implement correctly; Raft specifies the whole system, including log repair |
| | primary with one backup | with two nodes, neither can tell "the other died" from "the link died" |
| Core without I/O | Raft code that calls sockets directly | could only be tested with real time and real networks |
| Reads through the log | ReadIndex | cheaper but another subtle protocol; reads are not the bottleneck here |
| Replicate while fsync runs | fsync, then replicate | adds the leader's disk time to every order |
| Results as fixed-size summaries | store all fills for retries | one order can cause any number of fills |
| Three threads | one thread | a slow disk write would stop heartbeats and cause elections |
| Blocking wake-ups | busy polling | four virtual CPUs cannot spin for nine server threads and a client |
| Reference engine for checking | only unit tests | hand-written cases cover what the author thought of |
| Open-loop load | send, wait, send again | hides stalls: while the server hangs, the client stops asking |

More in [DECISIONS.md](DECISIONS.md).

---

## 14. Forty interview questions

### Systems and C++

**1. Walk me through the order book's data structures.**
A hash table from order id to array position, a slab of 32-byte orders linked into a FIFO per price, a slab of price
levels, and per symbol and side a sorted array of prices with the best at the end. Cancel is a hash lookup and a list
unlink, O(1). Adding at an existing price is a short search and an append. Matching reads the end of the array and the
head of the list.

**2. Why not `std::map` for price levels?**
Each node is a separate allocation at an unrelated address, so every step down the tree can be a cache miss. A sorted
array is contiguous, and most activity is near its end.

**3. Inserting into a sorted array is O(n). Isn't that worse?**
In theory. In practice n is the number of better prices, usually small, and `memmove` of 8-byte entries moves several per
nanosecond. Big-O hides the constant, and memory access is the constant that matters. The searching, not the moving,
turned out to be the problem.

**4. What did profiling show?**
A linear search from the best price took 40% of instructions and 62% of the simulated last-level cache read misses. Most
orders are near the best price, but the few deep ones paid for every level in between. An expanding search followed by
bisection fixed it.

**5. How do you know there is no allocation on the hot path?**
A test interposes `malloc`, `calloc`, `realloc` and `free`, proves the counter works, and then requires zero calls over
two million random commands, including runs that hit every capacity limit.

**6. Why is allocation bad for latency?**
Usually it is fast. Occasionally it takes a lock, searches, or asks the kernel for memory and then page-faults. That is
in the tail, which is exactly what p99.9 measures. It also scatters data.

**7. What is a cache line, and where did it influence the design?**
The 64-byte unit in which memory moves between levels. Orders are 32 bytes so that two fit. Queue indices are 64 bytes
apart so that they do not share one.

**8. What is false sharing?**
Two threads write different variables that happen to be on one cache line. The line bounces between cores although
nothing is logically shared. In the SPSC queue, `head_` and `tail_` are each `alignas(64)`.

**9. Explain the memory ordering in your SPSC queue.**
The producer writes the item, then stores `tail_`. The consumer loads `tail_` with acquire, then reads the item. The
release/acquire pair guarantees that if the consumer sees the new tail it also sees the item. In the other direction,
`head_` tells the producer that a slot can be reused. A thread's own index can be read relaxed, because nobody else
writes it.

**10. Then why is one store sequentially consistent?**
Because of sleeping. The consumer writes "sleeping" and then reads the queue; the producer writes the queue and then
reads "sleeping". Acquire and release do not stop a store from being delayed past a later load of a *different*
variable, so both could miss each other and the consumer would sleep with work waiting. Sequential consistency forbids
that outcome.

**11. What does `cached` or "seen" index mean in the queue?**
The producer keeps its last view of `head_` and reloads the real one only when the queue looks full. Most pushes then
touch no line owned by the other core.

**12. What is the ABA problem, and does it affect you?**
A compare-and-swap sees the same value twice and misses that it changed in between. There is no compare-and-swap here:
each index has one writer and only grows.

**13. How does `epoll` differ from `poll`?**
`poll` passes the whole list of sockets on every call, so the cost grows with the number of connections. `epoll`
registers them once and returns only the ready ones. This server uses level-triggered mode: if data is left over, it is
reported again, which is easier to get right than edge-triggered.

**14. What happens when the engine cannot keep up with the network?**
The queue fills, the network thread stops reading sockets, kernel buffers fill, and TCP's flow control slows the senders.
The leader also refuses new requests with `Busy` when too much is uncommitted. Nothing grows without bound.

**15. Why does the engine never block on the network thread?**
Each could wait for the other's full queue: a deadlock. The engine keeps an overflow list instead, and its size is
bounded by what clients may have outstanding.

**16. Why 2 MiB pages?**
The CPU caches address translations in the TLB. Tens of megabytes read at random through 4 KiB pages miss it nearly every
time. With 2 MiB pages a few entries cover it all. The mostly empty price arrays keep small pages, because huge ones
would allocate all the unused space.

**17. How do you time something that takes 100 nanoseconds?**
With the CPU's time-stamp counter, fenced so that the measured work cannot move across it. Measure the overhead of an
empty measurement and publish it. Feed results into a digest that is printed, so the compiler cannot delete the work.
Report percentiles, not averages.

**18. What is coordinated omission?**
A client that waits for each reply sends nothing while the server is stuck, so a one-second stall appears as one slow
request rather than thousands. Here requests have a schedule, and latency counts from the scheduled time.

**19. Why integers for prices?**
0.1 has no exact binary representation, so sums drift and comparisons surprise. Also, replicas must agree exactly.

**20. Which tools checked the code, and what does each find?**
AddressSanitizer: out-of-bounds access and use after free. UndefinedBehaviorSanitizer: signed overflow, bad shifts.
ThreadSanitizer: unsynchronised access from two threads. They find what happens during the run, so they are only as good
as the tests they run with. They also have limits: a 32-bit *unsigned* overflow in the kill test's pacing is legal C++,
so nothing reported it. Checking the measured rate against the intended one did.

### Distributed systems

**21. Explain Raft in one minute.**
Nodes agree on a log. One leader per term orders the entries and copies them. An entry is committed when a majority has
stored it. If the leader is silent, a node with an up-to-date log is elected by a majority. Two majorities always
overlap, so a new leader has every committed entry.

**22. Why three nodes? What about four?**
A majority of three is two, so one can fail. A majority of four is three, so still only one can fail, with more to copy.
Five tolerates two.

**23. Why must a vote be on disk before it is sent?**
If the node forgets it after a crash it can vote again in the same term, and two candidates can each collect a majority.
The planted bug `FORGET_VOTE` produces exactly that: two leaders in one term.

**24. Explain Figure 8.**
An entry from an old term can be on a majority and still be overwritten, because a node with an entry from a *later* old
term can win an election. So a leader counts copies only for entries of its own term; older ones are committed along
with them.

**25. Why does a new leader write an empty entry?**
To have an entry of its own term to commit. Without it, entries from earlier terms would stay uncommitted until the next
client request.

**26. What does pre-vote solve?**
A node that was cut off keeps timing out and increasing its term. When it returns, its high term forces the healthy
leader to step down. With pre-vote it first asks whether it could win, and changes nothing if not.

**27. Can two nodes believe they are leader at the same time?**
Yes, in different terms: an isolated old leader does not know yet. It cannot commit anything, because it cannot reach a
majority. Check-quorum makes it step down soon.

**28. Does the leader have to fsync before sending to followers?**
No. It may send at once, as long as it counts itself towards the majority only after its own write is durable. That
overlaps the two waits.

**29. Your disk says fsync failed. What now?**
Exit. On Linux the failed pages may be marked clean and dropped, so a second fsync can succeed with the data gone. A
restart rebuilds from what is really on disk and from the other nodes.

**30. What is a torn write and how do you handle it?**
A crash in the middle of writing leaves some sectors new and some old. Each record has a checksum; recovery stops at the
first bad one. Everything before it was synced or happens to be complete, and nothing after it was ever acknowledged.

**31. What does "exactly once" mean here?**
Not that a message is delivered once, which is impossible to guarantee over a network that can fail. It means that
*effects* happen once: clients retry until answered, and the state machine recognises repeats by client and sequence
number.

**32. Why must the session table be in the snapshot?**
A node restored from a snapshot without it would treat a retry as new and execute it a second time. It would also diverge
from the other nodes.

**33. What if a client disappears and never returns?**
Its session stays. The table is bounded and refuses new clients when full. Real systems expire sessions, but the expiry
must be decided through the log, or nodes would disagree about it.

**34. What is linearizability?**
Every operation appears to happen at one instant between its call and its reply, and all clients see one order. The
checker verifies it directly: replay the log through a reference model, compare every reply, and require that the log
order respects real time.

**35. How are reads linearizable?**
A query goes through the log like an order, so it runs at one agreed position. The cheaper ReadIndex method has the leader
confirm with a majority that it still leads, without writing an entry. The per-node statistics do neither and are
labelled as possibly stale.

**36. What does CAP say about this system?**
During a partition it chooses consistency. The side without a majority refuses orders. For an exchange, no answer is
better than two different answers.

**37. How does the simulator differ from a chaos test on real machines?**
It is repeatable: a seed is a complete bug report. It is fast, because virtual time skips the waiting. And it can crash
between two chosen instructions. But it trusts its own model of disks and networks, so there is also a test with real
processes and `kill -9`.

**38. How do you know the simulator would notice a bug?**
Twelve builds contain a deliberate bug each, and it catches all of them. Two were not caught at first, Figure 8 and the
forgotten vote, which led to the targeted faults.

**39. Does `kill -9` test your fsync?**
No. The process dies but the kernel lives and still writes out its data. Only a power loss, real or simulated, tests
fsync. The simulator's disk does that.

**40. You ran millions of simulations without a failure. Is it correct?**
It is evidence, not a proof. The runs cover the faults that were modelled and the invariants that were written down. The
planted bugs show the net has reasonably small holes, not that it has none. A proof would need a formal model, for
example in TLA+, and then an argument that the code matches the model.

---

## 15. Five exercises

Predict first, then change one thing, build and run. Undo it afterwards with `git checkout include sim src`.

```bash
cmake -S . -B build && cmake --build build -j
```

**1. Break time priority.** In `BookStore::add` (`book.hpp`), put the new order at the *head* of the list instead of the
tail. Which tests notice?
<details><summary>Result</summary>
<code>engine_test</code> fails in its first test, <code>price_then_time_priority</code>, and <code>engine_fuzz</code>
reports a mismatch with the reference engine at command 197 of seed 1.
</details>

**2. A majority of one.** In `raft.hpp`, change `quorum()` to `return cfg_.nodes / 2;`. Run `build/sim --seeds 5000`.
<details><summary>Result</summary>
"Majorities" no longer overlap. The simulator stops at seed 2 with a leader completeness violation: a new leader lacks a
committed entry. In <code>raft_test</code> the first test still passes, because without faults nothing goes wrong. The
second, <code>minority_cannot_commit</code>, fails.
</details>

**3. Forget results too early.** In `sim/world.hpp`, change `session_window = 16` to `4`. Clients still have up to 16
requests outstanding.
<details><summary>Result</summary>
Seed 2 fails with "an unanswered request was refused for good". The order ran, its reply was lost, and by the time of the
retry the server had forgotten the result. The window must be at least as large as what clients may have in flight.
</details>

**4. Bring back Figure 8.** Delete the line `if (term_at(n) != hs_.term) return;` in `advance_commit()`.
<details><summary>Result</summary>
<code>raft_test</code> fails in <code>figure_8</code>. The simulator needs until seed 932: the bug is real, but the
situation is rare even with targeted faults.
</details>

**5. Faster failure detection.** In `src/server_main.cpp`, change the default `--tick-ms` from 10 to 5, then to 30, and run
`build/kill_test build/rex_server --rounds 8` each time.
<details><summary>Result</summary>
Recovery is mostly waiting for the election timeout, which is 10 to 20 ticks. On the development machine the median was 67
ms with 5 ms ticks, 136 ms with 10 and 363 ms with 30. Why not use 1 ms? Then an ordinary scheduling delay looks like a
dead leader, and elections start for no reason.
</details>
