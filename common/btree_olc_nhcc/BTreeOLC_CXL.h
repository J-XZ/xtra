#pragma once
// Adapted from https://github.com/zxjcarrot/spitfire/blob/main/include/engine/btreeolc.h
// Contributors: Jie Hou, Yilin Chen, Xinjing ZHou

#include <array>
#include <cstring>
#include <string_view>
#include <utility>

#include "common/CoordDir.h"

namespace btreeolc_nhcc {
using star::sw;
using star::CXLMemory;
constexpr size_t kPageSize = 4096;
enum class InsertResult { kInserted, kExists, kAllocRetry, kPageAllocRetry, kOutOfMemory };

static inline void prefetch(char *, size_t) {}
enum class NodeType : uint8_t { BTreeInner = 1, BTreeLeaf = 2 };

struct NodeMetaData {
  NodeType type_;
  uint8_t reserved;
  uint16_t count_;
  uint32_t size_;
};

class alignas(8) NodeBase {
  NodeMetaData meta_;

 public:
  LATENCY_SIM_FORCE_INLINE void init(NodeType type, uint16_t count = 0) {
    latency_sim::FixedLatencyMemoryStore(sw, &meta_, NodeMetaData{type, 0, count, kPageSize});
  }
  LATENCY_SIM_FORCE_INLINE NodeType getType() const {
    return latency_sim::FixedLatencyMemoryLoad(sw, &meta_.type_);
  }
  LATENCY_SIM_FORCE_INLINE uint16_t getCount() const {
    return latency_sim::FixedLatencyMemoryLoad(sw, &meta_.count_);
  }
  LATENCY_SIM_FORCE_INLINE void setCount(uint16_t n) {
    latency_sim::FixedLatencyMemoryStore(sw, &meta_.count_, n);
  }
  template <class Dir>
  uint64_t readLockOrRestart(Dir &dir, bool &needRestart) {
    return dir.readVersionOrRestart(this, needRestart, kPageSize, Dir::Domain::Index);
  }
  template <class Dir>
  void writeLockOrRestart(Dir &dir, bool &needRestart) {
    uint64_t version;
    dir.writeLockOrRestart(this, version, needRestart, kPageSize, Dir::Domain::Index);
  }
  template <class Dir>
  void upgradeToWriteLockOrRestart(Dir &dir, uint64_t &version, bool &needRestart) {
    dir.upgradeToWriteLockOrRestart(this, version, needRestart, kPageSize, Dir::Domain::Index);
  }
  template <class Dir>
  void writeUnlock(Dir &dir) {
    uint64_t version;
    dir.writeUnlockAndGetVersion(this, version, kPageSize, Dir::Domain::Index);
  }
  template <class Dir>
  void writeUnlockAbort(Dir &dir) {
    dir.writeUnlockAbort(this, Dir::Domain::Index);
  }
  template <class Dir>
  void checkOrRestart(Dir &dir, uint64_t startRead, bool &needRestart) {
    dir.validateVersionOrRestart(this, startRead, needRestart, Dir::Domain::Index);
  }
};

template <class KeyType, class ValueType, class Directory>
class BPlusTree {
  template <class T>
  using Ptr = cxl_shm::CxlOffsetPtr<T, sw>;

  template <class T>
  static LATENCY_SIM_FORCE_INLINE void move(T *dst, const T *src, size_t n) {
    if (n) latency_sim::FixedLatencyMemmoveSharedToShared(sw, dst, sw, src, n * sizeof(T));
  }
  template <class T>
  static LATENCY_SIM_FORCE_INLINE void copy(T *dst, const T *src, size_t n) {
    latency_sim::FixedLatencyMemcpySharedToShared(sw, dst, sw, src, n * sizeof(T));
  }
  static LATENCY_SIM_FORCE_INLINE size_t search(const KeyType *keys, size_t count,
                                                std::string_view key, bool &restart) {
    size_t left = 0, right = count;
    while (left < right) {
      size_t mid = left + (right - left) / 2;
      int comp = keys[mid].compare(key, restart);
      if (restart || !comp) return mid;
      if (comp < 0) left = mid + 1;
      else right = mid;
    }
    return left;
  }

 public:
  class BTreeLeaf : public NodeBase {
   public:
    static constexpr size_t maxEntries =
        (kPageSize - sizeof(NodeBase) - sizeof(Ptr<BTreeLeaf>) * 2) /
        sizeof(std::pair<KeyType, ValueType>);
    Ptr<BTreeLeaf> pre_, next_;
    KeyType keys_[maxEntries];
    ValueType values_[maxEntries];

    void initialize(void *base, BTreeLeaf *prev, BTreeLeaf *next, size_t n) {
      init(NodeType::BTreeLeaf, n);
      pre_.Store(base, prev);
      next_.Store(base, next);
    }

    size_t lowerBound(std::string_view k, size_t n, bool &restart) const {
      if (n > maxEntries) {
        restart = true;
        return 0;
      }
      return search(keys_, n, k, restart);
    }

    ValueType valueAt(size_t pos) const {
      return ValueType::stage(values_[pos].row.LoadOffset());
    }

    void insert(size_t pos, const KeyType &k, const ValueType &v, size_t n) {
      CX_CHECK(n < maxEntries && pos <= n);
      move(keys_ + pos + 1, keys_ + pos, n - pos);
      move(values_ + pos + 1, values_ + pos, n - pos);
      latency_sim::FixedLatencyCopyLocalToShared(sw, keys_ + pos, &k, sizeof(k));
      values_[pos].row.StoreOffset(v.row.RawOffsetForLocalStaging());
      setCount(n + 1);
    }

    const KeyType *split(void *base, BTreeLeaf *newLeaf, BTreeLeaf *old_next) {
      const auto n = getCount();
      const auto left = n / 2;
      newLeaf->initialize(base, this, old_next, n - left);
      copy(newLeaf->keys_, keys_ + left, n - left);
      copy(newLeaf->values_, values_ + left, n - left);
      setCount(left);
      next_.Store(base, newLeaf);
      if (old_next) old_next->pre_.Store(base, newLeaf);
      return &keys_[left - 1];
    }
  };
  static_assert(sizeof(BTreeLeaf) <= kPageSize);

  class BTreeInner : public NodeBase {
   public:
    static constexpr size_t maxEntries =
        (kPageSize - sizeof(NodeBase) - 7) / (sizeof(KeyType) + sizeof(Ptr<NodeBase>));
    static constexpr size_t childOffset = (maxEntries * sizeof(KeyType) + 7) & ~size_t(7);
    KeyType keys_[maxEntries];
    alignas(8) Ptr<NodeBase> children_[maxEntries];

    size_t lowerBound(std::string_view k, size_t n, bool &restart) const {
      if (n >= maxEntries) {
        restart = true;
        return 0;
      }
      return search(keys_, n, k, restart);
    }

    const KeyType *split(BTreeInner *newInner) {
      auto n = getCount();
      auto left = n / 2 - 1;
      auto right = n - left - 1;
      newInner->init(NodeType::BTreeInner, right);
      copy(newInner->keys_, keys_ + left + 1, right);
      copy(newInner->children_, children_ + left + 1, right + 1);
      setCount(left);
      return &keys_[left];
    }

    void insert(size_t pos, const KeyType *sep, NodeBase *child, void *base) {
      size_t n = getCount();
      CX_CHECK(n < maxEntries - 1 && pos <= n);
      move(keys_ + pos + 1, keys_ + pos, n - pos);
      move(children_ + pos + 2, children_ + pos + 1, n - pos);
      copy(keys_ + pos, sep, 1);
      children_[pos + 1].Store(base, child);
      setCount(n + 1);
    }
  };
  static_assert(sizeof(BTreeInner) <= kPageSize && BTreeInner::childOffset % 8 == 0);
  static_assert(std::is_trivial_v<BTreeLeaf> && std::is_trivial_v<BTreeInner>);

  BPlusTree(CXLMemory &memory, Directory &dir)
      : memory_(memory), dir_(dir), root_(memory.bootstrap->root_swcc_offset) {
    star::Scope scope(latency_sim::ExecutionClass::kBackground);
    if (memory.pool.is_initializer()) {
      auto *raw = memory.allocator.Allocate(star::MemoryPool::kSwcc, kPageSize);
      memory.pointer_to_offset(raw, kPageSize);
      auto *leaf = new (raw) BTreeLeaf;
      leaf->initialize(memory.base(), nullptr, nullptr, 0);
      star::cxl_writeback_range(leaf, kPageSize);
      root_.AtomicStore(memory.base(), leaf);
    }
  }

  NodeBase *root() const {
    return memory_.resolve<NodeBase>(root_.AtomicLoadOffset(), kPageSize);
  }

 private:
  static void yield() { _mm_pause(); }

  template <class Page>
  Page *allocate() {
    for (unsigned i = 0; i < 64; ++i) {
      if (auto *page = memory_.allocator.TryAllocate(star::MemoryPool::kSwcc, kPageSize)) {
        memory_.pointer_to_offset(page, kPageSize);
        return new (page) Page;
      }
      yield();
    }
    return nullptr;
  }

  void makeRoot(const KeyType *sep, NodeBase *left, NodeBase *right, BTreeInner *newRoot) {
    newRoot->init(NodeType::BTreeInner, 1);
    copy(newRoot->keys_, sep, 1);
    newRoot->children_[0].Store(memory_.base(), left);
    newRoot->children_[1].Store(memory_.base(), right);
    star::cxl_writeback_range_no_fence(left, kPageSize);
    star::cxl_writeback_range_no_fence(right, kPageSize);
    star::cxl_writeback_range(newRoot, kPageSize);
    root_.AtomicStore(memory_.base(), newRoot);
  }

  struct Path {
    BTreeInner *parent = nullptr;
    uint64_t versionParent = 0;
    size_t pos = 0;
    NodeBase *node = nullptr;
    uint64_t versionNode = 0;
  };

  template <bool inserting>
  bool descend(std::string_view key, Path &path) {
    auto &[parent, versionParent, pos, node, versionNode] = path;
    bool restart = false;
    node = root();
    versionNode = node->readLockOrRestart(dir_, restart);
    if (restart || node != root()) return false;
    while (node->getType() == NodeType::BTreeInner) {
      auto *inner = static_cast<BTreeInner *>(node);
      size_t n = inner->getCount();
      if (inserting && n == BTreeInner::maxEntries - 1) return true;
      if (parent) parent->checkOrRestart(dir_, versionParent, restart);
      if (restart) return false;
      parent = inner;
      versionParent = versionNode;
      pos = inner->lowerBound(key, n, restart);
      if (restart) return false;
      auto off = inner->children_[pos].LoadOffset();
      inner->checkOrRestart(dir_, versionNode, restart);
      if (restart) return false;
      node = memory_.resolve<NodeBase>(off, kPageSize);
      versionNode = node->readLockOrRestart(dir_, restart);
      if (restart) return false;
    }
    if (parent) parent->checkOrRestart(dir_, versionParent, restart);
    return !restart;
  }

  enum class SplitResult { kRestart, kAllocRetry };

  template <class Page>
  SplitResult split(Path &path) {
    auto &[parent, versionParent, pos, node, versionNode] = path;
    bool restart = false;
    if (parent) parent->upgradeToWriteLockOrRestart(dir_, versionParent, restart);
    if (restart) return SplitResult::kRestart;
    node->upgradeToWriteLockOrRestart(dir_, versionNode, restart);
    if (restart) {
      if (parent) parent->writeUnlockAbort(dir_);
      return SplitResult::kRestart;
    }
    auto abortSplit = [&] {
      path.node->writeUnlockAbort(dir_);
      if (path.parent) path.parent->writeUnlockAbort(dir_);
    };
    if (!parent && node != root()) {
      abortSplit();
      return SplitResult::kRestart;
    }
    auto *page = static_cast<Page *>(node);
    BTreeLeaf *old_next = nullptr;
    if constexpr (std::is_same_v<Page, BTreeLeaf>) {
      old_next = page->next_.Load(memory_.base());
      if (old_next) {
        old_next->writeLockOrRestart(dir_, restart);
        if (restart) {
          abortSplit();
          return SplitResult::kRestart;
        }
      }
    }

    auto *right = allocate<Page>();
    auto *newRoot = !parent && right ? allocate<BTreeInner>() : nullptr;
    if (!right || (!parent && !newRoot)) {
      if (right) memory_.allocator.Free(star::MemoryPool::kSwcc, right, kPageSize);
      if (old_next) old_next->writeUnlockAbort(dir_);
      abortSplit();
      return SplitResult::kAllocRetry;
    }
    const KeyType *sep;
    if constexpr (std::is_same_v<Page, BTreeLeaf>) {
      sep = page->split(memory_.base(), right, old_next);
    } else {
      sep = page->split(right);
    }
    star::cxl_writeback_range_no_fence(right, kPageSize);
    if (old_next) old_next->writeUnlock(dir_);
    if (parent) parent->insert(pos, sep, right, memory_.base());
    else makeRoot(sep, page, right, newRoot);
    page->writeUnlock(dir_);
    if (parent) parent->writeUnlock(dir_);
    return SplitResult::kRestart;
  }

 public:
  template <class Allocator>
  InsertResult insert_lazy(const KeyType &k, Allocator &&value_allocator, ValueType *existing_out = nullptr) {
    unsigned restartCount = 0;
  restart:
    if (restartCount++) yield();
    Path path;
    if (!descend<true>(k.view(), path)) goto restart;
    auto *node = path.node;
    if (node->getType() == NodeType::BTreeInner) {
      if (split<BTreeInner>(path) == SplitResult::kAllocRetry) return InsertResult::kPageAllocRetry;
      goto restart;
    }
    auto *leaf = static_cast<BTreeLeaf *>(node);
    if (leaf->getCount() == BTreeLeaf::maxEntries) {
      if (split<BTreeLeaf>(path) == SplitResult::kAllocRetry) return InsertResult::kPageAllocRetry;
      goto restart;
    }
    bool needRestart = false;
    leaf->upgradeToWriteLockOrRestart(dir_, path.versionNode, needRestart);
    if (needRestart) goto restart;
    if (path.parent) path.parent->checkOrRestart(dir_, path.versionParent, needRestart);
    if (needRestart || (!path.parent && leaf != root())) {
      leaf->writeUnlockAbort(dir_);
      goto restart;
    }
    auto n = leaf->getCount();
    auto pos = leaf->lowerBound(k.view(), n, needRestart);
    CX_CHECK(!needRestart && n < BTreeLeaf::maxEntries);
    if (pos < n && leaf->keys_[pos].compare(k.view(), needRestart) == 0) {
      CX_CHECK(!needRestart);
      if (existing_out) *existing_out = leaf->valueAt(pos);
      leaf->writeUnlockAbort(dir_);
      return InsertResult::kExists;
    }
    ValueType value;
    try {
      if (!std::forward<Allocator>(value_allocator)(value)) {
        leaf->writeUnlockAbort(dir_);
        return InsertResult::kAllocRetry;
      }
    } catch (...) {
      leaf->writeUnlockAbort(dir_);
      throw;
    }
    leaf->insert(pos, k, value, n);
    leaf->writeUnlock(dir_);
    return InsertResult::kInserted;
  }

  bool lookup(std::string_view key, ValueType &result) {
    for (;;) {
      Path path;
      if (descend<false>(key, path)) {
        bool restart = false;
        auto *leaf = static_cast<BTreeLeaf *>(path.node);
        auto n = leaf->getCount();
        auto pos = leaf->lowerBound(key, n, restart);
        bool found = !restart && pos < n && leaf->keys_[pos].compare(key, restart) == 0;
        if (found && !restart) result = leaf->valueAt(pos);
        leaf->checkOrRestart(dir_, path.versionNode, restart);
        if (!restart) return found;
      }
      yield();
    }
  }

  struct ScanEntry {
    KeyType key;
    ValueType value;
  };
  using ScanBuffer = std::array<ScanEntry, BTreeLeaf::maxEntries>;

  template <class Processor>
  void scanOCC(std::string_view lowKey, std::string_view end, uint64_t limit,
               ScanBuffer &buffer, Processor &&process) {
    KeyType last;
    bool exclusive = false;
    BTreeLeaf *leaf = nullptr;
    uint64_t versionNode = 0;
    while (limit) {
      bool restart = false;
      if (!leaf) {
        Path path;
        if (!descend<false>(lowKey, path)) {
          yield();
          continue;
        }
        leaf = static_cast<BTreeLeaf *>(path.node);
        versionNode = path.versionNode;
      }
      const size_t n = leaf->getCount();
      size_t pos = leaf->lowerBound(lowKey, n, restart);
      size_t count = 0;
      bool done = false;
      for (; !restart && pos < n && count < limit; ++pos) {
        auto &entry = buffer[count];
        if (!leaf->keys_[pos].stage(entry.key)) {
          restart = true;
          break;
        }
        if (exclusive && entry.key.view() == lowKey) continue;
        if (!end.empty() && entry.key.view() >= end) {
          done = true;
          break;
        }
        entry.value = leaf->valueAt(pos);
        ++count;
      }
      auto next = done || count == limit || restart ? 0 : leaf->next_.LoadOffset();
      leaf->checkOrRestart(dir_, versionNode, restart);
      if (restart) {
        leaf = nullptr;
        yield();
        continue;
      }
      for (size_t i = 0; i < count; ++i) {
        process(buffer[i].key.view(), buffer[i].value);
        --limit;
      }
      if (!next) return;
      if (count) {
        last = buffer[count - 1].key;
        lowKey = last.view();
        exclusive = true;
      }
      leaf = memory_.resolve<BTreeLeaf>(next, kPageSize);
      do {
        restart = false;
        versionNode = leaf->readLockOrRestart(dir_, restart);
        if (!restart) {
          auto entries = leaf->getCount();
          if (!entries || entries > BTreeLeaf::maxEntries) restart = true;
          auto first = restart ? 0 : leaf->keys_[0].compare(end.empty() ? lowKey : end, restart);
          bool past = !end.empty() && first >= 0;
          leaf->checkOrRestart(dir_, versionNode, restart);
          if (!restart && past) return;
        }
        if (restart) yield();
      } while (restart);
    }
  }

 private:
  CXLMemory &memory_;
  Directory &dir_;
  cxl_shm::CxlOffsetPtr<NodeBase, star::hw> &root_;
};
}
