// Minimal portable file layer (Windows/MinGW + POSIX).
#pragma once
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "tinylsm/status.h"

namespace tinylsm {

namespace fs = std::filesystem;

inline Status SyncFile(std::FILE* f) {
  if (std::fflush(f) != 0) return Status::IOError("fflush");
#ifdef _WIN32
  if (_commit(_fileno(f)) != 0) return Status::IOError("_commit");
#else
  if (::fsync(fileno(f)) != 0) return Status::IOError("fsync");
#endif
  return Status::OK();
}

// Sequential writer. Data reaches the OS on Flush(); Sync() also forces it to disk.
class WritableFile {
 public:
  static Status Open(const fs::path& p, std::unique_ptr<WritableFile>* out) {
    std::FILE* f = std::fopen(p.string().c_str(), "wb");
    if (!f) return Status::IOError("open for write: " + p.string());
    out->reset(new WritableFile(f));
    return Status::OK();
  }
  ~WritableFile() { Close(); }
  Status Append(std::string_view d) {
    if (std::fwrite(d.data(), 1, d.size(), f_) != d.size()) return Status::IOError("fwrite");
    size_ += d.size();
    return Status::OK();
  }
  Status Flush() { return std::fflush(f_) == 0 ? Status::OK() : Status::IOError("fflush"); }
  Status Sync() { return SyncFile(f_); }
  Status Close() {
    if (f_ && std::fclose(f_) != 0) {
      f_ = nullptr;
      return Status::IOError("fclose");
    }
    f_ = nullptr;
    return Status::OK();
  }
  uint64_t Size() const { return size_; }

 private:
  explicit WritableFile(std::FILE* f) : f_(f) {}
  std::FILE* f_;
  uint64_t size_ = 0;
};

// Positional reads, safe to call from multiple threads.
class RandomAccessFile {
 public:
  static Status Open(const fs::path& p, std::unique_ptr<RandomAccessFile>* out) {
    std::FILE* f = std::fopen(p.string().c_str(), "rb");
    if (!f) return Status::IOError("open for read: " + p.string());
    std::error_code ec;
    uint64_t size = fs::file_size(p, ec);
    if (ec) {
      std::fclose(f);
      return Status::IOError("stat: " + p.string());
    }
    out->reset(new RandomAccessFile(f, size));
    return Status::OK();
  }
  ~RandomAccessFile() { std::fclose(f_); }
  Status Read(uint64_t offset, size_t n, std::string* out) const {
    std::lock_guard<std::mutex> l(mu_);
    out->resize(n);
#ifdef _WIN32
    if (_fseeki64(f_, static_cast<long long>(offset), SEEK_SET) != 0) return Status::IOError("seek");
#else
    if (fseeko(f_, static_cast<off_t>(offset), SEEK_SET) != 0) return Status::IOError("seek");
#endif
    if (std::fread(out->data(), 1, n, f_) != n) return Status::IOError("short read");
    return Status::OK();
  }
  uint64_t Size() const { return size_; }

 private:
  RandomAccessFile(std::FILE* f, uint64_t size) : f_(f), size_(size) {}
  std::FILE* f_;
  uint64_t size_;
  mutable std::mutex mu_;
};

inline Status ReadWholeFile(const fs::path& p, std::string* out) {
  std::FILE* f = std::fopen(p.string().c_str(), "rb");
  if (!f) return Status::IOError("open: " + p.string());
  out->clear();
  char buf[1 << 16];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out->append(buf, n);
  std::fclose(f);
  return Status::OK();
}

}  // namespace tinylsm
