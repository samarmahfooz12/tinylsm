// End-to-end DB tests, including a randomized model check across flushes,
// compactions and reopen (recovery).
#include <gtest/gtest.h>

#include <map>
#include <random>

#include "env.h"
#include "tinylsm/db.h"

using namespace tinylsm;

namespace {
fs::path Fresh(const std::string& name) {
  fs::path p = fs::temp_directory_path() / ("tinylsm_db_" + name);
  fs::remove_all(p);
  return p;
}
Options Small() {  // tiny buffers so tests exercise flushes and multi-level compaction
  Options o;
  o.write_buffer_size = 32 << 10;
  o.target_file_size = 32 << 10;
  o.max_bytes_level1 = 128 << 10;
  o.block_size = 1024;
  return o;
}
std::string Key(int i) {
  char b[16];
  std::snprintf(b, sizeof b, "k%07d", i);
  return b;
}
void ExpectMatches(DB* db, const std::map<std::string, std::string>& model, int key_space) {
  for (int i = 0; i < key_space; i++) {
    std::string v;
    Status s = db->Get(Key(i), &v);
    auto it = model.find(Key(i));
    if (it == model.end()) {
      ASSERT_TRUE(s.IsNotFound()) << Key(i) << " " << s.ToString();
    } else {
      ASSERT_TRUE(s.ok()) << Key(i) << " " << s.ToString();
      ASSERT_EQ(v, it->second) << Key(i);
    }
  }
  std::vector<std::pair<std::string, std::string>> scanned;
  ASSERT_TRUE(db->Scan("", "", [&](std::string_view k, std::string_view v) {
                  scanned.emplace_back(k, v);
                  return true;
                }).ok());
  ASSERT_EQ(scanned.size(), model.size());
  size_t i = 0;
  for (auto& kv : model) ASSERT_EQ(scanned[i++], kv);
}
}  // namespace

TEST(DB, PutGetDelete) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), Fresh("basic").string(), &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  ASSERT_TRUE(db->Put("a", "3").ok());
  ASSERT_TRUE(db->Delete("b").ok());
  std::string v;
  ASSERT_TRUE(db->Get("a", &v).ok());
  EXPECT_EQ(v, "3");
  EXPECT_TRUE(db->Get("b", &v).IsNotFound());
  EXPECT_TRUE(db->Get("zzz", &v).IsNotFound());
}

TEST(DB, RecoversFromWalWithoutFlush) {
  fs::path dir = Fresh("wal_recovery");
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(Options(), dir.string(), &db).ok());
    for (int i = 0; i < 1000; i++) ASSERT_TRUE(db->Put(Key(i), "v" + std::to_string(i)).ok());
  }
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), dir.string(), &db).ok());
  for (int i = 0; i < 1000; i++) {
    std::string v;
    ASSERT_TRUE(db->Get(Key(i), &v).ok());
    EXPECT_EQ(v, "v" + std::to_string(i));
  }
}

TEST(DB, RandomOpsMatchModelAcrossCompactionAndReopen) {
  fs::path dir = Fresh("model");
  std::map<std::string, std::string> model;
  std::mt19937 rng(42);
  const int kKeys = 4000;
  for (int round = 0; round < 4; round++) {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(Small(), dir.string(), &db).ok());
    ExpectMatches(db.get(), model, kKeys);  // state survived the reopen
    for (int op = 0; op < 20000; op++) {
      std::string k = Key(rng() % kKeys);
      if (rng() % 5 == 0) {
        ASSERT_TRUE(db->Delete(k).ok());
        model.erase(k);
      } else {
        std::string v = std::to_string(round) + ":" + std::to_string(op) + std::string(rng() % 60, 'x');
        ASSERT_TRUE(db->Put(k, v).ok());
        model[k] = v;
      }
    }
    ExpectMatches(db.get(), model, kKeys);  // reads racing background work
    db->WaitForBackgroundWork();
    ExpectMatches(db.get(), model, kKeys);
    DBStats st = db->Stats();
    EXPECT_GT(st.flushes + st.compactions, 0u);
  }
}

TEST(DB, CompactionBuildsDeeperLevels) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Small(), Fresh("levels").string(), &db).ok());
  std::string value(100, 'v');
  for (int i = 0; i < 30000; i++) ASSERT_TRUE(db->Put(Key((i * 7919) % 30000), value).ok());
  db->WaitForBackgroundWork();
  DBStats st = db->Stats();
  EXPECT_LT(st.files_per_level[0], Small().l0_compaction_trigger);
  EXPECT_GT(st.files_per_level[1] + st.files_per_level[2] + st.files_per_level[3], 0);
  EXPECT_GT(st.compactions, 0u);
  for (int i = 0; i < 30000; i += 97) {
    std::string v;
    ASSERT_TRUE(db->Get(Key(i), &v).ok()) << Key(i);
  }
}

TEST(DB, ScanRange) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Small(), Fresh("scan").string(), &db).ok());
  for (int i = 0; i < 5000; i++) ASSERT_TRUE(db->Put(Key(i), std::to_string(i)).ok());
  for (int i = 0; i < 5000; i += 2) ASSERT_TRUE(db->Delete(Key(i)).ok());
  std::vector<std::string> keys;
  ASSERT_TRUE(db->Scan(Key(100), Key(110), [&](std::string_view k, std::string_view) {
                  keys.emplace_back(k);
                  return true;
                }).ok());
  EXPECT_EQ(keys, (std::vector<std::string>{Key(101), Key(103), Key(105), Key(107), Key(109)}));
}
