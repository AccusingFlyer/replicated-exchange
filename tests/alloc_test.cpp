// The matching hot path must not touch the heap. malloc-family calls are counted by interposition, which also
// covers operator new.
#include <atomic>
#include <cstddef>

#include "rex/engine.hpp"
#include "rex/workload.hpp"
#include "test_util.hpp"

extern "C" void* __libc_malloc(std::size_t);
extern "C" void* __libc_calloc(std::size_t, std::size_t);
extern "C" void* __libc_realloc(void*, std::size_t);
extern "C" void __libc_free(void*);

static std::atomic<unsigned long> g_calls{0};

extern "C" void* malloc(std::size_t n) {
  ++g_calls;
  return __libc_malloc(n);
}
extern "C" void* calloc(std::size_t n, std::size_t m) {
  ++g_calls;
  return __libc_calloc(n, m);
}
extern "C" void* realloc(void* p, std::size_t n) {
  ++g_calls;
  return __libc_realloc(p, n);
}
extern "C" void free(void* p) {
  if (p) ++g_calls;
  __libc_free(p);
}

int main() {
  using namespace rex;
  // Prove the hook works before relying on it.
  const unsigned long before = g_calls;
  int* volatile p = new int(1);
  delete p;
  CHECK_EQ(g_calls - before, 2ul);

  for (const EngineConfig ec : {EngineConfig{8, 1 << 14, 1 << 10}, EngineConfig{2, 32, 4}}) {
    MatchingEngine eng(ec);
    WorkloadConfig wc;
    wc.symbols = ec.max_symbols;
    Workload w(wc, 7);
    std::uint64_t digest = 0, events = 0;
    const unsigned long start = g_calls;
    for (int i = 0; i < 1000000; ++i)
      eng.apply(w.next(), [&](const Event& e) {
        digest = hash_combine(digest, e.order ^ e.qty);
        ++events;
      });
    const unsigned long used = g_calls - start;
    std::printf("1000000 commands, %llu events, %lu allocator calls (digest %llx)\n",
                static_cast<unsigned long long>(events), used, static_cast<unsigned long long>(digest));
    CHECK_EQ(used, 0ul);
  }
}
