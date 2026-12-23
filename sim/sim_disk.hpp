// In-memory disk that distinguishes what has been written from what would survive a power loss.
#pragma once
#include <map>
#include <set>

#include "rex/hash.hpp"
#include "rex/storage.hpp"

namespace rex::sim {

struct CrashNow {};  // thrown out of a disk operation when a planned mid-I/O crash fires

struct DiskStats {
  std::uint64_t syncs = 0, lost_bytes = 0, torn_tails = 0, lost_dir_ops = 0;
};

class SimDisk final : public Disk {
 public:
  std::vector<std::uint64_t> list() override {
    std::vector<std::uint64_t> v;
    for (const auto& [f, _] : files_) v.push_back(f);
    return v;
  }
  Bytes read(std::uint64_t f) override { return files_.at(f).data; }
  void create(std::uint64_t f) override {
    burn();
    files_[f] = File{};
    dir_ops_.push_back({f, true, {}});
  }
  void append(std::uint64_t f, ByteView d) override {
    File& file = files_.at(f);
    file.data.insert(file.data.end(), d.begin(), d.end());
    burn();  // after the bytes were handed over, so that a crash here can tear this write
  }
  void sync(std::uint64_t f) override {
    burn();
    File& file = files_.at(f);
    file.synced = file.data.size();
    ++stats.syncs;
  }
  void sync_dir() override {
    burn();
    dir_ops_.clear();
  }
  void remove(std::uint64_t f) override {
    burn();
    auto it = files_.find(f);
    if (it == files_.end()) return;
    dir_ops_.push_back({f, false, std::move(it->second)});
    files_.erase(it);
  }

  // Crash in the middle of the n-th disk operation from now. 0 cancels.
  void crash_after(std::uint32_t n) { fuse_ = n; }

  // A process crash keeps everything the kernel has. A power loss keeps synced bytes plus an arbitrary, possibly
  // damaged, part of the rest, and an arbitrary prefix of unsynced directory changes.
  void crash(Rng& rng, bool power_loss) {
    fuse_ = 0;
    if (!power_loss) return;
    const std::size_t keep_ops = rng.below(dir_ops_.size() + 1);
    stats.lost_dir_ops += dir_ops_.size() - keep_ops;
    while (dir_ops_.size() > keep_ops) {
      DirOp op = std::move(dir_ops_.back());
      dir_ops_.pop_back();
      if (op.created)
        files_.erase(op.file);
      else
        files_[op.file] = std::move(op.old);
    }
    dir_ops_.clear();
    for (auto& [f, file] : files_) {
      const std::size_t tail = file.data.size() - file.synced;
      if (tail == 0) continue;
      const std::size_t keep = rng.below(tail + 1);
      stats.lost_bytes += tail - keep;
      file.data.resize(file.synced + keep);
      if (keep && rng.chance(1, 2)) {
        // Sectors reach the platter in any order: blank or scramble some that were written but not synced.
        ++stats.torn_tails;
        for (std::size_t pos = file.synced; pos < file.data.size();) {
          const std::size_t end = std::min(file.data.size(), (pos / kSector + 1) * kSector);
          if (rng.chance(1, 2)) {
            const bool zero = rng.chance(1, 2);
            for (std::size_t i = pos; i < end; ++i) file.data[i] = zero ? 0 : static_cast<std::uint8_t>(rng.next());
          }
          pos = end;
        }
      }
      file.synced = file.data.size();  // what is on the platter now stays there
    }
  }

  DiskStats stats;

 private:
  static constexpr std::size_t kSector = 512;
  struct File {
    Bytes data;
    std::size_t synced = 0;
  };
  struct DirOp {
    std::uint64_t file;
    bool created;
    File old;  // contents of a removed file, in case the removal does not survive
  };
  void burn() {
    if (fuse_ && --fuse_ == 0) throw CrashNow{};
  }
  std::map<std::uint64_t, File> files_;
  std::vector<DirOp> dir_ops_;
  std::uint32_t fuse_ = 0;
};

}  // namespace rex::sim
