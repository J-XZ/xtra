#pragma once

#include <latency_sim/bulk_access.h>
#include <latency_sim/scope.h>

#include <array>
#include <atomic>
#include <optional>

#include "cxl_shm/allocator.h"
#include "cxl_shm/pool.h"

namespace btreeolc_nhcc {
class NodeBase;
}

namespace star {
using latency_sim::MemoryDomain;
using cxl_shm::MemoryPool;
using Scope = latency_sim::ScopeGuard;
inline constexpr auto hw = MemoryDomain::kHwcc;
inline constexpr auto sw = MemoryDomain::kSwcc;

struct HwWord {
  uint64_t value;
  LATENCY_SIM_FORCE_INLINE uint64_t load(std::memory_order order = std::memory_order_acquire) const {
    return latency_sim::FixedLatencyAtomicLoadRaw(&value, order, hw);
  }
  LATENCY_SIM_FORCE_INLINE void store(uint64_t v, std::memory_order order = std::memory_order_release) {
    latency_sim::FixedLatencyAtomicStoreRaw(&value, v, order, hw);
  }
  LATENCY_SIM_FORCE_INLINE bool cas(uint64_t &expected, uint64_t desired) {
    return latency_sim::FixedLatencyAtomicCompareExchangeRaw(
        &value, expected, desired, std::memory_order_seq_cst, std::memory_order_acquire, hw);
  }
};

struct Bootstrap {
  alignas(64) HwWord init_state;
  alignas(64) HwWord coord_dir_offset;
  HwWord coord_dir_capacity;
  HwWord layout_version;
  HwWord key_bytes;
  HwWord fixed_value_size;
  alignas(64) HwWord ebr_offset;
  alignas(64) HwWord cursor_region_offset;
  alignas(64) cxl_shm::CxlOffsetPtr<btreeolc_nhcc::NodeBase, hw> root_swcc_offset;
};
static_assert(sizeof(Bootstrap) == 320);

struct MemoryConfig {
  std::string path;
  uint64_t hwcc_bytes, swcc_bytes, extra_swcc_bytes;
  uint32_t node_id = 0, node_count = 1;
  size_t coord_dir_capacity_override = 0;
  size_t key_bytes = 0, fixed_value_size = 0;
};

class CXLMemory {
 public:
  static constexpr uint64_t kMaxOffset = (1ULL << 48) - 1;
  static constexpr size_t kCursorBytes = 32 << 10;
  explicit CXLMemory(const MemoryConfig &config);
  ~CXLMemory();
  void Publish();
  void Register(uint32_t worker);
  void Unregister(uint32_t worker);
  void *AllocateRow(uint32_t worker, size_t bytes);
  bool SlabExhausted();
  bool PageExhausted();
  bool RefillPageCache();
  void *base() const { return pool.bar2_base(); }

  static LATENCY_SIM_FORCE_INLINE bool valid_range(uintptr_t base, uintptr_t addr,
                                                  size_t size, uint64_t h, uint64_t s) {
    if (!addr || addr <= base || !size || size > UINTPTR_MAX - addr) return false;
    const uint64_t off = addr - base;
    return off >= h && off <= kMaxOffset && size - 1 <= kMaxOffset - off &&
           size <= s && off - h <= s - size;
  }

  LATENCY_SIM_FORCE_INLINE uint64_t pointer_to_offset(const void *addr, size_t size) const {
    auto p = reinterpret_cast<uintptr_t>(addr);
    auto b = reinterpret_cast<uintptr_t>(base());
    CX_CHECK(valid_range(b, p, size, pool.get_hwcc_pool_size(), pool.get_swcc_pool_size()));
    return p - b;
  }

  template <class T = void>
  LATENCY_SIM_FORCE_INLINE T *resolve(uint64_t off, size_t size) const {
    auto b = reinterpret_cast<uintptr_t>(base());
    CX_CHECK(off <= UINTPTR_MAX - b);
    auto *p = reinterpret_cast<T *>(b + off);
    pointer_to_offset(p, size);
    return p;
  }

  cxl_shm::CxlMemoryPool pool;
  cxl_shm::SharedAllocator allocator;
  Bootstrap *bootstrap;
  bool fresh_init = false;
  size_t capacity;
  void *slots;
  void *ebr_table;

 private:
  struct alignas(64) Cursor {
    HwWord slab_offset;
    HwWord used;
  };
  static_assert(sizeof(Cursor) == 64);
  struct alignas(64) Worker {
    std::optional<cxl_shm::SwccBumpArena> arena;
    uint64_t slab_offset = 0;
    std::atomic<bool> active{false};
  };
  Cursor *cursors_;
  std::array<Worker, 8> workers_;
};
}
