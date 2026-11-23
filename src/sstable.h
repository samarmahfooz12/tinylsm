// Sorted String Table: immutable on-disk file of sorted key/value entries.
//
//   [data block 0][crc32] ... [data block n][crc32]
//   [bloom filter][crc32] [index block][crc32] [footer: 48 bytes]
//
// data block entry : type(1) | varint-len key | varint-len value
// index entry      : varint-len last_key | offset(8) | size(4)
// footer           : filter_off(8) filter_size(4) index_off(8) index_size(4)
//                    num_entries(8) reserved(8) magic(8)
#pragma once
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "env.h"
#include "iterator.h"

namespace tinylsm {

struct Counters {
  std::atomic<uint64_t> block_reads{0};      // data blocks read from the file system
  std::atomic<uint64_t> cache_hits{0};       // data blocks served from the block cache
  std::atomic<uint64_t> bloom_checks{0};     // table lookups that consulted a bloom filter
  std::atomic<uint64_t> bloom_negatives{0};  // ...where the filter ruled the table out
  std::atomic<uint64_t> wal_bytes{0};
  std::atomic<uint64_t> flush_bytes{0};
  std::atomic<uint64_t> compaction_bytes{0};
  std::atomic<uint64_t> user_bytes{0};
  std::atomic<uint64_t> flushes{0};
  std::atomic<uint64_t> compactions{0};
};

// LRU cache of uncompressed data blocks, keyed by (file number, block offset).
class BlockCache {
 public:
  explicit BlockCache(size_t capacity_bytes) : capacity_(capacity_bytes) {}
  std::shared_ptr<const std::string> Lookup(uint64_t file, uint64_t offset);
  void Insert(uint64_t file, uint64_t offset, std::shared_ptr<const std::string> block);

 private:
  struct Key {
    uint64_t file, offset;
    bool operator==(const Key& o) const { return file == o.file && offset == o.offset; }
  };
  struct KeyHash {
    size_t operator()(const Key& k) const { return std::hash<uint64_t>()(k.file * 0x9E3779B97F4A7C15ull ^ k.offset); }
  };
  using Entry = std::pair<Key, std::shared_ptr<const std::string>>;
  size_t capacity_, usage_ = 0;
  std::list<Entry> lru_;  // front = most recently used
  std::unordered_map<Key, std::list<Entry>::iterator, KeyHash> map_;
  std::mutex mu_;
};

class TableBuilder {
 public:
  TableBuilder(std::unique_ptr<WritableFile> file, size_t block_size, int bloom_bits_per_key);
  // REQUIRES: keys added in strictly increasing order.
  Status Add(std::string_view key, ValueType type, std::string_view value);
  Status Finish(bool sync);
  uint64_t FileSize() const { return offset_; }
  uint64_t NumEntries() const { return num_entries_; }
  const std::string& smallest() const { return smallest_; }
  const std::string& largest() const { return last_key_; }

 private:
  Status FlushBlock();
  Status WriteRaw(std::string_view data, uint64_t* off, uint32_t* size);

  std::unique_ptr<WritableFile> file_;
  size_t block_size_;
  int bloom_bits_;
  std::string block_, index_, smallest_, last_key_;
  std::vector<uint64_t> key_hashes_;
  uint64_t offset_ = 0, num_entries_ = 0;
};

class Table : public std::enable_shared_from_this<Table> {
 public:
  static Status Open(const fs::path& path, uint64_t file_number, BlockCache* cache, Counters* counters,
                     std::shared_ptr<Table>* out);

  // *found = true if this table has an entry (value or tombstone) for key.
  Status Get(std::string_view key, bool* found, ValueType* type, std::string* value) const;
  std::unique_ptr<Iterator> NewIterator() const;
  uint64_t NumEntries() const { return num_entries_; }

  struct BlockEntry {
    std::string_view key, value;
    ValueType type;
  };
  static bool ParseBlock(std::string_view block, std::vector<BlockEntry>* out);
  Status ReadBlock(size_t index, std::shared_ptr<const std::string>* out) const;
  size_t NumBlocks() const { return index_.size(); }
  // first block whose last key >= key (== NumBlocks() if none)
  size_t FindBlock(std::string_view key) const;

 private:
  struct IndexEntry {
    std::string last_key;
    uint64_t offset;
    uint32_t size;
  };
  std::unique_ptr<RandomAccessFile> file_;
  uint64_t file_number_ = 0, num_entries_ = 0;
  std::vector<IndexEntry> index_;
  std::string filter_;
  BlockCache* cache_ = nullptr;
  Counters* counters_ = nullptr;
};

}  // namespace tinylsm
