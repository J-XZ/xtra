#include "kv/xtra_kv_engine.h"

namespace star {
namespace {
thread_local const void *RegisteredEngine = nullptr;

constexpr size_t AlignUp64(size_t n) { return (n + 63) & ~size_t(63); }

size_t CheckedRowSize(size_t bytes) {
  constexpr size_t header = sizeof(XTRAMetadataShared);
  if (bytes > ShadowSlot::kSizeMask * 64 - header ||
      AlignUp64(header + bytes) > cxl_shm::kSwccSlabBytes)
    throw std::invalid_argument("XTRA fixed_value_size exceeds row capacity");
  return header + bytes;
}

MemoryConfig CheckedConfig(MemoryConfig config, size_t key_bytes, size_t fixed_value_size) {
  if (!config.node_count || config.node_count > 8 || config.node_id >= config.node_count)
    throw std::invalid_argument("invalid XTRA host layout");
  config.key_bytes = key_bytes;
  config.fixed_value_size = fixed_value_size;
  return config;
}
}

template <size_t N, class Access>
XtraKvEngine<N, Access>::XtraKvEngine(const MemoryConfig &config, size_t fixed_value_size)
    : kRowBytes(CheckedRowSize(fixed_value_size)), memory_(CheckedConfig(config, N, fixed_value_size)),
      dir_(memory_), ebr_(memory_), tree_(memory_, dir_) {
  Scope scope(latency_sim::ExecutionClass::kBackground);
  memory_.Publish();
}

template <size_t N, class Access>
XtraKvEngine<N, Access>::~XtraKvEngine() {
  if (RegisteredEngine == this) UnregisterWorkerThread();
}

template <size_t N, class Access>
void XtraKvEngine<N, Access>::RegisterWorkerThread(uint32_t global_id, uint32_t local_idx) {
  if (CoordDirThreadId || RegisteredEngine || memory_.pool.node_id() >= MaxHosts() ||
      local_idx >= MaxWorkersPerHost() || global_id >= MaxTotalWorkers())
    throw std::invalid_argument("invalid XTRA worker");
  memory_.Register(local_idx);
  try {
    ebr_.thread_init_ebr_meta(local_idx);
  } catch (...) {
    memory_.Unregister(local_idx);
    throw;
  }
  CoordDirThreadId = global_id + 1;
  RegisteredEngine = this;
}

template <size_t N, class Access>
void XtraKvEngine<N, Access>::UnregisterWorkerThread() {
  if (!CoordDirThreadId || RegisteredEngine != this) return;
  const uint32_t w = ebr_.worker();
  ebr_.UnregisterWorkerThread();
  memory_.Unregister(w);
  CoordDirThreadId = 0;
  RegisteredEngine = nullptr;
}

template <size_t N, class Access>
bool XtraKvEngine<N, Access>::read(Row *row, std::string *out) {
  for (;;) {
    bool restart = false;
    auto version = dir_.readVersionOrRestart(row, restart, kRowBytes);
    if (!restart) {
      bool valid = latency_sim::FixedLatencyMemoryLoad(sw, &row->valid_flag);
      auto n = latency_sim::FixedLatencyMemoryLoad(sw, &row->value_len);
      if (valid && n <= kRowBytes - sizeof(Row) && out) {
        latency_sim::FixedLatencySharedReadView bytes(sw, row->data, n);
        out->assign(bytes.sv());
      }
      dir_.validateVersionOrRestart(row, version, restart);
      if (!restart) {
        CX_CHECK(n <= kRowBytes - sizeof(Row));
        if (!valid && out) out->clear();
        return valid;
      }
    }
    _mm_pause();
  }
}

template <size_t N, class Access>
bool XtraKvEngine<N, Access>::Get(std::string_view key, std::string *out) {
  Scope scope(latency_sim::ExecutionClass::kForeground);
  EbrGuard guard(ebr_);
  BTreeOLCValue result;
  if (key.empty() || key.size() > N || !tree_.lookup(key, result)) {
    if (out) out->clear();
    return false;
  }
  return read(resolve(result), out);
}

template <size_t N, class Access>
void XtraKvEngine<N, Access>::update(Row *row, std::string_view value) {
  for (;;) {
    bool restart = false;
    uint64_t version;
    dir_.writeLockOrRestart(row, version, restart, kRowBytes);
    if (!restart) {
      CX_CHECK(latency_sim::FixedLatencyMemoryLoad(sw, &row->valid_flag));
      latency_sim::FixedLatencyMemoryStore(sw, &row->value_len, static_cast<uint32_t>(value.size()));
      latency_sim::FixedLatencyCopyLocalToShared(sw, row->data, value.data(), value.size());
      dir_.writeUnlockAndGetVersion(row, version, sizeof(Row) + value.size());
      return;
    }
    _mm_pause();
  }
}

template <size_t N, class Access>
void XtraKvEngine<N, Access>::Put(std::string_view key, std::string_view value) {
  if (key.empty() || key.size() > N || value.size() > kRowBytes - sizeof(Row))
    throw std::invalid_argument("invalid XTRA key or value length");
  Scope scope(latency_sim::ExecutionClass::kForeground);
  EbrGuard guard(ebr_);
  BTreeOLCValue existing;
  if (tree_.lookup(key, existing)) return update(resolve(existing), value);

  const auto k = Key::from(key);
  auto allocate = [&](BTreeOLCValue &v) {
    auto *row = static_cast<Row *>(memory_.AllocateRow(ebr_.worker(), AlignUp64(kRowBytes)));
    if (!row) return false;
    latency_sim::FixedLatencyMemoryStore(sw, &row->valid_flag, uint32_t{1});
    latency_sim::FixedLatencyMemoryStore(sw, &row->value_len, static_cast<uint32_t>(value.size()));
    latency_sim::FixedLatencyCopyLocalToShared(sw, row->data, value.data(), value.size());
    cxl_writeback_range_no_fence(row, sizeof(Row) + value.size());
    v.row = BTreeOLCValue::Row::FromLocal(memory_.base(), row);
    return true;
  };
  using btreeolc_nhcc::InsertResult;
  for (unsigned attempts = 0;; ++attempts) {
    switch (tree_.insert_lazy(k, allocate, &existing)) {
      case InsertResult::kInserted: return;
      case InsertResult::kExists: return update(resolve(existing), value);
      case InsertResult::kOutOfMemory: throw std::bad_alloc();
      case InsertResult::kPageAllocRetry:
        if (!memory_.RefillPageCache()) throw std::bad_alloc();
        break;
      case InsertResult::kAllocRetry:
        if (attempts >= 15 && (attempts & 15) == 15 && memory_.SlabExhausted()) throw std::bad_alloc();
        if (attempts >= (1U << 22)) throw std::runtime_error("XTRA slab allocation contention");
        _mm_pause();
        break;
    }
  }
}

template <size_t N, class Access>
void XtraKvEngine<N, Access>::Scan(std::string_view start, std::string_view end,
                                   uint64_t limit, Rows *out) {
  Scope scope(latency_sim::ExecutionClass::kForeground);
  EbrGuard guard(ebr_);
  if (!out) return;
  std::string saved_start, saved_end;
  auto preserve = [&](std::string_view &s, std::string &save) {
    if (s.empty()) return;
    for (auto &row : *out) {
      for (auto *str : {&row.first, &row.second}) {
        if (uintptr_t(s.data()) - uintptr_t(str->data()) <= str->capacity()) {
          save.assign(s);
          s = save;
          return;
        }
      }
    }
  };
  preserve(start, saved_start);
  preserve(end, saved_end);
  if (!limit || (!end.empty() && end <= start)) {
    out->clear();
    return;
  }
  size_t i = 0;
  tree_.scanOCC(start, end, limit, buffers_[ebr_.worker()], [&](std::string_view key, BTreeOLCValue value) {
    if (i == out->size()) out->emplace_back();
    auto &row = (*out)[i++];
    row.first.assign(key);
    CX_CHECK(read(resolve(value), &row.second));
  });
  out->resize(i);
}

template <size_t N, class Access>
void XtraKvEngine<N, Access>::CollectSystemStats(Rows *fields) const {
  auto free = memory_.allocator.GetFreeMemory(MemoryPool::kSwcc);
  auto hw_free = memory_.allocator.GetFreeMemory(MemoryPool::kHwcc);
  uint64_t retries = 0, invalidations = 0;
  for (auto &stats : dir_.shadow_dir.counters_) {
    retries += stats.coord_retries.load(std::memory_order_relaxed);
    invalidations += stats.shadow_invalidations.load(std::memory_order_relaxed);
  }
  auto add = [&](const char *name, uint64_t value) { fields->emplace_back(name, std::to_string(value)); };
  add("hwcc_used_bytes", memory_.pool.get_hwcc_pool_size() - hw_free);
  add("swcc_used_bytes", memory_.pool.get_swcc_pool_size() - free);
  add("swcc_free", free);
  fields->emplace_back("shadow_dir_mode", Access::local ? "local" : "swcc_priv");
  add("coord_dir_slots", dir_.capacity());
  add("coord_dir_bytes", dir_.capacity() * sizeof(CoordSlot));
  add("local_meta_bytes", sizeof(*this) + (Access::local ? dir_.capacity() * sizeof(ShadowSlot) : 0));
  add("coord_retries", retries);
  add("shadow_invalidations", invalidations);
}

template class XtraKvEngine<8, ShadowAccessLocal>;
template class XtraKvEngine<16, ShadowAccessLocal>;
template class XtraKvEngine<32, ShadowAccessLocal>;
template class XtraKvEngine<8, ShadowAccessSwccPriv>;
template class XtraKvEngine<16, ShadowAccessSwccPriv>;
template class XtraKvEngine<32, ShadowAccessSwccPriv>;

template <class Access>
std::unique_ptr<cxl_kv_bench::SharedKvEngine> OpenTyped(
    const MemoryConfig &config, size_t key_bytes, size_t fixed_value_size) {
  switch (key_bytes) {
    case 8: return std::make_unique<XtraKvEngine<8, Access>>(config, fixed_value_size);
    case 16: return std::make_unique<XtraKvEngine<16, Access>>(config, fixed_value_size);
    case 32: return std::make_unique<XtraKvEngine<32, Access>>(config, fixed_value_size);
    default: throw std::invalid_argument("XTRA requires 8, 16 or 32 byte keys");
  }
}

std::unique_ptr<cxl_kv_bench::SharedKvEngine> OpenEngine(
    const MemoryConfig &config, size_t key_bytes, size_t fixed_value_size, ShadowMode mode) {
  if (mode == ShadowMode::Local) return OpenTyped<ShadowAccessLocal>(config, key_bytes, fixed_value_size);
  return OpenTyped<ShadowAccessSwccPriv>(config, key_bytes, fixed_value_size);
}
}
