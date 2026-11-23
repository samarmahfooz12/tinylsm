// Bloom filter with double hashing (Kirsch & Mitzenmacher). Last byte stores k.
#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tinylsm {

inline std::string BuildBloomFilter(const std::vector<uint64_t>& key_hashes, int bits_per_key) {
  int k = std::clamp(static_cast<int>(bits_per_key * 0.69), 1, 30);  // ~ln2 * bits/key
  size_t bits = std::max<size_t>(64, key_hashes.size() * bits_per_key);
  size_t bytes = (bits + 7) / 8;
  bits = bytes * 8;
  std::string f(bytes, '\0');
  for (uint64_t h64 : key_hashes) {
    uint32_t h = static_cast<uint32_t>(h64);
    uint32_t delta = static_cast<uint32_t>(h64 >> 32) | 1;
    for (int j = 0; j < k; j++) {
      size_t bit = h % bits;
      f[bit / 8] |= static_cast<char>(1 << (bit % 8));
      h += delta;
    }
  }
  f.push_back(static_cast<char>(k));
  return f;
}

inline bool BloomMayContain(std::string_view filter, uint64_t h64) {
  if (filter.size() < 2) return true;
  size_t bits = (filter.size() - 1) * 8;
  int k = static_cast<uint8_t>(filter.back());
  uint32_t h = static_cast<uint32_t>(h64);
  uint32_t delta = static_cast<uint32_t>(h64 >> 32) | 1;
  for (int j = 0; j < k; j++) {
    size_t bit = h % bits;
    if (!(filter[bit / 8] & (1 << (bit % 8)))) return false;
    h += delta;
  }
  return true;
}

}  // namespace tinylsm
