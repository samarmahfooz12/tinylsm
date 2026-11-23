// Component tests: encoding, skiplist memtable, WAL torn tails, SSTables, bloom filters.
#include <gtest/gtest.h>

#include <map>
#include <random>

#include "bloom.h"
#include "coding.h"
#include "memtable.h"
#include "sstable.h"
#include "wal.h"

using namespace tinylsm;

namespace {
fs::path TempDir(const std::string& name) {
  fs::path p = fs::temp_directory_path() / ("tinylsm_" + name);
  fs::remove_all(p);
  fs::create_directories(p);
  return p;
}
}  // namespace

TEST(Coding, VarintRoundTrip) {
  std::string buf;
  for (uint32_t v : {0u, 1u, 127u, 128u, 300u, 1u << 20, 0xffffffffu}) PutVarint32(buf, v);
  std::string_view in(buf);
  for (uint32_t v : {0u, 1u, 127u, 128u, 300u, 1u << 20, 0xffffffffu}) {
    uint32_t got;
    ASSERT_TRUE(GetVarint32(in, &got));
    EXPECT_EQ(got, v);
  }
  EXPECT_TRUE(in.empty());
}

TEST(Coding, Crc32cKnownValue) {
  EXPECT_EQ(Crc32c("123456789", 9), 0xE3069283u);  // standard CRC-32C check value
}

TEST(MemTable, NewestVersionWinsAndOrderIsSorted) {
  auto m = std::make_shared<MemTable>();
  m->Add(1, ValueType::kValue, "b", "b1");
  m->Add(2, ValueType::kValue, "a", "a1");
  m->Add(3, ValueType::kValue, "b", "b2");
  m->Add(4, ValueType::kDelete, "a", "");
  std::string v;
  bool del;
  ASSERT_TRUE(m->Get("b", &v, &del));
  EXPECT_FALSE(del);
  EXPECT_EQ(v, "b2");
  ASSERT_TRUE(m->Get("a", &v, &del));
  EXPECT_TRUE(del);
  EXPECT_FALSE(m->Get("c", &v, &del));

  std::vector<std::unique_ptr<Iterator>> one;
  one.push_back(std::make_unique<MemTable::Iter>(m));
  MergingIterator it(std::move(one));
  std::vector<std::pair<std::string, std::string>> seen;
  for (it.SeekToFirst(); it.Valid(); it.Next()) seen.emplace_back(it.key(), it.value());
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[0].first, "a");
  EXPECT_EQ(seen[1], (std::pair<std::string, std::string>{"b", "b2"}));
}

TEST(MemTable, RandomAgainstStdMap) {
  auto m = std::make_shared<MemTable>();
  std::map<std::string, std::string> model;
  std::mt19937 rng(7);
  for (uint64_t seq = 1; seq <= 20000; seq++) {
    std::string k = "k" + std::to_string(rng() % 2000);
    std::string v = "v" + std::to_string(seq);
    m->Add(seq, ValueType::kValue, k, v);
    model[k] = v;
  }
  for (auto& [k, v] : model) {
    std::string got;
    bool del;
    ASSERT_TRUE(m->Get(k, &got, &del));
    EXPECT_EQ(got, v);
  }
}

TEST(Wal, IgnoresTornTail) {
  fs::path dir = TempDir("wal");
  fs::path p = dir / "1.log";
  {
    std::unique_ptr<LogWriter> w;
    ASSERT_TRUE(LogWriter::Open(p, &w).ok());
    for (int i = 0; i < 100; i++) ASSERT_TRUE(w->AddRecord("record-" + std::to_string(i), false).ok());
  }
  auto size = fs::file_size(p);
  fs::resize_file(p, size - 3);  // simulate a crash mid-append
  int n = 0;
  uint64_t dropped = 0;
  ASSERT_TRUE(ReadLog(p, [&](std::string_view r) {
                EXPECT_EQ(r, "record-" + std::to_string(n++));
                return Status::OK();
              }, &dropped).ok());
  EXPECT_EQ(n, 99);
  EXPECT_GT(dropped, 0u);
}

TEST(Wal, DetectsCorruption) {
  fs::path dir = TempDir("walc");
  fs::path p = dir / "1.log";
  {
    std::unique_ptr<LogWriter> w;
    ASSERT_TRUE(LogWriter::Open(p, &w).ok());
    for (int i = 0; i < 10; i++) ASSERT_TRUE(w->AddRecord(std::string(50, 'a' + i), false).ok());
  }
  std::string data;
  ASSERT_TRUE(ReadWholeFile(p, &data).ok());
  data[5 * 58 + 20] ^= 1;  // flip a bit inside record 5
  {
    std::FILE* f = std::fopen(p.string().c_str(), "wb");
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
  }
  int n = 0;
  ASSERT_TRUE(ReadLog(p, [&](std::string_view) { n++; return Status::OK(); }).ok());
  EXPECT_EQ(n, 5);  // stops at the corrupt record
}

TEST(Bloom, FalsePositiveRateNearTheory) {
  std::vector<uint64_t> hashes;
  for (int i = 0; i < 10000; i++) hashes.push_back(Hash64("key" + std::to_string(i)));
  std::string f = BuildBloomFilter(hashes, 10);
  for (auto h : hashes) ASSERT_TRUE(BloomMayContain(f, h));  // no false negatives
  int fp = 0;
  for (int i = 0; i < 10000; i++) fp += BloomMayContain(f, Hash64("missing" + std::to_string(i)));
  EXPECT_LT(fp, 200);  // theory ~0.8% at 10 bits/key
}

TEST(SSTable, BuildReadIterate) {
  fs::path dir = TempDir("sst");
  fs::path p = dir / "000001.sst";
  std::map<std::string, std::string> model;
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::Open(p, &wf).ok());
    TableBuilder b(std::move(wf), 512, 10);
    for (int i = 0; i < 5000; i++) {
      char k[16];
      std::snprintf(k, sizeof k, "key%06d", i * 2);
      model[k] = std::string(20, 'a' + i % 26);
      ASSERT_TRUE(b.Add(k, i % 10 == 0 ? ValueType::kDelete : ValueType::kValue, model[k]).ok());
    }
    ASSERT_TRUE(b.Finish(false).ok());
  }
  Counters c;
  BlockCache cache(1 << 20);
  std::shared_ptr<Table> t;
  ASSERT_TRUE(Table::Open(p, 1, &cache, &c, &t).ok());
  EXPECT_EQ(t->NumEntries(), 5000u);
  int i = 0;
  for (auto& [k, v] : model) {
    bool found;
    ValueType type;
    std::string got;
    ASSERT_TRUE(t->Get(k, &found, &type, &got).ok());
    ASSERT_TRUE(found);
    if (i % 10 == 0) EXPECT_EQ(type, ValueType::kDelete);
    else EXPECT_EQ(got, v);
    i++;
  }
  bool found;
  ValueType type;
  std::string got;
  ASSERT_TRUE(t->Get("key000001", &found, &type, &got).ok());  // odd keys are absent
  EXPECT_FALSE(found);

  auto it = t->NewIterator();
  it->Seek("key004001");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "key004002");
  size_t n = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next()) n++;
  EXPECT_EQ(n, 5000u);
}
