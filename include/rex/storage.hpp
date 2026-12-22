// Stable storage for one Raft node: an append-only log of checksummed records in numbered generation files.
//
// A Write with a snapshot starts a new generation holding the complete state; older generations are deleted
// only after the new file and its directory entry are durable. Recovery uses the newest generation whose base
// is complete, reads up to the first damaged record, and rewrites the result as a fresh generation, so a torn
// tail is never appended to.
//
// record: u32 length | u32 crc32c(type, payload) | u8 type | payload
#pragma once
#include <algorithm>
#include <stdexcept>
#include <string>

#include "rex/codec.hpp"
#include "rex/raft.hpp"

namespace rex {

// The file operations storage needs. PosixDisk talks to the kernel; the simulator's SimDisk models lost and
// torn writes. Files are named by generation number.
class Disk {
 public:
  virtual ~Disk() = default;
  virtual std::vector<std::uint64_t> list() = 0;
  virtual Bytes read(std::uint64_t file) = 0;
  virtual void create(std::uint64_t file) = 0;
  virtual void append(std::uint64_t file, ByteView data) = 0;
  virtual void sync(std::uint64_t file) = 0;
  virtual void sync_dir() = 0;
  virtual void remove(std::uint64_t file) = 0;
};

class Storage {
 public:
  explicit Storage(Disk& disk) : disk_(disk) {}

  // Read the stored state and leave storage ready for write(). Everything returned is durable again on return.
  raft::Restored recover() {
    auto files = disk_.list();
    std::sort(files.rbegin(), files.rend());
    raft::Restored state;
    bool found = false;
    for (const std::uint64_t f : files) {
      if (parse(disk_.read(f), state)) {
        found = true;
        break;
      }
    }
    // An incomplete first generation is a crash during the very first start, before anything was promised.
    // Any other unreadable set of files is damage we must not paper over.
    if (!found && !files.empty() && files.front() != 1) throw std::runtime_error("storage: no usable generation");
    if (!found) {
      // Clear the remains so that a crash during this start is recognised as a first start again.
      state = raft::Restored{};
      for (const std::uint64_t f : files) disk_.remove(f);
      disk_.sync_dir();
      files.clear();
    }
    generation_ = files.empty() ? 0 : files.front();
    old_ = files;
    raft::Write w;
    w.snapshot = state.snapshot;
    w.hard_state = state.hard_state;
    w.entries = state.entries;
    write(w);
    sync();
    return state;
  }

  // Hand bytes to the operating system. Not durable until sync() returns.
  void write(const raft::Write& w) {
    buf_.clear();
    if (w.snapshot) {
      if (generation_) old_.push_back(generation_);
      disk_.create(++generation_);
      new_file_ = true;
      Bytes p;
      Writer pw(p);
      pw.put(kMagic);
      pw.put(w.snapshot->index);
      pw.put(w.snapshot->term);
      pw.put(static_cast<std::uint8_t>(w.snapshot->data != nullptr));
      if (w.snapshot->data) pw.put_bytes(*w.snapshot->data);
      record(Type::Base, p);
    }
    if (w.hard_state) {
      Bytes p;
      Writer pw(p);
      pw.put(w.hard_state->term);
      pw.put(std::uint64_t{w.hard_state->vote});
      record(Type::HardState, p);
    }
    for (const auto& e : w.entries) {
      scratch_.clear();
      Writer pw(scratch_);
      encode_entry(pw, e);
      record(Type::Entry, scratch_);
    }
    if (w.snapshot) record(Type::BaseComplete, {});
    disk_.append(generation_, buf_);
  }

  void sync() {
#ifdef REX_BUG_SKIP_FSYNC
    return;
#endif
    disk_.sync(generation_);
    if (new_file_) {
      disk_.sync_dir();
      new_file_ = false;
    }
    for (const std::uint64_t f : old_) disk_.remove(f);
    old_.clear();
  }

 private:
  enum class Type : std::uint8_t { Base = 1, HardState = 2, Entry = 3, BaseComplete = 4 };
  static constexpr std::uint64_t kMagic = 0x31474f4c58455231ULL;

  static std::uint32_t checksum(std::uint8_t type, ByteView payload) {
    return crc32c(payload, crc32c(ByteView(&type, 1)));
  }

  void record(Type type, ByteView payload) {
    Writer w(buf_);
    const auto t = static_cast<std::uint8_t>(type);
    w.put(static_cast<std::uint32_t>(payload.size()));
    w.put(checksum(t, payload));
    w.put(t);
    buf_.insert(buf_.end(), payload.begin(), payload.end());
  }

  // Returns false if the file does not contain a complete base.
  static bool parse(const Bytes& file, raft::Restored& out) {
    out = raft::Restored{};
    bool have_base = false, complete = false;
    std::size_t pos = 0;
    while (file.size() - pos >= 9) {
      std::uint32_t len, crc;
      std::memcpy(&len, file.data() + pos, 4);
      std::memcpy(&crc, file.data() + pos + 4, 4);
      const std::uint8_t type = file[pos + 8];
      if (len > file.size() - pos - 9) break;
      const ByteView payload(file.data() + pos + 9, len);
#ifndef REX_BUG_IGNORE_CHECKSUM
      if (crc != checksum(type, payload)) break;
#endif
      pos += 9 + len;
      Reader r(payload);
      if (type == static_cast<std::uint8_t>(Type::Base)) {
        if (r.get<std::uint64_t>() != kMagic) return false;
        out.snapshot.index = r.get<std::uint64_t>();
        out.snapshot.term = r.get<std::uint64_t>();
        if (r.get<std::uint8_t>()) {
          const ByteView b = r.get_bytes();
          out.snapshot.data = std::make_shared<const Bytes>(b.begin(), b.end());
        }
        have_base = true;
      } else if (type == static_cast<std::uint8_t>(Type::HardState)) {
        out.hard_state.term = r.get<std::uint64_t>();
        out.hard_state.vote = static_cast<raft::NodeId>(r.get<std::uint64_t>());
      } else if (type == static_cast<std::uint8_t>(Type::Entry)) {
        raft::Entry e = decode_entry(r);
        const raft::Index first = out.snapshot.index + 1;
        if (!r.ok() || e.index < first || e.index > first + out.entries.size()) break;
        out.entries.resize(static_cast<std::size_t>(e.index - first));  // a later record replaces the suffix
        out.entries.push_back(std::move(e));
      } else if (type == static_cast<std::uint8_t>(Type::BaseComplete)) {
        complete = true;
      } else {
        break;
      }
      if (!r.done() || !have_base) break;
    }
    return complete;
  }

  Disk& disk_;
  std::uint64_t generation_ = 0;  // file being appended to; 0 before recover()
  bool new_file_ = false;
  std::vector<std::uint64_t> old_;
  Bytes buf_, scratch_;
};

}  // namespace rex
