// Benchmark TinyLSM (and LevelDB, when built with it) on the same workloads.
//
//   bench --engine=tinylsm|leveldb --num=1000000 --value_size=100 --dir=bench_db
//
// Workloads (run in order on one DB):
//   fillrandom   N puts of keys in random order
//   readrandom   N gets of existing keys (uniform)
//   readmissing  N gets of keys that were never written (exercises bloom filters)
//   ycsb_a       N ops, 50% read / 50% update, zipfian keys
//   ycsb_b       N ops, 95% read /  5% update, zipfian keys
//   ycsb_c       N ops, 100% read, zipfian keys
//   scan100      N/100 range scans of 100 keys
// Prints one JSON line per workload.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "tinylsm/db.h"

#ifdef HAVE_LEVELDB
#include <leveldb/cache.h>
#include <leveldb/db.h>
#include <leveldb/filter_policy.h>
#include <leveldb/write_batch.h>
#endif

namespace fs = std::filesystem;

// ------------------------------------------------------------------ engines
struct Engine {
  virtual ~Engine() = default;
  virtual bool Put(const std::string& k, const std::string& v) = 0;
  virtual bool Get(const std::string& k, std::string* v) = 0;  // true if found
  virtual int Scan(const std::string& start, int n) = 0;
  virtual void Settle() {}
  virtual std::string Extra() { return ""; }
};

int g_bloom_bits = 10;

struct TinyEngine : Engine {
  std::unique_ptr<tinylsm::DB> db;
  explicit TinyEngine(const std::string& dir) {
    tinylsm::Options o;  // defaults: 4 MB memtable, 2 MB files, 10-bit bloom, 8 MB block cache
    o.bloom_bits_per_key = g_bloom_bits;
    auto s = tinylsm::DB::Open(o, dir, &db);
    if (!s.ok()) std::fprintf(stderr, "open: %s\n", s.ToString().c_str()), std::exit(1);
  }
  bool Put(const std::string& k, const std::string& v) override { return db->Put(k, v).ok(); }
  bool Get(const std::string& k, std::string* v) override { return db->Get(k, v).ok(); }
  int Scan(const std::string& start, int n) override {
    int c = 0;
    db->Scan(start, "", [&](std::string_view, std::string_view) { return ++c < n; });
    return c;
  }
  void Settle() override { db->WaitForBackgroundWork(); }
  std::string Extra() override {
    auto s = db->Stats();
    char b[512];
    std::snprintf(b, sizeof b,
                  ", \"write_amp\": %.2f, \"block_reads\": %llu, \"cache_hits\": %llu, \"bloom_checks\": %llu, "
                  "\"bloom_negatives\": %llu, \"files_l0_l1_l2_l3\": [%d,%d,%d,%d]",
                  s.WriteAmplification(), (unsigned long long)s.block_reads, (unsigned long long)s.cache_hits,
                  (unsigned long long)s.bloom_checks, (unsigned long long)s.bloom_negatives, s.files_per_level[0],
                  s.files_per_level[1], s.files_per_level[2], s.files_per_level[3]);
    return b;
  }
};

#ifdef HAVE_LEVELDB
struct LevelEngine : Engine {
  leveldb::DB* db = nullptr;
  const leveldb::FilterPolicy* filter = g_bloom_bits ? leveldb::NewBloomFilterPolicy(g_bloom_bits) : nullptr;
  leveldb::Cache* cache = leveldb::NewLRUCache(8 << 20);
  explicit LevelEngine(const std::string& dir) {
    leveldb::Options o;  // matched to TinyLSM's defaults
    o.create_if_missing = true;
    o.write_buffer_size = 4 << 20;
    o.max_file_size = 2 << 20;
    o.block_size = 4096;
    o.compression = leveldb::kNoCompression;
    o.filter_policy = filter;
    o.block_cache = cache;
    auto s = leveldb::DB::Open(o, dir, &db);
    if (!s.ok()) std::fprintf(stderr, "open: %s\n", s.ToString().c_str()), std::exit(1);
  }
  ~LevelEngine() override {
    delete db;
    delete filter;
    delete cache;
  }
  bool Put(const std::string& k, const std::string& v) override { return db->Put({}, k, v).ok(); }
  bool Get(const std::string& k, std::string* v) override { return db->Get({}, k, v).ok(); }
  int Scan(const std::string& start, int n) override {
    std::unique_ptr<leveldb::Iterator> it(db->NewIterator({}));
    int c = 0;
    for (it->Seek(start); it->Valid() && c < n; it->Next()) c++;
    return c;
  }
  void Settle() override {
    std::string v;  // wait for pending compactions to drain
    for (int i = 0; i < 600; i++) {
      db->GetProperty("leveldb.num-files-at-level0", &v);
      if (std::stoi(v) < 4) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
};
#endif

// ------------------------------------------------------------------- helpers
std::string Key(uint64_t i) {
  char b[24];
  std::snprintf(b, sizeof b, "user%016llu", static_cast<unsigned long long>(i));
  return b;
}

// YCSB's scrambled zipfian (theta = 0.99) over [0, n).
class Zipfian {
 public:
  Zipfian(uint64_t n, uint64_t seed) : n_(n), rng_(seed) {
    for (uint64_t i = 1; i <= n; i++) zetan_ += 1.0 / std::pow(double(i), kTheta);
    zeta2_ = 1.0 + 1.0 / std::pow(2.0, kTheta);
    alpha_ = 1.0 / (1.0 - kTheta);
    eta_ = (1 - std::pow(2.0 / n, 1 - kTheta)) / (1 - zeta2_ / zetan_);
  }
  uint64_t Next() {
    double u = std::uniform_real_distribution<double>(0, 1)(rng_);
    double uz = u * zetan_;
    uint64_t r = uz < 1.0 ? 0 : uz < zeta2_ ? 1 : uint64_t(n_ * std::pow(eta_ * u - eta_ + 1, alpha_));
    uint64_t h = r * 0x9E3779B97F4A7C15ull;  // scramble so hot keys are spread out
    h ^= h >> 31;
    return h % n_;
  }

 private:
  static constexpr double kTheta = 0.99;
  uint64_t n_;
  std::mt19937_64 rng_;
  double zetan_ = 0, zeta2_, alpha_, eta_;
};

struct Result {
  double secs;
  std::vector<double> lat_us;
};

Result Timed(uint64_t n, const std::function<void(uint64_t)>& op) {
  Result r;
  r.lat_us.reserve(n);
  auto t0 = std::chrono::steady_clock::now();
  for (uint64_t i = 0; i < n; i++) {
    auto a = std::chrono::steady_clock::now();
    op(i);
    r.lat_us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - a).count());
  }
  r.secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return r;
}

double Pct(std::vector<double> v, double p) {
  size_t i = std::min(v.size() - 1, size_t(p * v.size()));
  std::nth_element(v.begin(), v.begin() + i, v.end());
  return v[i];
}

int main(int argc, char** argv) {
  std::string engine = "tinylsm", dir = "bench_db";
  uint64_t num = 1000000;
  size_t value_size = 100;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto val = [&](const char* p) { return a.rfind(p, 0) == 0 ? a.substr(std::strlen(p)) : std::string(); };
    if (auto v = val("--engine="); !v.empty()) engine = v;
    if (auto v = val("--num="); !v.empty()) num = std::stoull(v);
    if (auto v = val("--value_size="); !v.empty()) value_size = std::stoul(v);
    if (auto v = val("--bloom_bits="); !v.empty()) g_bloom_bits = std::stoi(v);
    if (auto v = val("--dir="); !v.empty()) dir = v;
  }
  fs::remove_all(dir);
  std::unique_ptr<Engine> db;
  if (engine == "tinylsm") db = std::make_unique<TinyEngine>(dir);
#ifdef HAVE_LEVELDB
  else if (engine == "leveldb") db = std::make_unique<LevelEngine>(dir);
#endif
  else return std::fprintf(stderr, "unknown engine %s\n", engine.c_str()), 1;

  std::mt19937_64 rng(301);
  std::string value(value_size, 'x');
  for (auto& c : value) c = char('a' + rng() % 26);
  std::vector<uint64_t> perm(num);
  for (uint64_t i = 0; i < num; i++) perm[i] = i;
  std::shuffle(perm.begin(), perm.end(), rng);

  auto report = [&](const char* name, uint64_t n, const Result& r, uint64_t found = UINT64_MAX) {
    std::printf("{\"engine\": \"%s\", \"workload\": \"%s\", \"ops\": %llu, \"seconds\": %.2f, \"ops_per_sec\": %.0f, "
                "\"p50_us\": %.1f, \"p99_us\": %.1f",
                engine.c_str(), name, (unsigned long long)n, r.secs, n / r.secs, Pct(r.lat_us, 0.5),
                Pct(r.lat_us, 0.99));
    if (found != UINT64_MAX) std::printf(", \"found\": %llu", (unsigned long long)found);
    std::printf("%s}\n", db->Extra().c_str());
    std::fflush(stdout);
  };

  uint64_t found = 0;
  std::string out;
  Result r;
  r = Timed(num, [&](uint64_t i) { db->Put(Key(perm[i] * 2), value); });  // even keys only
  report("fillrandom", num, r);
  db->Settle();
  r = Timed(num, [&](uint64_t) { found += db->Get(Key((rng() % num) * 2), &out); });
  report("readrandom", num, r, found);
  found = 0;
  r = Timed(num, [&](uint64_t) { found += db->Get(Key((rng() % num) * 2 + 1), &out); });
  report("readmissing", num, r, found);

  Zipfian z(num, 7);
  r = Timed(num, [&](uint64_t) {
    uint64_t k = z.Next() * 2;
    if (rng() % 2) db->Put(Key(k), value);
    else db->Get(Key(k), &out);
  });
  report("ycsb_a", num, r);
  r = Timed(num, [&](uint64_t) {
    uint64_t k = z.Next() * 2;
    if (rng() % 20 == 0) db->Put(Key(k), value);
    else db->Get(Key(k), &out);
  });
  report("ycsb_b", num, r);
  found = 0;
  r = Timed(num, [&](uint64_t) { found += db->Get(Key(z.Next() * 2), &out); });
  report("ycsb_c", num, r, found);
  uint64_t scans = std::max<uint64_t>(1, num / 100);
  r = Timed(scans, [&](uint64_t) { db->Scan(Key((rng() % num) * 2), 100); });
  report("scan100", scans, r);
  return 0;
}
