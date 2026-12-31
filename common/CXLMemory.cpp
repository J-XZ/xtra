#include "common/CXLMemory.h"

#include <stdexcept>

#include "common/CXL_EBR.h"

namespace star {
CXLMemory::CXLMemory(const MemoryConfig &c)
    : pool(c.path, c.hwcc_bytes, c.swcc_bytes, c.node_id, c.node_count, c.extra_swcc_bytes),
      bootstrap(static_cast<Bootstrap *>(pool.GetRootBlockAddr())) {
  Scope scope(latency_sim::ExecutionClass::kBackground);
  CX_CHECK(c.node_count <= 8);
  allocator.Initialize(pool);
  auto layout = allocator.ComputeLayout(c.hwcc_bytes, c.swcc_bytes);
  CX_CHECK(layout.hwcc_slabs >= 2);
  const auto bytes = (layout.hwcc_slabs - 1) * cxl_shm::kHwccSlabBytes;
  capacity = c.coord_dir_capacity_override ? c.coord_dir_capacity_override : bytes / 8;
  CX_CHECK(capacity >= 8 && capacity <= bytes / 8);
  static_assert(sizeof(CXL_EBR::Shared) + kCursorBytes <= cxl_shm::kHwccSlabBytes);
  static_assert(sizeof(Cursor) * 8 * 8 <= kCursorBytes);
  if (pool.is_initializer()) {
    uint64_t expected = 0;
    CX_CHECK(bootstrap->init_state.cas(expected, 1));
    slots = allocator.Allocate(MemoryPool::kHwcc, bytes);
    ebr_table = allocator.Allocate(MemoryPool::kHwcc, cxl_shm::kHwccSlabBytes);
    auto ebr_offset = pool.hwcc_get_offset_with_addr(ebr_table);
    bootstrap->coord_dir_offset.store(pool.hwcc_get_offset_with_addr(slots));
    bootstrap->coord_dir_capacity.store(capacity);
    bootstrap->ebr_offset.store(ebr_offset);
    bootstrap->cursor_region_offset.store(ebr_offset + sizeof(CXL_EBR::Shared));
    latency_sim::FixedLatencyMemsetShared(hw, pool.hwcc_get_addr_with_offset(
        ebr_offset + sizeof(CXL_EBR::Shared)), 0, kCursorBytes);
  } else {
    while (bootstrap->init_state.load() != 2) _mm_pause();
    CX_CHECK(capacity == bootstrap->coord_dir_capacity.load());
    slots = pool.hwcc_get_addr_with_offset(bootstrap->coord_dir_offset.load());
    ebr_table = pool.hwcc_get_addr_with_offset(bootstrap->ebr_offset.load());
  }
  cursors_ = static_cast<Cursor *>(pool.hwcc_get_addr_with_offset(
      bootstrap->cursor_region_offset.load())) + 8 * c.node_id;
}

void CXLMemory::Publish() {
  if (pool.is_initializer()) bootstrap->init_state.store(2);
}

void CXLMemory::Register(uint32_t worker) {
  CX_CHECK(worker < workers_.size());
  auto &arena = workers_[worker].arena;
  if (!arena) arena.emplace(allocator);
}

void *CXLMemory::AllocateRow(uint32_t worker, size_t bytes) {
  auto &local = workers_[worker];
  void *p = local.arena->Allocate(bytes);
  if (p) {
    uint64_t off = pointer_to_offset(p, bytes);
    if (!local.slab_offset || off < local.slab_offset ||
        off - local.slab_offset >= cxl_shm::kSwccSlabBytes) {
      local.slab_offset = off;
      cursors_[worker].slab_offset.store(off);
    }
  }
  return p;
}

bool CXLMemory::SlabExhausted() {
  if (allocator.GetMaxFreeBlock(MemoryPool::kSwcc) >= cxl_shm::kSwccSlabBytes) return false;
  allocator.FlushCurrentThreadSwccCache();
  return allocator.GetMaxFreeBlock(MemoryPool::kSwcc) < cxl_shm::kSwccSlabBytes;
}

bool CXLMemory::PageExhausted() {
  if (allocator.GetMaxFreeBlock(MemoryPool::kSwcc) >= 4096) return false;
  allocator.FlushCurrentThreadSwccCache();
  return allocator.GetMaxFreeBlock(MemoryPool::kSwcc) < 4096;
}

bool CXLMemory::RefillPageCache() {
  for (unsigned i = 0; i < (1U << 22); ++i) {
    if (void *p = allocator.TryAllocate(MemoryPool::kSwcc, 4096)) {
      allocator.Free(MemoryPool::kSwcc, p, 4096);
      return true;
    }
    if (i >= 15 && (i & 15) == 15 && PageExhausted()) return false;
    _mm_pause();
  }
  throw std::runtime_error("XTRA page allocation contention");
}
}
