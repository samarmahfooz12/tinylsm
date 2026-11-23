// TinyLSM public API.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "tinylsm/status.h"

namespace tinylsm {

struct Options {
  size_t write_buffer_size = 4 << 20;    // memtable size before it is flushed to L0
  size_t block_size = 4096;              // SSTable data block size
  int bloom_bits_per_key = 10;           // 0 disables bloom filters
  size_t block_cache_bytes = 8 << 20;    // 0 disables the block cache
  size_t target_file_size = 2 << 20;     // compaction output file size
  int l0_compaction_trigger = 4;         // L0 file count that triggers compaction
  int l0_stop_writes_trigger = 12;       // writers wait while L0 has this many files
  uint64_t max_bytes_level1 = 10 << 20;  // level L holds max_bytes_level1 * 10^(L-1)
  bool sync = false;                     // fsync the WAL on every write
};

// Atomic group of updates.
class WriteBatch {
 public:
  void Put(std::string_view key, std::string_view value);
  void Delete(std::string_view key);
  void Clear() { rep_.clear(), count_ = 0; }
  uint32_t Count() const { return count_; }

 private:
  friend class DBImpl;
  std::string rep_;  // sequence of [type(1) | len-prefixed key | len-prefixed value]
  uint32_t count_ = 0;
};

struct DBStats {
  uint64_t user_bytes, wal_bytes, flush_bytes, compaction_bytes;
  uint64_t flushes, compactions;
  uint64_t block_reads, cache_hits, bloom_checks, bloom_negatives;
  int files_per_level[7];
  uint64_t bytes_per_level[7];
  double WriteAmplification() const {
    return user_bytes ? double(wal_bytes + flush_bytes + compaction_bytes) / double(user_bytes) : 0;
  }
};

class DB {
 public:
  static Status Open(const Options& options, const std::string& dir, std::unique_ptr<DB>* db);
  virtual ~DB() = default;

  virtual Status Put(std::string_view key, std::string_view value) = 0;
  virtual Status Delete(std::string_view key) = 0;
  virtual Status Write(const WriteBatch& batch) = 0;
  // Status::NotFound if the key is absent or deleted.
  virtual Status Get(std::string_view key, std::string* value) = 0;
  // Calls fn(key, value) for live keys in [start, end) in order; fn returns false to stop.
  // An empty `end` means "to the last key".
  virtual Status Scan(std::string_view start, std::string_view end,
                      const std::function<bool(std::string_view, std::string_view)>& fn) = 0;

  // Blocks until no flush or compaction is pending.
  virtual void WaitForBackgroundWork() = 0;
  virtual DBStats Stats() = 0;
};

}  // namespace tinylsm
