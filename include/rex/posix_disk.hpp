// Disk on a real directory. A failed write or fsync throws, and the server exits: after a failed fsync the
// kernel may have dropped the dirty pages, so retrying could report success for data that is gone.
#pragma once
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cinttypes>
#include <cstdio>
#include <string>

#include "rex/net.hpp"
#include "rex/storage.hpp"

namespace rex {

class PosixDisk final : public Disk {
 public:
  // With `durable` false every sync is skipped. Acknowledged orders then survive a process crash but not a
  // power loss.
  PosixDisk(std::string dir, bool durable) : dir_(std::move(dir)), durable_(durable) {
    if (::mkdir(dir_.c_str(), 0755) != 0 && errno != EEXIST) throw_errno("mkdir");
    dir_fd_ = ::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd_ < 0) throw_errno("open data directory");
  }
  ~PosixDisk() override {
    if (fd_ >= 0) ::close(fd_);
    ::close(dir_fd_);
  }
  PosixDisk(const PosixDisk&) = delete;
  PosixDisk& operator=(const PosixDisk&) = delete;

  std::vector<std::uint64_t> list() override {
    std::vector<std::uint64_t> v;
    DIR* d = ::opendir(dir_.c_str());
    if (!d) throw_errno("opendir");
    while (const dirent* e = ::readdir(d)) {
      std::uint64_t n = 0;
      char tail = 0;
      if (std::sscanf(e->d_name, "%" SCNu64 ".lo%c", &n, &tail) == 2 && tail == 'g') v.push_back(n);
    }
    ::closedir(d);
    return v;
  }
  Bytes read(std::uint64_t f) override {
    const int fd = ::openat(dir_fd_, name(f).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw_errno("open log");
    Bytes b;
    std::uint8_t chunk[65536];
    ssize_t n;
    while ((n = ::read(fd, chunk, sizeof chunk)) > 0) b.insert(b.end(), chunk, chunk + n);
    ::close(fd);
    if (n < 0) throw_errno("read log");
    return b;
  }
  void create(std::uint64_t f) override {
    if (fd_ >= 0) ::close(fd_);
    fd_ = ::openat(dir_fd_, name(f).c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (fd_ < 0) throw_errno("create log");
    end_ = allocated_ = 0;
    open_ = f;
  }
  void append(std::uint64_t f, ByteView d) override {
    if (f != open_) throw std::logic_error("append to a file that is not open");
    // Extend the file in big steps of zeros. Syncing a file that has just grown also commits its new size and blocks
    // to the filesystem journal; syncing bytes written over existing ones does not. Recovery stops at the zeros,
    // because an all-zero record fails its checksum.
    if (end_ + d.size() > allocated_) {
      static const Bytes zeros(kExtend, 0);
      const std::uint64_t from = std::max(allocated_, end_ + d.size());
      put(zeros, from);
      allocated_ = from + kExtend;
    }
    put(d, end_);
    end_ += d.size();
  }
  void sync(std::uint64_t f) override {
    if (f != open_) throw std::logic_error("sync of a file that is not open");
    if (durable_ && ::fdatasync(fd_) != 0) throw_errno("fdatasync");
  }
  void sync_dir() override {
    if (durable_ && ::fsync(dir_fd_) != 0) throw_errno("fsync directory");
  }
  void remove(std::uint64_t f) override {
    if (::unlinkat(dir_fd_, name(f).c_str(), 0) != 0 && errno != ENOENT) throw_errno("unlink log");
  }

 private:
  static constexpr std::size_t kExtend = 1024u << 10;

  void put(ByteView d, std::uint64_t at) {
    while (!d.empty()) {
      const ssize_t n = ::pwrite(fd_, d.data(), d.size(), static_cast<off_t>(at));
      if (n < 0) {
        if (errno == EINTR) continue;
        throw_errno("write log");
      }
      d = d.subspan(static_cast<std::size_t>(n));
      at += static_cast<std::uint64_t>(n);
    }
  }
  static std::string name(std::uint64_t f) {
    char b[40];
    std::snprintf(b, sizeof b, "%020" PRIu64 ".log", f);
    return b;
  }
  std::string dir_;
  bool durable_;
  int dir_fd_ = -1, fd_ = -1;
  std::uint64_t open_ = 0;
  std::uint64_t end_ = 0, allocated_ = 0;  // bytes in use, and bytes the file has
};

}  // namespace rex
