# Validating against Nasdaq: definitions

These definitions were written and committed before the first run on real data.

**Input.** One full day of Nasdaq TotalView-ITCH 5.0, a public sample file. ITCH is an *output* feed: it reports what
the exchange did, not the orders it received. The incoming orders used here are therefore **derived**, not Nasdaq's
real input.

**What is compared.** ITCH reports each execution against a displayed resting order with an `E` message (executed at
the displayed price) or a `C` message (executed at a different price). For each one we build the smallest incoming order
that explains it: opposite side, immediate-or-cancel, limit at the resting order's displayed price, size as reported.

**Match.** The engine's price-time priority selects a resting order for that incoming order. It is a match only if the
engine trades the *same order reference* for the *full reported size*, and nothing else.

**Denominator.** Every `E` and `C` message of the day that names an order in the book, with none excluded. Subtotals by
message type and by reason are published next to the total. The headline is the total, not the best subtotal.

**After each execution** the book follows the feed. On a match the engine itself trades. On a mismatch the reported
execution is applied to the order Nasdaq named, so that one disagreement does not cause others later.

**Categories of execution**

| Category | Meaning |
|---|---|
| `E` | executed at the displayed price |
| `C` printable | executed at another price, during continuous trading |
| `C` non-printable | part of an opening, closing, halt or IPO auction. An auction trades at one price and is not continuous price-time matching |

**Reasons for a mismatch**

| Reason | Meaning |
|---|---|
| better price available | the book shows a better-priced order on the same side |
| not first in queue | right price, but an older order is ahead at that price |

**Not comparable, only counted.** `P` messages (trades against hidden orders) name no displayed order. `Q` messages give
auction totals. Trades later cancelled with `B` still count, because the exchange did select the order.

**Session split.** Results are also split by before, during and after regular hours, using the feed's own system events.

---

# Results

Added after the runs. Everything above this line is as it was before the first one. Source:
[`results/nasdaq/validate.json`](../results/nasdaq/validate.json), the whole of December 30, 2019. Percentages are
rounded down.

**268,744,780 messages. 5,729,527 of 5,822,741 executions matched: 98.39%.** No malformed message, unknown order,
duplicate reference or over-execution. At the end of the day the book was empty.

| Category | Executions | Matched | Rate | Better price available | Not first in queue |
|---|---:|---:|---:|---:|---:|
| `E`, displayed price | 5,722,824 | 5,712,259 | 99.81% | 0 | 10,565 |
| `C` printable, other price | 91,408 | 12,888 | 14.09% | 0 | 78,520 |
| `C` non-printable, auctions | 8,509 | 4,380 | 51.47% | 273 | 3,856 |
| **Total** | **5,822,741** | **5,729,527** | **98.39%** | **273** | **92,941** |

## What explains the mismatches

**Executions at another price (`C`).** In 82,345 of the 82,376 cases where an older order was passed over, the trade was
at a better price for the incoming order than the book displayed. This is what one would see from resting orders that
display one price but are ranked at a better, hidden one: they go first because their real price is better. A
displayed-price engine cannot see that. This is an inference from the prices; the feed does not state it.

**Auctions.** An auction executes many orders at a single price in one step, with its own priority rules. This engine has
no auction, so there is no reason for the order to agree.

**Displayed price, but an older order passed over (10,565 cases, 0.18% of `E`).** Known: 85% happen before 10:00, 1,475 of
them in the first minute; they are spread over 436 stocks and led by busy ones (MSFT 1,075, AAPL 651, TSLA 572). The
passed-over order was still there afterwards, and usually traded soon after. Unknown: the reason. Self-trade prevention
or order attributes that the feed does not carry could do this. Nothing in the data confirms either.

**Locked or crossed books.** 2,630 added orders met or crossed the other side of the displayed book. They are added as the
feed says, without matching.
