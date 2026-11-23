// Common iterator interface + a k-way merging iterator with source precedence.
#pragma once
#include <memory>
#include <string_view>
#include <vector>

namespace tinylsm {

enum class ValueType : uint8_t { kDelete = 0, kValue = 1 };

class Iterator {
 public:
  virtual ~Iterator() = default;
  virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  virtual void Seek(std::string_view target) = 0;  // first entry with key >= target
  virtual void Next() = 0;
  virtual std::string_view key() const = 0;
  virtual std::string_view value() const = 0;
  virtual ValueType type() const = 0;
};

// Merges sorted children. children[0] has the highest precedence (newest data):
// when several children hold the same key, only the newest one's entry is yielded.
class MergingIterator final : public Iterator {
 public:
  explicit MergingIterator(std::vector<std::unique_ptr<Iterator>> children)
      : children_(std::move(children)) {}

  bool Valid() const override { return current_ >= 0; }
  void SeekToFirst() override {
    for (auto& c : children_) c->SeekToFirst();
    FindSmallest();
  }
  void Seek(std::string_view target) override {
    for (auto& c : children_) c->Seek(target);
    FindSmallest();
  }
  void Next() override {
    // Skip every entry (in every child) that has the current key: older versions are shadowed.
    std::string k(key());
    for (auto& c : children_)
      while (c->Valid() && c->key() == k) c->Next();
    FindSmallest();
  }
  std::string_view key() const override { return children_[current_]->key(); }
  std::string_view value() const override { return children_[current_]->value(); }
  ValueType type() const override { return children_[current_]->type(); }

 private:
  void FindSmallest() {
    current_ = -1;
    for (int i = 0; i < static_cast<int>(children_.size()); i++) {
      if (!children_[i]->Valid()) continue;
      // strict '<' keeps the lowest index (newest) on ties
      if (current_ < 0 || children_[i]->key() < children_[current_]->key()) current_ = i;
    }
  }

  std::vector<std::unique_ptr<Iterator>> children_;
  int current_ = -1;
};

}  // namespace tinylsm
