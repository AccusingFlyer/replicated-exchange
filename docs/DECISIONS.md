# Decisions

One or two lines each: what was chosen, and why the alternative lost.

## Engine
- **Sorted array per book side, best price last.** Most activity is near the best price, so inserts and searches touch the end of one contiguous array. A `std::map` allocates and chases pointers; a direct price ladder wastes memory across thousands of symbols.
- **Sender-chosen 64-bit order ids, unique among resting orders.** The Nasdaq replay needs feed ids to pass straight through. An id may be reused once its order is gone.
- **At a capacity limit the order still trades; only an unstorable remainder is canceled.** Rejecting up front would refuse orders that never needed storage.
- **Replace always loses queue priority; a partial cancel keeps it.** Same as Nasdaq's rules, and it keeps replace equal to cancel plus new.
- **Self-trade prevention is out of scope.** The engine has no notion of beneficial owner.
- **Events have no hidden padding**, so "byte-identical" is a `memcmp`, not a field-by-field comparison.
