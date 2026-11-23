#include "sstable.h"

#include <algorithm>

#include "bloom.h"
#include "coding.h"

namespace tinylsm {

namespace {
constexpr uint64_t kMagic = 0x54696e794c534d31ull;  // "TinyLSM1"
constexpr size_t kFooterSize = 48;
}  // namespace

// ---------------------------------------------------------------- BlockCache
std::shared_ptr<const std::string> BlockCache::Lookup(uint64_t file, uint64_t offset) {
  std::lock_guard<std::mutex> l(mu_);
  auto it = map_.find({file, offset});
  if (it == map_.end()) return nullptr;
  lru_.splice(lru_.begin(), lru_, it->second);
  return it->second->second;
}

void BlockCache::Insert(uint64_t file, uint64_t offset, std::shared_ptr<const std::string> block) {
  if (capacity_ == 0) return;
  std::lock_guard<std::mutex> l(mu_);
  Key k{file, offset};
  if (map_.count(k)) return;
  usage_ += block->size();
  lru_.emplace_front(k, std::move(block));
  map_[k] = lru_.begin();
  while (usage_ > capacity_ && !lru_.empty()) {
    usage_ -= lru_.back().second->size();
    map_.erase(lru_.back().first);
    lru_.pop_back();
  }
}

// -------------------------------------------------------------- TableBuilder
TableBuilder::TableBuilder(std::unique_ptr<WritableFile> file, size_t block_size, int bloom_bits_per_key)
    : file_(std::move(file)), block_size_(block_size), bloom_bits_(bloom_bits_per_key) {}

Status TableBuilder::WriteRaw(std::string_view data, uint64_t* off, uint32_t* size) {
  std::string trailer;
  PutFixed32(trailer, Crc32c(data));
  Status s = file_->Append(data);
  if (s.ok()) s = file_->Append(trailer);
  if (!s.ok()) return s;
  *off = offset_;
  *size = static_cast<uint32_t>(data.size());
  offset_ += data.size() + 4;
  return Status::OK();
}

Status TableBuilder::Add(std::string_view key, ValueType type, std::string_view value) {
  if (num_entries_ == 0) smallest_.assign(key);
  block_.push_back(static_cast<char>(type));
  PutLengthPrefixed(block_, key);
  PutLengthPrefixed(block_, value);
  last_key_.assign(key);
  if (bloom_bits_ > 0) key_hashes_.push_back(Hash64(key));
  num_entries_++;
  if (block_.size() >= block_size_) return FlushBlock();
  return Status::OK();
}

Status TableBuilder::FlushBlock() {
  if (block_.empty()) return Status::OK();
  uint64_t off;
  uint32_t size;
  Status s = WriteRaw(block_, &off, &size);
  if (!s.ok()) return s;
  PutLengthPrefixed(index_, last_key_);
  PutFixed64(index_, off);
  PutFixed32(index_, size);
  block_.clear();
  return Status::OK();
}

Status TableBuilder::Finish(bool sync) {
  Status s = FlushBlock();
  uint64_t filter_off = 0, index_off = 0;
  uint32_t filter_size = 0, index_size = 0;
  std::string filter = bloom_bits_ > 0 ? BuildBloomFilter(key_hashes_, bloom_bits_) : std::string();
  if (s.ok()) s = WriteRaw(filter, &filter_off, &filter_size);
  if (s.ok()) s = WriteRaw(index_, &index_off, &index_size);
  if (!s.ok()) return s;
  std::string footer;
  PutFixed64(footer, filter_off);
  PutFixed32(footer, filter_size);
  PutFixed64(footer, index_off);
  PutFixed32(footer, index_size);
  PutFixed64(footer, num_entries_);
  PutFixed64(footer, 0);
  PutFixed64(footer, kMagic);
  s = file_->Append(footer);
  offset_ += footer.size();
  if (s.ok() && sync) s = file_->Sync();
  if (s.ok()) s = file_->Close();
  return s;
}

// --------------------------------------------------------------------- Table
Status Table::Open(const fs::path& path, uint64_t file_number, BlockCache* cache, Counters* counters,
                   std::shared_ptr<Table>* out) {
  auto t = std::make_shared<Table>();
  Status s = RandomAccessFile::Open(path, &t->file_);
  if (!s.ok()) return s;
  uint64_t size = t->file_->Size();
  if (size < kFooterSize) return Status::Corruption("table too small: " + path.string());
  std::string footer;
  s = t->file_->Read(size - kFooterSize, kFooterSize, &footer);
  if (!s.ok()) return s;
  const char* p = footer.data();
  if (DecodeFixed64(p + 40) != kMagic) return Status::Corruption("bad table magic: " + path.string());
  uint64_t filter_off = DecodeFixed64(p), index_off = DecodeFixed64(p + 12);
  uint32_t filter_size = DecodeFixed32(p + 8), index_size = DecodeFixed32(p + 20);
  t->num_entries_ = DecodeFixed64(p + 24);

  auto read_checked = [&](uint64_t off, uint32_t n, std::string* dst) -> Status {
    std::string buf;
    Status st = t->file_->Read(off, n + 4, &buf);
    if (!st.ok()) return st;
    if (Crc32c(buf.data(), n) != DecodeFixed32(buf.data() + n)) return Status::Corruption("checksum mismatch");
    buf.resize(n);
    *dst = std::move(buf);
    return Status::OK();
  };
  std::string index;
  s = read_checked(filter_off, filter_size, &t->filter_);
  if (s.ok()) s = read_checked(index_off, index_size, &index);
  if (!s.ok()) return s;
  std::string_view in(index);
  while (!in.empty()) {
    std::string_view k;
    if (!GetLengthPrefixed(in, &k) || in.size() < 12) return Status::Corruption("bad index");
    t->index_.push_back({std::string(k), DecodeFixed64(in.data()), DecodeFixed32(in.data() + 8)});
    in.remove_prefix(12);
  }
  t->file_number_ = file_number;
  t->cache_ = cache;
  t->counters_ = counters;
  *out = std::move(t);
  return Status::OK();
}

bool Table::ParseBlock(std::string_view in, std::vector<BlockEntry>* out) {
  out->clear();
  while (!in.empty()) {
    BlockEntry e;
    e.type = static_cast<ValueType>(in[0]);
    in.remove_prefix(1);
    if (!GetLengthPrefixed(in, &e.key) || !GetLengthPrefixed(in, &e.value)) return false;
    out->push_back(e);
  }
  return true;
}

Status Table::ReadBlock(size_t i, std::shared_ptr<const std::string>* out) const {
  const IndexEntry& ie = index_[i];
  if (cache_) {
    if ((*out = cache_->Lookup(file_number_, ie.offset))) {
      if (counters_) counters_->cache_hits++;
      return Status::OK();
    }
  }
  std::string buf;
  Status s = file_->Read(ie.offset, ie.size + 4, &buf);
  if (!s.ok()) return s;
  if (Crc32c(buf.data(), ie.size) != DecodeFixed32(buf.data() + ie.size))
    return Status::Corruption("block checksum mismatch");
  buf.resize(ie.size);
  if (counters_) counters_->block_reads++;
  auto block = std::make_shared<const std::string>(std::move(buf));
  if (cache_) cache_->Insert(file_number_, ie.offset, block);
  *out = std::move(block);
  return Status::OK();
}

size_t Table::FindBlock(std::string_view key) const {
  auto it = std::lower_bound(index_.begin(), index_.end(), key,
                             [](const IndexEntry& e, std::string_view k) { return e.last_key < k; });
  return static_cast<size_t>(it - index_.begin());
}

Status Table::Get(std::string_view key, bool* found, ValueType* type, std::string* value) const {
  *found = false;
  if (!filter_.empty()) {
    if (counters_) counters_->bloom_checks++;
    if (!BloomMayContain(filter_, Hash64(key))) {
      if (counters_) counters_->bloom_negatives++;
      return Status::OK();
    }
  }
  size_t b = FindBlock(key);
  if (b == index_.size()) return Status::OK();
  std::shared_ptr<const std::string> block;
  Status s = ReadBlock(b, &block);
  if (!s.ok()) return s;
  std::vector<BlockEntry> entries;
  if (!ParseBlock(*block, &entries)) return Status::Corruption("bad block");
  auto it = std::lower_bound(entries.begin(), entries.end(), key,
                             [](const BlockEntry& e, std::string_view k) { return e.key < k; });
  if (it != entries.end() && it->key == key) {
    *found = true;
    *type = it->type;
    if (it->type == ValueType::kValue) value->assign(it->value);
  }
  return Status::OK();
}

namespace {
class TableIterator final : public Iterator {
 public:
  explicit TableIterator(std::shared_ptr<const Table> t) : table_(std::move(t)) {}
  bool Valid() const override { return pos_ < entries_.size(); }
  void SeekToFirst() override { LoadBlock(0), pos_ = 0, SkipEmpty(); }
  void Seek(std::string_view target) override {
    LoadBlock(table_->FindBlock(target));
    pos_ = static_cast<size_t>(
        std::lower_bound(entries_.begin(), entries_.end(), target,
                         [](const Table::BlockEntry& e, std::string_view k) { return e.key < k; }) -
        entries_.begin());
    SkipEmpty();
  }
  void Next() override {
    pos_++;
    SkipEmpty();
  }
  std::string_view key() const override { return entries_[pos_].key; }
  std::string_view value() const override { return entries_[pos_].value; }
  ValueType type() const override { return entries_[pos_].type; }

 private:
  void LoadBlock(size_t b) {
    block_idx_ = b;
    entries_.clear();
    block_.reset();
    pos_ = 0;
    if (b >= table_->NumBlocks()) return;
    if (!table_->ReadBlock(b, &block_).ok() || !Table::ParseBlock(*block_, &entries_)) entries_.clear();
  }
  void SkipEmpty() {
    while (pos_ >= entries_.size() && block_idx_ + 1 < table_->NumBlocks()) {
      LoadBlock(block_idx_ + 1);
    }
  }
  std::shared_ptr<const Table> table_;
  std::shared_ptr<const std::string> block_;
  std::vector<Table::BlockEntry> entries_;
  size_t block_idx_ = 0, pos_ = 0;
};
}  // namespace

std::unique_ptr<Iterator> Table::NewIterator() const {
  return std::make_unique<TableIterator>(shared_from_this());
}

}  // namespace tinylsm
