// Write-ahead log. Record = crc32c(payload) [4] | length [4] | payload.
// Recovery reads records until the first truncated or corrupt one (a torn tail
// from a crash mid-append), which is treated as the end of the log.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "coding.h"
#include "env.h"

namespace tinylsm {

class LogWriter {
 public:
  static Status Open(const fs::path& p, std::unique_ptr<LogWriter>* out) {
    std::unique_ptr<WritableFile> f;
    Status s = WritableFile::Open(p, &f);
    if (s.ok()) out->reset(new LogWriter(std::move(f)));
    return s;
  }
  // Flushes to the OS on every record (survives a process crash); sync=true also
  // survives power loss.
  Status AddRecord(std::string_view payload, bool sync) {
    std::string header;
    PutFixed32(header, Crc32c(payload));
    PutFixed32(header, static_cast<uint32_t>(payload.size()));
    Status s = file_->Append(header);
    if (s.ok()) s = file_->Append(payload);
    if (s.ok()) s = sync ? file_->Sync() : file_->Flush();
    return s;
  }
  uint64_t Size() const { return file_->Size(); }

 private:
  explicit LogWriter(std::unique_ptr<WritableFile> f) : file_(std::move(f)) {}
  std::unique_ptr<WritableFile> file_;
};

// Calls fn for each intact record; returns the number of bytes ignored at the tail.
inline Status ReadLog(const fs::path& p, const std::function<Status(std::string_view)>& fn,
                      uint64_t* dropped_bytes = nullptr) {
  std::string data;
  Status s = ReadWholeFile(p, &data);
  if (!s.ok()) return s;
  size_t pos = 0;
  while (pos + 8 <= data.size()) {
    uint32_t crc = DecodeFixed32(data.data() + pos);
    uint32_t len = DecodeFixed32(data.data() + pos + 4);
    if (pos + 8 + len > data.size()) break;  // truncated record
    std::string_view payload(data.data() + pos + 8, len);
    if (Crc32c(payload) != crc) break;  // torn / corrupt record
    s = fn(payload);
    if (!s.ok()) return s;
    pos += 8 + len;
  }
  if (dropped_bytes) *dropped_bytes = data.size() - pos;
  return Status::OK();
}

}  // namespace tinylsm
