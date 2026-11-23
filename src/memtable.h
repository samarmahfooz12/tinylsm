// In-memory write buffer: a lock-free-read skiplist (single writer, many readers),
// in the style of LevelDB. Entries are ordered by (user key ASC, sequence DESC),
// so the newest version of a key is the first node at or after (key, +inf).
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "iterator.h"

namespace tinylsm {

class Arena {
 public:
  char* Allocate(size_t bytes) {
    bytes = (bytes + 7) & ~size_t{7};
    if (bytes > remaining_) {
      size_t block = bytes > kBlockSize / 4 ? bytes : kBlockSize;
      blocks_.emplace_back(new char[block]);
      ptr_ = blocks_.back().get();
      remaining_ = block;
      usage_.fetch_add(block, std::memory_order_relaxed);
      if (block != kBlockSize) {  // dedicated block for a large entry
        char* r = ptr_;
        remaining_ = 0;
        return r;
      }
    }
    char* r = ptr_;
    ptr_ += bytes;
    remaining_ -= bytes;
    return r;
  }
  size_t Usage() const { return usage_.load(std::memory_order_relaxed); }

 private:
  static constexpr size_t kBlockSize = 4096;  // small, so usage tracks real size closely
  std::vector<std::unique_ptr<char[]>> blocks_;
  char* ptr_ = nullptr;
  size_t remaining_ = 0;
  std::atomic<size_t> usage_{0};
};

class MemTable {
  struct Node;

 public:
  MemTable() : rng_(0xdecafbad) {
    head_ = NewNode({}, 0, ValueType::kValue, {}, kMaxHeight);
    for (int i = 0; i < kMaxHeight; i++) head_->SetNext(i, nullptr);
  }
  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  // REQUIRES: external synchronization between writers.
  void Add(uint64_t seq, ValueType type, std::string_view key, std::string_view value) {
    Node* prev[kMaxHeight];
    FindGreaterOrEqual(key, seq, prev);
    int h = RandomHeight();
    int cur = height_.load(std::memory_order_relaxed);
    if (h > cur) {
      for (int i = cur; i < h; i++) prev[i] = head_;
      height_.store(h, std::memory_order_relaxed);
    }
    Node* x = NewNode(key, seq, type, value, h);
    for (int i = 0; i < h; i++) {
      x->NoBarrierSetNext(i, prev[i]->NoBarrierNext(i));
      prev[i]->SetNext(i, x);  // release: publishes x to concurrent readers
    }
    entries_.fetch_add(1, std::memory_order_relaxed);
  }

  // true if the key has an entry here (value or tombstone).
  bool Get(std::string_view key, std::string* value, bool* deleted) const {
    Node* x = FindGreaterOrEqual(key, UINT64_MAX, nullptr);
    if (x == nullptr || x->Key() != key) return false;
    *deleted = x->type == ValueType::kDelete;
    if (!*deleted) value->assign(x->Value());
    return true;
  }

  size_t ApproximateMemoryUsage() const { return arena_.Usage(); }
  size_t NumEntries() const { return entries_.load(std::memory_order_relaxed); }
  bool Empty() const { return NumEntries() == 0; }

  // Yields every version (newest first within a key); MergingIterator dedupes.
  class Iter final : public Iterator {
   public:
    explicit Iter(std::shared_ptr<const MemTable> m) : mem_(std::move(m)) {}
    bool Valid() const override { return node_ != nullptr; }
    void SeekToFirst() override { node_ = mem_->head_->Next(0); }
    void Seek(std::string_view target) override { node_ = mem_->FindGreaterOrEqual(target, UINT64_MAX, nullptr); }
    void Next() override { node_ = node_->Next(0); }
    std::string_view key() const override { return node_->Key(); }
    std::string_view value() const override { return node_->Value(); }
    ValueType type() const override { return node_->type; }

   private:
    std::shared_ptr<const MemTable> mem_;
    const Node* node_ = nullptr;
  };

 private:
  static constexpr int kMaxHeight = 12;

  struct Node {
    const char* key_data;
    uint32_t key_size;
    uint32_t value_size;
    uint64_t seq;
    ValueType type;
    std::atomic<Node*> next_[1];

    std::string_view Key() const { return {key_data, key_size}; }
    std::string_view Value() const { return {key_data + key_size, value_size}; }
    Node* Next(int n) const { return next_[n].load(std::memory_order_acquire); }
    void SetNext(int n, Node* x) { next_[n].store(x, std::memory_order_release); }
    Node* NoBarrierNext(int n) const { return next_[n].load(std::memory_order_relaxed); }
    void NoBarrierSetNext(int n, Node* x) { next_[n].store(x, std::memory_order_relaxed); }
  };

  Node* NewNode(std::string_view key, uint64_t seq, ValueType type, std::string_view value, int height) {
    char* mem = arena_.Allocate(sizeof(Node) + sizeof(std::atomic<Node*>) * (height - 1));
    char* data = arena_.Allocate(key.size() + value.size() + 1);
    if (!key.empty()) std::memcpy(data, key.data(), key.size());
    if (!value.empty()) std::memcpy(data + key.size(), value.data(), value.size());
    Node* n = reinterpret_cast<Node*>(mem);
    n->key_data = data;
    n->key_size = static_cast<uint32_t>(key.size());
    n->value_size = static_cast<uint32_t>(value.size());
    n->seq = seq;
    n->type = type;
    for (int i = 0; i < height; i++) new (&n->next_[i]) std::atomic<Node*>(nullptr);
    return n;
  }

  int RandomHeight() {
    int h = 1;
    while (h < kMaxHeight && (rng_() & 3) == 0) h++;  // branching factor 4
    return h;
  }

  // a < b in (key ASC, seq DESC) order
  static bool Before(const Node* n, std::string_view key, uint64_t seq) {
    int c = n->Key().compare(key);
    return c < 0 || (c == 0 && n->seq > seq);
  }

  Node* FindGreaterOrEqual(std::string_view key, uint64_t seq, Node** prev) const {
    Node* x = head_;
    int level = height_.load(std::memory_order_relaxed) - 1;
    while (true) {
      Node* next = x->Next(level);
      if (next != nullptr && Before(next, key, seq)) {
        x = next;
      } else {
        if (prev) prev[level] = x;
        if (level == 0) return next;
        level--;
      }
    }
  }

  Arena arena_;
  Node* head_;
  std::atomic<int> height_{1};
  std::atomic<size_t> entries_{0};
  std::mt19937 rng_;
};

}  // namespace tinylsm
