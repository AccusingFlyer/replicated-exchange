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
