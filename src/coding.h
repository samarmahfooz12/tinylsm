// Little-endian fixed-width and varint encoding helpers + CRC32C.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace tinylsm {

inline void PutFixed32(std::string& dst, uint32_t v) {
  char b[4];
  std::memcpy(b, &v, 4);
  dst.append(b, 4);
}
inline void PutFixed64(std::string& dst, uint64_t v) {
  char b[8];
  std::memcpy(b, &v, 8);
  dst.append(b, 8);
}
inline uint32_t DecodeFixed32(const char* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return v;
}
inline uint64_t DecodeFixed64(const char* p) {
  uint64_t v;
  std::memcpy(&v, p, 8);
  return v;
}

inline void PutVarint32(std::string& dst, uint32_t v) {
  while (v >= 128) {
    dst.push_back(static_cast<char>(v | 128));
    v >>= 7;
  }
  dst.push_back(static_cast<char>(v));
}

inline bool GetVarint32(std::string_view& in, uint32_t* v) {
  uint32_t result = 0;
  for (int shift = 0; shift <= 28 && !in.empty(); shift += 7) {
    auto byte = static_cast<uint8_t>(in[0]);
    in.remove_prefix(1);
    result |= static_cast<uint32_t>(byte & 127) << shift;
    if (!(byte & 128)) {
      *v = result;
      return true;
    }
  }
  return false;
}

inline void PutLengthPrefixed(std::string& dst, std::string_view s) {
  PutVarint32(dst, static_cast<uint32_t>(s.size()));
  dst.append(s);
}

inline bool GetLengthPrefixed(std::string_view& in, std::string_view* out) {
  uint32_t n;
  if (!GetVarint32(in, &n) || in.size() < n) return false;
  *out = in.substr(0, n);
  in.remove_prefix(n);
  return true;
}

// CRC-32C (Castagnoli), table-driven software implementation.
inline uint32_t Crc32c(const char* data, size_t n, uint32_t crc = 0) {
  static const std::array<uint32_t, 256> kTable = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  crc = ~crc;
  for (size_t i = 0; i < n; i++) crc = kTable[(crc ^ static_cast<uint8_t>(data[i])) & 0xff] ^ (crc >> 8);
  return ~crc;
}
inline uint32_t Crc32c(std::string_view s) { return Crc32c(s.data(), s.size()); }

// 64-bit FNV-1a, used for bloom filters and the block cache.
inline uint64_t Hash64(std::string_view s) {
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  h ^= h >> 33;  // final avalanche (fmix64)
  h *= 0xff51afd7ed558ccdull;
  h ^= h >> 33;
  return h;
}

}  // namespace tinylsm
