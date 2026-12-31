#pragma once

#include "cxl_shm/memory_utils.h"

namespace star {
using latency_sim::MemoryDomain;
inline constexpr size_t kCXLCacheLineSize = 64;

LATENCY_SIM_FORCE_INLINE void cxl_writeback_range_no_fence(const void *addr, size_t size) {
  latency_sim::FixedLatencyCacheWriteback(MemoryDomain::kSwcc, addr, size);
}

LATENCY_SIM_FORCE_INLINE void cxl_writeback_range(const void *addr, size_t size) {
  cxl_writeback_range_no_fence(addr, size);
  memory_utils::flush_writeback_fence();
}

LATENCY_SIM_FORCE_INLINE void cxl_invalidate_range_before_read(void *addr, size_t size) {
  latency_sim::FixedLatencyCacheInvalidate(MemoryDomain::kSwcc, addr, size);
  memory_utils::flush_invalidate_fence();
}
}
