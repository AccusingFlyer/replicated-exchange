// Minimal --name value command line access.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace rex {

class Args {
 public:
  Args(int argc, char** argv) : argc_(argc), argv_(argv) {}
  std::string str(const char* name, const std::string& def = {}) const {
    for (int i = 1; i + 1 < argc_; ++i)
      if (std::strcmp(argv_[i], name) == 0) return argv_[i + 1];
    return def;
  }
  std::uint64_t u64(const char* name, std::uint64_t def) const {
    const std::string s = str(name);
    return s.empty() ? def : std::strtoull(s.c_str(), nullptr, 0);
  }

 private:
  int argc_;
  char** argv_;
};

}  // namespace rex
