// DB implementation: write path, read path, flush, leveled compaction,
// manifest and crash recovery.
#include "tinylsm/db.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "coding.h"
#include "env.h"
#include "memtable.h"
#include "sstable.h"
#include "wal.h"

namespace tinylsm {

namespace {

constexpr int kNumLevels = 7;
constexpr uint64_t kManifestMagic = 0x4d414e49464553ull;  // "MANIFES"

fs::path TablePath(const fs::path& dir, uint64_t n) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%06llu.sst", static_cast<unsigned long long>(n));
  return dir / buf;
}
fs::path LogPath(const fs::path& dir, uint64_t n) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%06llu.log", static_cast<unsigned long long>(n));
  return dir / buf;
}
bool ParseNumber(const fs::path& p, uint64_t* n) {
  std::string stem = p.stem().string();
  if (stem.empty() || stem.find_first_not_of("0123456789") != std::string::npos) return false;
  *n = std::stoull(stem);
  return true;
}

// Atomically replace `to` with `from` (crash-safe manifest install).
Status AtomicRename(const fs::path& from, const fs::path& to) {
#ifdef _WIN32
  if (!MoveFileExW(from.wstring().c_str(), to.wstring().c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    return Status::IOError("MoveFileEx failed");
  return Status::OK();
#else
  std::error_code ec;
  fs::rename(from, to, ec);
  return ec ? Status::IOError("rename: " + ec.message()) : Status::OK();
#endif
}

struct FileMeta {
  uint64_t number = 0, size = 0;
  std::string smallest, largest;
  std::shared_ptr<Table> table;
  fs::path path;
  std::atomic<bool> obsolete{false};
  ~FileMeta() {
    table.reset();  // close the handle first (Windows cannot delete open files)
    if (obsolete) {
      std::error_code ec;
      fs::remove(path, ec);  // if this fails, Recover() deletes the orphan later
    }
  }
  bool Contains(std::string_view k) const { return smallest <= k && k <= largest; }
  bool Overlaps(std::string_view lo, std::string_view hi) const { return !(largest < lo || hi < smallest); }
};
using FilePtr = std::shared_ptr<FileMeta>;

// Immutable snapshot of the LSM shape. L0 newest-first (may overlap);
// L1+ sorted by key and non-overlapping.
struct Version {
  std::array<std::vector<FilePtr>, kNumLevels> files;
  uint64_t LevelBytes(int l) const {
    uint64_t b = 0;
    for (auto& f : files[l]) b += f->size;
    return b;
  }
};

}  // namespace

void WriteBatch::Put(std::string_view key, std::string_view value) {
  rep_.push_back(static_cast<char>(ValueType::kValue));
  PutLengthPrefixed(rep_, key);
  PutLengthPrefixed(rep_, value);
  count_++;
}
void WriteBatch::Delete(std::string_view key) {
  rep_.push_back(static_cast<char>(ValueType::kDelete));
  PutLengthPrefixed(rep_, key);
  PutLengthPrefixed(rep_, {});
  count_++;
}

class DBImpl final : public DB {
 public:
  DBImpl(const Options& o, const std::string& dir) : opt_(o), dir_(dir), cache_(o.block_cache_bytes) {}

  ~DBImpl() override {
    {
      std::lock_guard<std::mutex> l(mu_);
      shutting_down_ = true;
    }
    cv_.notify_all();
    if (bg_.joinable()) bg_.join();
  }

  Status Recover();

  Status Put(std::string_view k, std::string_view v) override {
    WriteBatch b;
    b.Put(k, v);
    return Write(b);
  }
  Status Delete(std::string_view k) override {
    WriteBatch b;
    b.Delete(k);
    return Write(b);
  }
  Status Write(const WriteBatch& batch) override;
  Status Get(std::string_view key, std::string* value) override;
  Status Scan(std::string_view start, std::string_view end,
              const std::function<bool(std::string_view, std::string_view)>& fn) override;
  void WaitForBackgroundWork() override {
    std::unique_lock<std::mutex> l(mu_);
    cv_.wait(l, [&] { return !bg_error_.ok() || (!imm_ && !NeedsCompaction() && !bg_active_); });
  }
  DBStats Stats() override;

 private:
  uint64_t MaxBytes(int level) const {
    uint64_t b = opt_.max_bytes_level1;
    for (int i = 1; i < level; i++) b *= 10;
    return b;
  }
  bool NeedsCompaction() const {
    if (static_cast<int>(current_->files[0].size()) >= opt_.l0_compaction_trigger) return true;
    for (int l = 1; l < kNumLevels - 1; l++)
      if (current_->LevelBytes(l) > MaxBytes(l)) return true;
    return false;
  }

  Status ApplyBatch(std::string_view rep, uint64_t seq, MemTable* mem);
  Status MakeRoomForWrite(std::unique_lock<std::mutex>& l);
  Status WriteManifest(const Version& v, uint64_t log_number);
  Status ReadManifest(Version* v, uint64_t* log_number, bool* exists);
  Status OpenFile(uint64_t number, FilePtr* out);
  // Writes the entries of `it` to new tables (split at target_file_size when split=true).
  Status BuildTables(Iterator* it, const std::function<bool(std::string_view)>& drop_tombstone, bool split,
                     std::atomic<uint64_t>* bytes_counter, std::vector<FilePtr>* out);
  Status FlushMemTable(const std::shared_ptr<MemTable>& mem, std::vector<FilePtr>* out);
  void DeleteObsoleteLogs(uint64_t keep_from);
  void BackgroundThread();
  Status BackgroundFlush(std::unique_lock<std::mutex>& l);
  Status BackgroundCompaction(std::unique_lock<std::mutex>& l);

  const Options opt_;
  const fs::path dir_;
  BlockCache cache_;
  Counters counters_;

  std::mutex mu_;
  std::condition_variable cv_;
  std::thread bg_;
  bool shutting_down_ = false;
  bool bg_active_ = false;
  Status bg_error_;

  std::shared_ptr<MemTable> mem_, imm_;
  std::unique_ptr<LogWriter> log_;
  uint64_t log_number_ = 0;      // WAL of mem_
  uint64_t imm_log_number_ = 0;  // WAL of imm_ (valid while imm_ != nullptr)
  // Oldest WAL that still holds unflushed data. Every manifest must record this:
  // a compaction that finishes while imm_ awaits flush must not retire imm_'s log.
  uint64_t MinLogNeeded() const { return imm_ ? imm_log_number_ : log_number_; }
  std::shared_ptr<const Version> current_ = std::make_shared<Version>();
  std::atomic<uint64_t> next_file_{1};
  uint64_t last_seq_ = 0;
  std::array<std::string, kNumLevels> compact_pointer_;
};

// ------------------------------------------------------------------ write path

Status DBImpl::ApplyBatch(std::string_view rep, uint64_t seq, MemTable* mem) {
  while (!rep.empty()) {
    auto type = static_cast<ValueType>(rep[0]);
    rep.remove_prefix(1);
    std::string_view k, v;
    if (!GetLengthPrefixed(rep, &k) || !GetLengthPrefixed(rep, &v)) return Status::Corruption("bad batch");
    mem->Add(seq++, type, k, v);
  }
  return Status::OK();
}

Status DBImpl::Write(const WriteBatch& batch) {
  if (batch.count_ == 0) return Status::OK();
  std::unique_lock<std::mutex> l(mu_);
  Status s = MakeRoomForWrite(l);
  if (!s.ok()) return s;
  uint64_t seq = last_seq_ + 1;
  std::string record;
  PutFixed64(record, seq);
  PutFixed32(record, batch.count_);
  record += batch.rep_;
  s = log_->AddRecord(record, opt_.sync);  // durable (to the OS) before it is visible
  if (!s.ok()) return s;
  s = ApplyBatch(batch.rep_, seq, mem_.get());
  last_seq_ += batch.count_;
  counters_.wal_bytes += record.size() + 8;
  counters_.user_bytes += batch.rep_.size();
  return s;
}

Status DBImpl::MakeRoomForWrite(std::unique_lock<std::mutex>& l) {
  while (true) {
    if (!bg_error_.ok()) return bg_error_;
    if (static_cast<int>(current_->files[0].size()) >= opt_.l0_stop_writes_trigger) {
      cv_.wait(l);  // too many L0 files: let compaction catch up
    } else if (mem_->ApproximateMemoryUsage() < opt_.write_buffer_size) {
      return Status::OK();
    } else if (imm_) {
      cv_.wait(l);  // previous memtable still being flushed
    } else {
      uint64_t n = next_file_++;
      std::unique_ptr<LogWriter> lw;
      Status s = LogWriter::Open(LogPath(dir_, n), &lw);
      if (!s.ok()) return s;
      log_ = std::move(lw);
      imm_log_number_ = log_number_;
      log_number_ = n;
      imm_ = std::move(mem_);
      mem_ = std::make_shared<MemTable>();
      cv_.notify_all();
    }
  }
}

// ------------------------------------------------------------------- read path

Status DBImpl::Get(std::string_view key, std::string* value) {
  std::shared_ptr<MemTable> mem, imm;
  std::shared_ptr<const Version> v;
  {
    std::lock_guard<std::mutex> l(mu_);
    mem = mem_, imm = imm_, v = current_;
  }
  bool deleted = false;
  if (mem->Get(key, value, &deleted) || (imm && imm->Get(key, value, &deleted)))
    return deleted ? Status::NotFound() : Status::OK();

  auto probe = [&](const FilePtr& f, bool* done) -> Status {
    bool found;
    ValueType type;
    Status s = f->table->Get(key, &found, &type, value);
    if (s.ok() && found) {
      *done = true;
      if (type == ValueType::kDelete) return Status::NotFound();
    }
    return s;
  };
  bool done = false;
  for (auto& f : v->files[0]) {  // newest first
    if (!f->Contains(key)) continue;
    Status s = probe(f, &done);
    if (done || !s.ok()) return s;
  }
  for (int lvl = 1; lvl < kNumLevels; lvl++) {
    auto& files = v->files[lvl];
    auto it = std::lower_bound(files.begin(), files.end(), key,
                               [](const FilePtr& f, std::string_view k) { return f->largest < k; });
    if (it == files.end() || !(*it)->Contains(key)) continue;
    Status s = probe(*it, &done);
    if (done || !s.ok()) return s;
  }
  return Status::NotFound();
}

Status DBImpl::Scan(std::string_view start, std::string_view end,
                    const std::function<bool(std::string_view, std::string_view)>& fn) {
  std::shared_ptr<MemTable> mem, imm;
  std::shared_ptr<const Version> v;
  {
    std::lock_guard<std::mutex> l(mu_);
    mem = mem_, imm = imm_, v = current_;
  }
  std::vector<std::unique_ptr<Iterator>> children;
  children.push_back(std::make_unique<MemTable::Iter>(mem));
  if (imm) children.push_back(std::make_unique<MemTable::Iter>(imm));
  std::string hi = end.empty() ? std::string() : std::string(end);
  for (int lvl = 0; lvl < kNumLevels; lvl++)
    for (auto& f : v->files[lvl])
      if (f->largest >= start && (hi.empty() || f->smallest < hi)) children.push_back(f->table->NewIterator());
  MergingIterator it(std::move(children));
  for (it.Seek(start); it.Valid(); it.Next()) {
    if (!hi.empty() && it.key() >= hi) break;
    if (it.type() == ValueType::kValue && !fn(it.key(), it.value())) break;
  }
  return Status::OK();
}

DBStats DBImpl::Stats() {
  DBStats s{};
  s.user_bytes = counters_.user_bytes, s.wal_bytes = counters_.wal_bytes;
  s.flush_bytes = counters_.flush_bytes, s.compaction_bytes = counters_.compaction_bytes;
  s.flushes = counters_.flushes, s.compactions = counters_.compactions;
  s.block_reads = counters_.block_reads, s.cache_hits = counters_.cache_hits;
  s.bloom_checks = counters_.bloom_checks, s.bloom_negatives = counters_.bloom_negatives;
  std::lock_guard<std::mutex> l(mu_);
  for (int i = 0; i < kNumLevels; i++) {
    s.files_per_level[i] = static_cast<int>(current_->files[i].size());
    s.bytes_per_level[i] = current_->LevelBytes(i);
  }
  return s;
}

// ---------------------------------------------------------- tables & manifest

Status DBImpl::OpenFile(uint64_t number, FilePtr* out) {
  auto f = std::make_shared<FileMeta>();
  f->number = number;
  f->path = TablePath(dir_, number);
  Status s = Table::Open(f->path, number, &cache_, &counters_, &f->table);
  if (!s.ok()) return s;
  std::error_code ec;
  f->size = fs::file_size(f->path, ec);
  *out = std::move(f);
  return Status::OK();
}

Status DBImpl::BuildTables(Iterator* it, const std::function<bool(std::string_view)>& drop_tombstone, bool split,
                           std::atomic<uint64_t>* bytes_counter, std::vector<FilePtr>* out) {
  std::unique_ptr<TableBuilder> builder;
  uint64_t number = 0;
  auto finish = [&]() -> Status {
    Status s = builder->Finish(/*sync=*/opt_.sync);
    if (!s.ok()) return s;
    *bytes_counter += builder->FileSize();
    FilePtr f;
    s = OpenFile(number, &f);
    if (!s.ok()) return s;
    f->smallest = builder->smallest();
    f->largest = builder->largest();
    out->push_back(std::move(f));
    builder.reset();
    return Status::OK();
  };
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    if (it->type() == ValueType::kDelete && drop_tombstone(it->key())) continue;
    if (!builder) {
      number = next_file_++;
      std::unique_ptr<WritableFile> wf;
      Status s = WritableFile::Open(TablePath(dir_, number), &wf);
      if (!s.ok()) return s;
      builder = std::make_unique<TableBuilder>(std::move(wf), opt_.block_size, opt_.bloom_bits_per_key);
    }
    Status s = builder->Add(it->key(), it->type(), it->value());
    if (!s.ok()) return s;
    if (split && builder->FileSize() >= opt_.target_file_size) {
      s = finish();
      if (!s.ok()) return s;
    }
  }
  return builder ? finish() : Status::OK();
}

Status DBImpl::FlushMemTable(const std::shared_ptr<MemTable>& mem, std::vector<FilePtr>* out) {
  std::vector<std::unique_ptr<Iterator>> one;
  one.push_back(std::make_unique<MemTable::Iter>(mem));
  MergingIterator it(std::move(one));  // dedupes versions: keeps the newest per key
  // Tombstones must be kept: they shadow older values in lower levels.
  return BuildTables(&it, [](std::string_view) { return false; }, /*split=*/false, &counters_.flush_bytes, out);
}

// MANIFEST: magic(8) next_file(8) log_number(8) last_seq(8) count(4)
//           { level(1) number(8) size(8) smallest largest }* crc32(4)
Status DBImpl::WriteManifest(const Version& v, uint64_t log_number) {
  std::string rep;
  PutFixed64(rep, kManifestMagic);
  PutFixed64(rep, next_file_.load());
  PutFixed64(rep, log_number);
  PutFixed64(rep, last_seq_);
  uint32_t n = 0;
  for (auto& lvl : v.files) n += static_cast<uint32_t>(lvl.size());
  PutFixed32(rep, n);
  for (int l = 0; l < kNumLevels; l++)
    for (auto& f : v.files[l]) {
      rep.push_back(static_cast<char>(l));
      PutFixed64(rep, f->number);
      PutFixed64(rep, f->size);
      PutLengthPrefixed(rep, f->smallest);
      PutLengthPrefixed(rep, f->largest);
    }
  PutFixed32(rep, Crc32c(rep));
  fs::path tmp = dir_ / "MANIFEST.tmp";
  std::unique_ptr<WritableFile> wf;
  Status s = WritableFile::Open(tmp, &wf);
  if (s.ok()) s = wf->Append(rep);
  if (s.ok()) s = opt_.sync ? wf->Sync() : wf->Flush();
  if (s.ok()) s = wf->Close();
  if (s.ok()) s = AtomicRename(tmp, dir_ / "MANIFEST");
  return s;
}

Status DBImpl::ReadManifest(Version* v, uint64_t* log_number, bool* exists) {
  fs::path p = dir_ / "MANIFEST";
  *exists = fs::exists(p);
  if (!*exists) return Status::OK();
  std::string data;
  Status s = ReadWholeFile(p, &data);
  if (!s.ok()) return s;
  if (data.size() < 40 || Crc32c(data.data(), data.size() - 4) != DecodeFixed32(data.data() + data.size() - 4) ||
      DecodeFixed64(data.data()) != kManifestMagic)
    return Status::Corruption("bad MANIFEST");
  std::string_view in(data.data() + 8, data.size() - 12);
  next_file_ = DecodeFixed64(in.data());
  *log_number = DecodeFixed64(in.data() + 8);
  last_seq_ = DecodeFixed64(in.data() + 16);
  uint32_t n = DecodeFixed32(in.data() + 24);
  in.remove_prefix(28);
  for (uint32_t i = 0; i < n; i++) {
    if (in.size() < 17) return Status::Corruption("truncated MANIFEST");
    int level = static_cast<uint8_t>(in[0]);
    uint64_t number = DecodeFixed64(in.data() + 1);
    in.remove_prefix(17);
    std::string_view lo, hi;
    if (level >= kNumLevels || !GetLengthPrefixed(in, &lo) || !GetLengthPrefixed(in, &hi))
      return Status::Corruption("bad MANIFEST entry");
    FilePtr f;
    s = OpenFile(number, &f);
    if (!s.ok()) return s;
    f->smallest.assign(lo);
    f->largest.assign(hi);
    v->files[level].push_back(std::move(f));
  }
  std::sort(v->files[0].begin(), v->files[0].end(), [](auto& a, auto& b) { return a->number > b->number; });
  for (int l = 1; l < kNumLevels; l++)
    std::sort(v->files[l].begin(), v->files[l].end(), [](auto& a, auto& b) { return a->smallest < b->smallest; });
  return Status::OK();
}

void DBImpl::DeleteObsoleteLogs(uint64_t keep_from) {
  std::error_code ec;
  for (auto& e : fs::directory_iterator(dir_, ec)) {
    uint64_t n;
    if (e.path().extension() == ".log" && ParseNumber(e.path(), &n) && n < keep_from) fs::remove(e.path(), ec);
  }
}

// Open = load MANIFEST, delete orphans, replay WALs into a memtable, flush it to L0,
// then start a fresh WAL. Every step is idempotent, so a crash at any point
// (including during recovery itself) leaves a recoverable directory.
Status DBImpl::Recover() {
  std::error_code ec;
  fs::create_directories(dir_, ec);
  auto v = std::make_shared<Version>();
  uint64_t min_log = 0;
  bool exists;
  Status s = ReadManifest(v.get(), &min_log, &exists);
  if (!s.ok()) return s;

  std::set<uint64_t> live;
  for (auto& lvl : v->files)
    for (auto& f : lvl) live.insert(f->number);
  std::vector<uint64_t> logs;
  uint64_t max_seen = 0;
  for (auto& e : fs::directory_iterator(dir_, ec)) {
    uint64_t n;
    if (!ParseNumber(e.path(), &n)) {
      if (e.path().filename() == "MANIFEST.tmp") fs::remove(e.path(), ec);
      continue;
    }
    max_seen = std::max(max_seen, n);
    if (e.path().extension() == ".sst" && !live.count(n)) fs::remove(e.path(), ec);  // orphan
    if (e.path().extension() == ".log" && n >= min_log) logs.push_back(n);
  }
  next_file_ = std::max(next_file_.load(), max_seen + 1);
  std::sort(logs.begin(), logs.end());

  auto mem = std::make_shared<MemTable>();
  for (uint64_t n : logs) {
    s = ReadLog(LogPath(dir_, n), [&](std::string_view rec) -> Status {
      if (rec.size() < 12) return Status::Corruption("short WAL record");
      uint64_t seq = DecodeFixed64(rec.data());
      uint32_t count = DecodeFixed32(rec.data() + 8);
      Status st = ApplyBatch(rec.substr(12), seq, mem.get());
      last_seq_ = std::max(last_seq_, seq + count - 1);
      return st;
    });
    if (!s.ok()) return s;
  }
  if (!mem->Empty()) {
    std::vector<FilePtr> out;
    s = FlushMemTable(mem, &out);
    if (!s.ok()) return s;
    for (auto& f : out) v->files[0].insert(v->files[0].begin(), f);
  }
  current_ = v;
  log_number_ = next_file_++;
  s = LogWriter::Open(LogPath(dir_, log_number_), &log_);
  if (s.ok()) s = WriteManifest(*current_, log_number_);
  if (!s.ok()) return s;
  DeleteObsoleteLogs(log_number_);
  mem_ = std::make_shared<MemTable>();
  bg_ = std::thread([this] { BackgroundThread(); });
  return Status::OK();
}

// ------------------------------------------------------------- background work

void DBImpl::BackgroundThread() {
  std::unique_lock<std::mutex> l(mu_);
  while (true) {
    cv_.wait(l, [&] { return shutting_down_ || (bg_error_.ok() && (imm_ || NeedsCompaction())); });
    if (shutting_down_) return;
    bg_active_ = true;
    Status s = imm_ ? BackgroundFlush(l) : BackgroundCompaction(l);  // flushes first
    if (!s.ok() && bg_error_.ok()) bg_error_ = s;
    bg_active_ = false;
    cv_.notify_all();
  }
}

Status DBImpl::BackgroundFlush(std::unique_lock<std::mutex>& l) {
  std::shared_ptr<MemTable> imm = imm_;
  l.unlock();
  std::vector<FilePtr> out;
  Status s = FlushMemTable(imm, &out);
  l.lock();
  if (!s.ok()) return s;
  auto v = std::make_shared<Version>(*current_);
  for (auto& f : out) v->files[0].insert(v->files[0].begin(), f);
  // The new manifest says logs older than the live memtable's are no longer needed.
  s = WriteManifest(*v, log_number_);
  if (!s.ok()) return s;
  current_ = v;
  imm_.reset();
  counters_.flushes++;
  DeleteObsoleteLogs(log_number_);
  return Status::OK();
}

Status DBImpl::BackgroundCompaction(std::unique_lock<std::mutex>& l) {
  std::shared_ptr<const Version> v = current_;
  int level = -1;
  std::vector<FilePtr> inputs, next_inputs;
  if (static_cast<int>(v->files[0].size()) >= opt_.l0_compaction_trigger) {
    level = 0;
    inputs = v->files[0];  // all of L0 (files may overlap each other)
  } else {
    double best = 1.0;
    for (int lvl = 1; lvl < kNumLevels - 1; lvl++) {
      double score = double(v->LevelBytes(lvl)) / double(MaxBytes(lvl));
      if (score > best) best = score, level = lvl;
    }
    if (level < 0) return Status::OK();
    const auto& files = v->files[level];  // round-robin through the key space
    auto it = std::find_if(files.begin(), files.end(),
                           [&](const FilePtr& f) { return f->smallest > compact_pointer_[level]; });
    inputs.push_back(it == files.end() ? files.front() : *it);
  }
  std::string lo = inputs[0]->smallest, hi = inputs[0]->largest;
  for (auto& f : inputs) lo = std::min(lo, f->smallest), hi = std::max(hi, f->largest);
  const int out_level = level + 1;
  for (auto& f : v->files[out_level])
    if (f->Overlaps(lo, hi)) next_inputs.push_back(f);
  compact_pointer_[level] = hi;

  auto install = [&](const std::vector<FilePtr>& added) -> Status {
    auto nv = std::make_shared<Version>(*current_);
    std::set<const FileMeta*> gone;
    for (auto& f : inputs) gone.insert(f.get());
    for (auto& f : next_inputs) gone.insert(f.get());
    for (auto& lvl : nv->files)
      lvl.erase(std::remove_if(lvl.begin(), lvl.end(), [&](const FilePtr& f) { return gone.count(f.get()) > 0; }),
                lvl.end());
    auto& dst = nv->files[out_level];
    dst.insert(dst.end(), added.begin(), added.end());
    std::sort(dst.begin(), dst.end(), [](auto& a, auto& b) { return a->smallest < b->smallest; });
    Status s = WriteManifest(*nv, MinLogNeeded());
    if (!s.ok()) return s;
    current_ = nv;
    counters_.compactions++;
    return Status::OK();
  };

  if (level > 0 && next_inputs.empty()) {  // trivial move: no overlap below, just relink the file
    return install(inputs);
  }

  l.unlock();
  std::vector<std::unique_ptr<Iterator>> children;  // newest data first
  for (auto& f : inputs) children.push_back(f->table->NewIterator());
  for (auto& f : next_inputs) children.push_back(f->table->NewIterator());
  MergingIterator it(std::move(children));
  // A tombstone can be dropped once no deeper level could still hold an older value.
  auto drop = [&](std::string_view key) {
    for (int lvl = out_level + 1; lvl < kNumLevels; lvl++)
      for (auto& f : v->files[lvl])
        if (f->Contains(key)) return false;
    return true;
  };
  std::vector<FilePtr> out;
  Status s = BuildTables(&it, drop, /*split=*/true, &counters_.compaction_bytes, &out);
  l.lock();
  if (!s.ok()) return s;
  s = install(out);
  if (!s.ok()) return s;
  for (auto& f : inputs) f->obsolete = true;  // deleted once the last reader lets go
  for (auto& f : next_inputs) f->obsolete = true;
  return Status::OK();
}

Status DB::Open(const Options& options, const std::string& dir, std::unique_ptr<DB>* db) {
  auto impl = std::make_unique<DBImpl>(options, dir);
  Status s = impl->Recover();
  if (s.ok()) *db = std::move(impl);
  return s;
}

}  // namespace tinylsm
