// Crash-recovery harness.
//
//   crashtest <dir> <runs>            parent: repeatedly start a writer, kill it at a
//                                     random moment, reopen the DB and verify it.
//   crashtest --child <dir> <start>   child: apply ops start, start+1, ... forever,
//                                     appending each acknowledged op index to ACK.
//
// Ops are a deterministic function of their index, so the parent can rebuild the
// exact expected state. A write that returned before the kill MUST survive. The one
// op in flight at the kill may or may not be present; both outcomes are accepted.
// Buffers are tiny so kills regularly land inside flushes, compactions, manifest
// installs and even recovery itself.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "tinylsm/db.h"

using namespace tinylsm;
namespace fs = std::filesystem;

namespace {

constexpr uint64_t kKeySpace = 3000;

Options CrashOptions() {
  Options o;
  o.write_buffer_size = 16 << 10;
  o.target_file_size = 16 << 10;
  o.max_bytes_level1 = 64 << 10;
  o.block_size = 1024;
  return o;
}

uint64_t Mix(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

struct Op {
  std::string key;
  bool del;
  std::string value;
};

Op OpAt(uint64_t i) {
  uint64_t h = Mix(i);
  char k[16];
  std::snprintf(k, sizeof k, "key%06llu", static_cast<unsigned long long>(h % kKeySpace));
  Op op{k, (h >> 32) % 8 == 0, {}};
  if (!op.del) op.value = "op" + std::to_string(i) + std::string(20 + (h >> 40) % 80, 'x');
  return op;
}

void Apply(std::map<std::string, std::string>& m, const Op& op) {
  if (op.del) m.erase(op.key);
  else m[op.key] = op.value;
}

int Child(const fs::path& dir, uint64_t start) {
  std::unique_ptr<DB> db;
  Status s = DB::Open(CrashOptions(), dir.string(), &db);
  if (!s.ok()) {
    std::fprintf(stderr, "child open failed: %s\n", s.ToString().c_str());
    return 2;
  }
  std::FILE* ack = std::fopen((dir / "ACK").string().c_str(), "ab");
  for (uint64_t i = start;; i++) {
    Op op = OpAt(i);
    s = op.del ? db->Delete(op.key) : db->Put(op.key, op.value);
    if (!s.ok()) {
      std::fprintf(stderr, "child write failed: %s\n", s.ToString().c_str());
      return 3;
    }
    std::fprintf(ack, "%llu\n", static_cast<unsigned long long>(i));
    std::fflush(ack);  // reaches the OS: survives the process being killed
  }
}

// Last fully written line of the ACK file, if any.
std::optional<uint64_t> LastAck(const fs::path& dir) {
  std::FILE* f = std::fopen((dir / "ACK").string().c_str(), "rb");
  if (!f) return std::nullopt;
  std::optional<uint64_t> last;
  char line[64];
  while (std::fgets(line, sizeof line, f))
    if (std::strchr(line, '\n')) last = std::strtoull(line, nullptr, 10);
  std::fclose(f);
  return last;
}

// Starts the child, kills it after `ms` milliseconds. Returns false if it exited on its own.
bool RunAndKill(const std::string& self, const fs::path& dir, uint64_t start, int ms) {
#ifdef _WIN32
  std::string cmd = "\"" + self + "\" --child \"" + dir.string() + "\" " + std::to_string(start);
  STARTUPINFOA si{};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi{};
  if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
    std::fprintf(stderr, "CreateProcess failed\n");
    std::exit(1);
  }
  bool exited = WaitForSingleObject(pi.hProcess, ms) == WAIT_OBJECT_0;
  if (!exited) {
    TerminateProcess(pi.hProcess, 9);
    WaitForSingleObject(pi.hProcess, INFINITE);
  } else {
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    std::fprintf(stderr, "child exited by itself with code %lu (start=%llu)\n", code,
                 static_cast<unsigned long long>(start));
  }
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return !exited;
#else
  pid_t pid = fork();
  if (pid == 0) {
    std::string st = std::to_string(start);
    execl(self.c_str(), self.c_str(), "--child", dir.c_str(), st.c_str(), (char*)nullptr);
    _exit(127);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  bool alive = kill(pid, SIGKILL) == 0;
  int status;
  waitpid(pid, &status, 0);
  return alive;
#endif
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 4 && std::strcmp(argv[1], "--child") == 0) return Child(argv[2], std::strtoull(argv[3], nullptr, 10));
  if (argc < 3) {
    std::fprintf(stderr, "usage: crashtest <dir> <runs> [seed]\n");
    return 1;
  }
  fs::path dir = argv[1];
  int runs = std::atoi(argv[2]);
  std::mt19937 rng(argc > 3 ? std::atoi(argv[3]) : 1);
  fs::remove_all(dir);
  fs::create_directories(dir);

  std::map<std::string, std::string> model;  // state after ops [0, next)
  uint64_t next = 0, total_acked = 0, accepted_inflight = 0, failures = 0, kills = 0;
  auto t0 = std::chrono::steady_clock::now();
  for (int r = 1; r <= runs; r++) {
    // Mostly short runs (kill during recovery / early writes), some longer ones.
    int ms = (rng() % 4 == 0) ? 50 + rng() % 450 : 5 + rng() % 120;
    kills += RunAndKill(argv[0], dir, next, ms);

    std::optional<uint64_t> ack = LastAck(dir);
    uint64_t acked_end = (ack && *ack + 1 > next) ? *ack + 1 : next;  // ops [next, acked_end) acknowledged
    for (uint64_t i = next; i < acked_end; i++) Apply(model, OpAt(i));
    if (std::getenv("CRASHTEST_VERBOSE"))
      std::fprintf(stderr, "run %d: killed after %dms, ops [%llu, %llu) acked\n", r, ms, (unsigned long long)next,
                   (unsigned long long)acked_end);
    total_acked += acked_end - next;
    Op inflight = OpAt(acked_end);

    std::unique_ptr<DB> db;
    Status s = DB::Open(CrashOptions(), dir.string(), &db);
    bool ok = s.ok();
    if (!ok) std::fprintf(stderr, "run %d: reopen failed: %s\n", r, s.ToString().c_str());
    bool inflight_applied = false;
    for (uint64_t k = 0; ok && k < kKeySpace; k++) {
      char key[16];
      std::snprintf(key, sizeof key, "key%06llu", static_cast<unsigned long long>(k));
      std::string v;
      Status g = db->Get(key, &v);
      auto it = model.find(key);
      bool match = it == model.end() ? g.IsNotFound() : (g.ok() && v == it->second);
      if (!match && key == inflight.key) {
        bool alt = inflight.del ? g.IsNotFound() : (g.ok() && v == inflight.value);
        if (alt) {
          inflight_applied = true;
          continue;
        }
      }
      if (!match) {
        std::fprintf(stderr, "run %d: LOST/WRONG %s expected=%s got=%s\n", r, key,
                     it == model.end() ? "<absent>" : it->second.substr(0, 12).c_str(),
                     g.ok() ? v.substr(0, 12).c_str() : g.ToString().c_str());
        ok = false;
      }
    }
    db.reset();
    if (!ok) {
      failures++;
      break;
    }
    if (inflight_applied) {
      accepted_inflight++;
      Apply(model, inflight);
      acked_end++;
    }
    next = acked_end;
    if (r % 100 == 0 || r == runs) {
      double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      std::printf("runs=%d kills=%llu acked_ops=%llu inflight_persisted=%llu failures=%llu elapsed=%.0fs\n", r,
                  (unsigned long long)kills, (unsigned long long)total_acked, (unsigned long long)accepted_inflight,
                  (unsigned long long)failures, secs);
      std::fflush(stdout);
    }
  }
  std::printf("{\"runs\": %d, \"kills\": %llu, \"acked_ops\": %llu, \"failures\": %llu}\n", runs,
              (unsigned long long)kills, (unsigned long long)total_acked, (unsigned long long)failures);
  return failures ? 1 : 0;
}
