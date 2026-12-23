# replicated-exchange

A stock exchange matching engine in C++20 whose state is replicated across three nodes with a from-scratch Raft, tested
by a deterministic fault simulator and checked against a full day of real Nasdaq data.

[![ci](https://github.com/AccusingFlyer/replicated-exchange/actions/workflows/ci.yml/badge.svg)](https://github.com/AccusingFlyer/replicated-exchange/actions/workflows/ci.yml)

## Key results

{{RESULTS}}

![Round-trip latency by request rate, with and without fsync](docs/latency.svg)

Every number comes from a file in [`results/`](results/), produced by commit `570c612`, together with the machine, compiler
and settings. All of them were measured on shared cloud machines with 4 virtual CPUs, which are noisy. Do not compare
them with numbers from other hardware.

## What is in here

```mermaid
flowchart LR
  C[client session<br/>numbers, retries] -->|TCP| L
  subgraph L[leader process]
    N1[network thread<br/>epoll] <-->|SPSC queues| E1[engine thread<br/>Raft + sessions + matching]
    E1 -->|SPSC queue| D1[log thread<br/>group fdatasync]
  end
  L <-->|append / ack| F1[follower process]
  L <-->|append / ack| F2[follower process]
```

| Part | Where | Notes |
|---|---|---|
| Matching engine | `include/rex/engine.hpp`, `book.hpp` | price-time priority; limit, IOC, FOK, post-only, cancel, replace; integers only; no heap allocation after start-up |
| Reference engine | `include/rex/reference_engine.hpp` | slow and plain; must produce byte-identical events |
| Raft | `include/rex/raft.hpp` | pre-vote, check-quorum, pipelining, snapshots; no I/O, threads or clock inside |
| Exchange state machine | `include/rex/exchange.hpp` | client sessions for exactly-once execution, part of the replicated state |
| Simulator | `sim/` | network, disks, clocks and clients in virtual time from one seed; drives the same `Replica` class as the server |
| Server | `include/rex/server.hpp` | three threads, `epoll`, lock-free queues, group commit |
| ITCH replay | `include/rex/itch*.hpp` | bounds-checked Nasdaq TotalView-ITCH 5.0 decoder and validation |

**Same code in simulation and production.** The simulator does not test a model of the system. It runs the Raft core,
the state machine, the storage format and the message encoding that the server runs, and replaces only sockets, files
and time.

**The tests are tested.** Twelve builds each contain one deliberate bug, such as a skipped `fsync` or the unsafe
commit from Figure 8 of the Raft paper. The simulator catches every one: [fault report](docs/FAULT_REPORT.md).

## Against real Nasdaq data

One full day (December 30, 2019) of Nasdaq's public sample feed, 268,744,780 messages. For every execution the feed
reports against a displayed order, the engine gets an equivalent incoming order and must pick **the same resting order**.

| | Executions | Same order picked |
|---|---:|---:|
| **All** | **5,822,741** | **98.39%** |
| at the displayed price | 5,722,824 | 99.81% |
| at another price (mostly better than displayed) | 91,408 | 14.09% |
| in auctions, which this engine does not have | 8,509 | 51.47% |

Nothing is excluded from the total. The [validation report](docs/VALIDATION.md) explains each kind of mismatch, and says
where the cause is unknown.

The definitions were committed before the first run.

## Reproduce it

Linux on x86-64, CMake 3.22 or newer, and GCC 13 or Clang 18. No other dependencies.

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
```

Simulate 20,000 seeds of crashes and partitions, or replay one seed with its full trace:

```bash
build/sim --start 1 --seeds 20000 --threads 4
```
```bash
build/sim --seed 42 --trace 1
```

Kill the leader of a real three-process cluster ten times under load:

```bash
build/kill_test build/rex_server --rounds 10
```

Benchmarks, about 25 minutes:

```bash
bench/run_all.sh build out
```

Replay a full Nasdaq day. It streams 3.5 GB and stores nothing:

```bash
tools/fetch_itch.sh 12302019.NASDAQ_ITCH50.gz | build/itch_replay --mode validate
```

The published runs used the GitHub Actions workflows `campaign`, `bench`, `nasdaq` and `nasdaq-bench` in this repository.

## Limitations

- **The cluster is three processes on one machine**, talking over loopback. It shows that the protocol works across
  process failures. It says nothing about real networks or losing a machine.
- `kill -9` leaves the operating system running, so it does not test power loss. Only the simulator's disk model does.
- Testing is evidence, not proof. The simulator covers the faults that were modelled and the invariants written down.
- Cluster membership is fixed at three. There are no membership changes and no leadership transfer.
- Client sessions never expire; the table is bounded and refuses new clients when it is full.
- Snapshots are taken on the engine thread and cause a pause. They are sent as a single message.
- There is no authentication, encryption, self-trade prevention, auction, risk check or market data feed.
- Queries go through the log, which is linearizable but costs a full round trip.
- ITCH is an output feed. The incoming orders in the validation are derived from it; they are not Nasdaq's real input.
- Cache-miss figures are simulated by callgrind and cachegrind. No hardware counters were used.

## More

[Study guide](docs/STUDY_GUIDE.md) · [Decisions](docs/DECISIONS.md) · [Fault report](docs/FAULT_REPORT.md) ·
[Validation](docs/VALIDATION.md)

Built with [Claude Code](https://claude.com/claude-code). MIT license. Nasdaq data is not included or redistributed.
