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
    if (bootstrap->init_state.cas(expected, 1)) fresh_init = true;
    else CX_CHECK(expected == 2);
  }
  if (fresh_init) {
    slots = allocator.Allocate(MemoryPool::kHwcc, bytes);
    ebr_table = allocator.Allocate(MemoryPool::kHwcc, cxl_shm::kHwccSlabBytes);
    latency_sim::FixedLatencyMemsetShared(hw, slots, 0, bytes);
    latency_sim::FixedLatencyMemsetShared(hw, ebr_table, 0, sizeof(CXL_EBR::Shared) + kCursorBytes);
    auto ebr_offset = pool.hwcc_get_offset_with_addr(ebr_table);
    bootstrap->coord_dir_offset.store(pool.hwcc_get_offset_with_addr(slots));
    bootstrap->coord_dir_capacity.store(capacity);
    bootstrap->layout_version.store(1);
    bootstrap->key_bytes.store(c.key_bytes);
    bootstrap->fixed_value_size.store(c.fixed_value_size);
    bootstrap->ebr_offset.store(ebr_offset);
    bootstrap->cursor_region_offset.store(ebr_offset + sizeof(CXL_EBR::Shared));
  } else {
    if (!pool.is_initializer())
      while (bootstrap->init_state.load() != 2) _mm_pause();
    if (bootstrap->coord_dir_capacity.load() != capacity || bootstrap->layout_version.load() != 1 ||
        bootstrap->key_bytes.load() != c.key_bytes ||
        bootstrap->fixed_value_size.load() != c.fixed_value_size)
      throw std::invalid_argument("incompatible XTRA pool layout");
    slots = pool.hwcc_get_addr_with_offset(bootstrap->coord_dir_offset.load());
    ebr_table = pool.hwcc_get_addr_with_offset(bootstrap->ebr_offset.load());
  }
  cursors_ = static_cast<Cursor *>(pool.hwcc_get_addr_with_offset(
      bootstrap->cursor_region_offset.load())) + 8 * c.node_id;
}

CXLMemory::~CXLMemory() {
  Scope scope(latency_sim::ExecutionClass::kBackground);
  for (uint32_t worker = 0; worker < workers_.size(); ++worker) Unregister(worker);
}

void CXLMemory::Publish() {
  if (fresh_init) bootstrap->init_state.store(2);
}

void CXLMemory::Register(uint32_t worker) {
  Scope scope(latency_sim::ExecutionClass::kBackground);
  if (worker >= workers_.size() || workers_[worker].active.exchange(true, std::memory_order_acq_rel))
    throw std::invalid_argument("invalid or active XTRA worker");
  auto &local = workers_[worker];
  if (local.arena) return;
  try {
    local.arena.emplace(allocator, false);
    const auto slab_off = cursors_[worker].slab_offset.load();
    const auto used = cursors_[worker].used.load();
    if (slab_off) {
      local.arena->Resume(resolve(slab_off, cxl_shm::kSwccSlabBytes), used);
      local.slab_offset = slab_off;
    }
  } catch (...) {
    local.arena.reset();
    local.active.store(false, std::memory_order_release);
    throw;
  }
}

void CXLMemory::Unregister(uint32_t worker) {
  Scope scope(latency_sim::ExecutionClass::kBackground);
  if (worker >= workers_.size()) return;
  auto &local = workers_[worker];
  if (local.arena && local.arena->CurrentSlab()) {
    const auto slab_off = pointer_to_offset(local.arena->CurrentSlab(), cxl_shm::kSwccSlabBytes);
    cursors_[worker].slab_offset.store(slab_off);
    cursors_[worker].used.store(local.arena->CurrentUsed());
  }
  local.active.store(false, std::memory_order_release);
}

void *CXLMemory::AllocateRow(uint32_t worker, size_t bytes) {
  auto &local = workers_[worker];
  void *p = local.arena->Allocate(bytes);
  if (p) {
    const uint64_t slab_off = pointer_to_offset(local.arena->CurrentSlab(), cxl_shm::kSwccSlabBytes);
    if (slab_off != local.slab_offset) {
      local.slab_offset = slab_off;
      cursors_[worker].slab_offset.store(slab_off);
      cursors_[worker].used.store(local.arena->CurrentUsed());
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
