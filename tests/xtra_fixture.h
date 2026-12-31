#pragma once

#include <unistd.h>

#include <algorithm>
#include <thread>

#include "kv/xtra_kv_engine.h"

namespace star {
struct XtraTestPeer {
  template <class Engine>
  static auto &memory(Engine &e) { return e.memory_; }
  template <class Engine>
  static auto &dir(Engine &e) { return e.dir_; }
  template <class Engine>
  static auto &tree(Engine &e) { return e.tree_; }
  template <class Engine>
  static auto &ebr(Engine &e) { return e.ebr_; }
  template <class Engine>
  static auto *row(Engine &e, std::string_view key) {
    BTreeOLCValue value;
    CX_CHECK(e.tree_.lookup(key, value));
    return e.resolve(value);
  }
};

namespace test {
constexpr size_t MiB = 1 << 20;
constexpr auto fg = latency_sim::ExecutionClass::kForeground;
constexpr auto SW = MemoryPool::kSwcc;

struct PoolFile {
  MemoryConfig config;
  explicit PoolFile(size_t slots = 16, uint32_t nodes = 1, size_t slabs = 5, bool priv = true) {
    char path[] = "xtra-test-XXXXXX";
    int fd = mkstemp(path);
    CX_CHECK(fd >= 0);
    auto extra = priv ? (slots ? slots * sizeof(ShadowSlot) : 98 * MiB) * nodes : 0;
    config = {path, 16 * MiB, slabs * cxl_shm::kSwccSlabBytes, extra, 0, nodes, slots};
    CX_CHECK(!ftruncate(fd, config.hwcc_bytes + config.swcc_bytes + extra));
    CX_CHECK(!close(fd));
  }
  ~PoolFile() {
#ifdef CXL_SHM_SWCC_COHERENCE_CHECK
    cxl_shm::coherence::CleanupSidecarForPath(config.path.c_str());
#endif
    CX_CHECK(!unlink(config.path.c_str()));
  }
};

inline std::string Key(size_t i, size_t n = 8) {
  auto suffix = std::to_string(i);
  return std::string(n - suffix.size(), '0') + suffix;
}

template <class Engine>
auto Leaves(Engine &e) {
  using Leaf = typename Engine::Table::BTreeLeaf;
  using Inner = typename Engine::Table::BTreeInner;
  Scope scope(fg);
  auto &dir = XtraTestPeer::dir(e);
  auto &memory = XtraTestPeer::memory(e);
  auto *node = XtraTestPeer::tree(e).root();
  bool restart = false;
  std::vector<Leaf *> leaves;
  for (;;) {
    auto v = node->readLockOrRestart(dir, restart);
    CX_CHECK(!restart);
    if (node->getType() == btreeolc_nhcc::NodeType::BTreeLeaf) break;
    auto off = static_cast<Inner *>(node)->children_[0].LoadOffset();
    node->checkOrRestart(dir, v, restart);
    CX_CHECK(!restart);
    node = memory.template resolve<btreeolc_nhcc::NodeBase>(off, 4096);
  }
  auto *leaf = static_cast<Leaf *>(node);
  while (leaf) {
    auto v = leaf->readLockOrRestart(dir, restart);
    CX_CHECK(!restart);
    leaves.push_back(leaf);
    auto *next = leaf->next_.Load(memory.base());
    leaf->checkOrRestart(dir, v, restart);
    CX_CHECK(!restart && leaves.size() < 10000);
    leaf = next;
  }
  leaf = leaves.back();
  for (auto it = leaves.rbegin(); it != leaves.rend(); ++it) {
    CX_CHECK(leaf == *it);
    auto v = leaf->readLockOrRestart(dir, restart);
    CX_CHECK(!restart);
    auto *prev = leaf->pre_.Load(memory.base());
    leaf->checkOrRestart(dir, v, restart);
    CX_CHECK(!restart);
    leaf = prev;
  }
  CX_CHECK(!leaf);
  return leaves;
}

template <class Engine>
void CheckRange(Engine &e, size_t count, size_t width) {
  Rows rows;
  e.Scan("", "", count + 1, &rows);
  CX_CHECK(rows.size() == count);
  std::string out;
  for (size_t i = 0; i < count; ++i) {
    auto key = Key(i, width);
    CX_CHECK(rows[i].first == key && rows[i].second == key);
    CX_CHECK(e.Get(key, &out) && out == key);
  }
  e.Scan(rows[5].first, rows[73].second, 500, &rows);
  CX_CHECK(rows.size() == 68 && rows.front().first == Key(5, width) && rows.back().first == Key(72, width));
}
}
}
