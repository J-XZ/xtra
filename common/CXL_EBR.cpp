#include "common/CXL_EBR.h"

#include <algorithm>

namespace star {
thread_local uint32_t CXL_EBR::worker_id_ = UINT32_MAX;

CXL_EBR::CXL_EBR(CXLMemory &memory)
    : memory_(memory), shared_(static_cast<Shared *>(memory.ebr_table)) {
  if (memory.pool.is_initializer()) {
    Scope scope(latency_sim::ExecutionClass::kBackground);
    shared_->global_epoch.store(0);
    for (auto &host : shared_->cxl_ebr_meta_vec)
      for (auto &meta : host) meta.local_epoch.store(UINT64_MAX);
  }
}

CXL_EBR::~CXL_EBR() {
  Scope scope(latency_sim::ExecutionClass::kBackground);
  auto epoch = all_quiescent() ? UINT64_MAX : read_global_epoch();
  for (auto &local : locals_)
    for (auto &batch : local.retired)
      if (epoch >= batch.epoch + 2) reclaim(batch);
  reclaim_orphans(epoch);
}

void CXL_EBR::thread_init_ebr_meta(uint32_t worker) {
  CX_CHECK(worker < max_thread_num && worker_id_ == UINT32_MAX);
  worker_id_ = worker;
}

void CXL_EBR::add_retired_object(void *ptr) {
  memory_.pointer_to_offset(ptr, 4096);
  auto &local = locals_[worker()];
  auto epoch = read_global_epoch();
  if (local.retired.empty() || local.retired.back().epoch != epoch)
    local.retired.push_back({epoch, {}});
  local.retired.back().objects.push_back(ptr);
  ++local.pending;
}

bool CXL_EBR::all_announced(uint64_t epoch) const {
  for (size_t i = 0; i < memory_.pool.node_count(); ++i)
    for (auto &meta : shared_->cxl_ebr_meta_vec[i])
      if (meta.local_epoch.load(std::memory_order_seq_cst) < epoch) return false;
  return true;
}

void CXL_EBR::reclaim(RetiredBatch &batch) {
  for (auto *p : batch.objects) memory_.allocator.Free(MemoryPool::kSwcc, p, 4096);
}

void CXL_EBR::update_orphans(uint64_t pending) {
  orphan_oldest_epoch_.store(pending ? orphan_retired_.front().epoch : UINT64_MAX,
                             std::memory_order_relaxed);
  orphan_pending_.store(pending, std::memory_order_relaxed);
}

void CXL_EBR::reclaim_orphans(uint64_t epoch) {
  for (;;) {
    RetiredBatch batch;
    {
      std::lock_guard lock(mutex_);
      if (orphan_retired_.empty() || epoch < orphan_retired_.front().epoch + 2) return;
      batch = std::move(orphan_retired_.front());
      orphan_retired_.pop_front();
      update_orphans(orphan_pending_.load(std::memory_order_relaxed) - batch.objects.size());
    }
    reclaim(batch);
  }
}

void CXL_EBR::enter_critical_section() {
  auto &local = locals_[worker()];
  auto &announcement = slot();
  uint64_t epoch;
  do {
    epoch = read_global_epoch();
    announcement.store(epoch, std::memory_order_seq_cst);
  } while (epoch != read_global_epoch());

  const auto pending = orphan_pending_.load(std::memory_order_relaxed);
  const auto oldest = orphan_oldest_epoch_.load(std::memory_order_relaxed);
  const bool need_advance = local.pending + pending >= epoch_advance_threshold ||
      (pending && oldest != UINT64_MAX && oldest + 2 > epoch);
  if (need_advance && all_announced(epoch)) {
    uint64_t expected = epoch;
    if (shared_->global_epoch.cas(expected, epoch + 1))
      announcement.store(++epoch, std::memory_order_seq_cst);
  }
  while (!local.retired.empty() && epoch >= local.retired.front().epoch + 2) {
    auto &batch = local.retired.front();
    reclaim(batch);
    local.pending -= batch.objects.size();
    local.retired.pop_front();
  }
  if (pending) reclaim_orphans(epoch);
}

void CXL_EBR::UnregisterWorkerThread() {
  Scope scope(latency_sim::ExecutionClass::kForeground);
  leave_critical_section();
  auto &local = locals_[worker()];
  if (local.pending) {
    std::lock_guard lock(mutex_);
    for (auto &batch : local.retired) {
      auto pos = std::upper_bound(orphan_retired_.begin(), orphan_retired_.end(), batch.epoch,
          [](uint64_t e, const RetiredBatch &b) { return e < b.epoch; });
      orphan_retired_.insert(pos, std::move(batch));
    }
    update_orphans(orphan_pending_.load(std::memory_order_relaxed) + local.pending);
    local.retired.clear();
    local.pending = 0;
  }
  worker_id_ = UINT32_MAX;
}
}
