#pragma once

#include <deque>
#include <mutex>
#include <vector>

#include "common/CXLMemory.h"

namespace star {
class CXL_EBR {
 public:
  static constexpr size_t max_host_num = 8, max_thread_num = 8;
  static constexpr uint64_t epoch_advance_threshold = 100;
  struct alignas(64) EBRMetaCXL {
    HwWord local_epoch;
  };
  struct Shared {
    alignas(64) HwWord global_epoch;
    EBRMetaCXL cxl_ebr_meta_vec[max_host_num][max_thread_num];
  };
  static_assert(sizeof(Shared) == 4160);

  explicit CXL_EBR(CXLMemory &memory);
  ~CXL_EBR();
  void thread_init_ebr_meta(uint32_t worker);
  void UnregisterWorkerThread();
  void add_retired_object(void *ptr);
  void enter_critical_section();
  void leave_critical_section() {
    slot().store(UINT64_MAX);
  }
  uint64_t read_global_epoch() const {
    return shared_->global_epoch.load(std::memory_order_seq_cst);
  }
  bool all_quiescent() const { return all_announced(UINT64_MAX); }
  uint32_t worker() const {
    CX_CHECK(worker_id_ < max_thread_num);
    return worker_id_;
  }

 private:
  struct RetiredBatch {
    uint64_t epoch;
    std::vector<void *> objects;
  };
  struct alignas(64) EBRMetaLocal {
    std::deque<RetiredBatch> retired;
    uint64_t pending = 0;
  };
  HwWord &slot() { return shared_->cxl_ebr_meta_vec[memory_.pool.node_id()][worker()].local_epoch; }
  bool all_announced(uint64_t epoch) const;
  void reclaim(RetiredBatch &batch);
  void reclaim_orphans(uint64_t epoch);
  void update_orphans(uint64_t pending);

  CXLMemory &memory_;
  Shared *shared_;
  static thread_local uint32_t worker_id_;
  EBRMetaLocal locals_[max_thread_num];
  std::mutex mutex_;
  std::deque<RetiredBatch> orphan_retired_;
  std::atomic<uint64_t> orphan_pending_{0}, orphan_oldest_epoch_{UINT64_MAX};
};

class EbrGuard {
 public:
  explicit EbrGuard(CXL_EBR &ebr) : ebr_(ebr) { ebr_.enter_critical_section(); }
  ~EbrGuard() { ebr_.leave_critical_section(); }
  EbrGuard(const EbrGuard &) = delete;
  EbrGuard &operator=(const EbrGuard &) = delete;
 private:
  CXL_EBR &ebr_;
};
}
