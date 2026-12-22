#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>

// CHECK stays active in release builds, unlike assert.
#define CHECK(cond)                                                             \
  do {                                                                          \
    if (!(cond)) {                                                              \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      std::exit(1);                                                             \
    }                                                                           \
  } while (0)
#define CHECK_EQ(a, b)                                                                              \
  do {                                                                                              \
    const auto va_ = (a);                                                                           \
    const auto vb_ = (b);                                                                           \
    if (!(va_ == vb_)) {                                                                            \
      std::fprintf(stderr, "%s:%d: CHECK_EQ failed: %s (%lld) == %s (%lld)\n", __FILE__, __LINE__, #a, \
                   static_cast<long long>(va_), #b, static_cast<long long>(vb_));                   \
      std::exit(1);                                                                                 \
    }                                                                                               \
  } while (0)
#define RUN(test)                    \
  do {                               \
    test();                          \
    std::printf("ok   %s\n", #test); \
  } while (0)

inline unsigned long long arg_u64(int argc, char** argv, const char* name, unsigned long long def) {
  for (int i = 1; i + 1 < argc; ++i)
    if (std::strcmp(argv[i], name) == 0) return std::strtoull(argv[i + 1], nullptr, 0);
  return def;
}
