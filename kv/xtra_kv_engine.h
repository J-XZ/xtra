#pragma once

#include <stdexcept>

#include "common/CXL_EBR.h"
#include "core/CXLTable.h"
#include "cxl_kv_bench/shared_kv_engine.h"
#include "protocol/XTRA/XTRAHelper.h"

namespace star {
using Rows = std::vector<std::pair<std::string, std::string>>;

inline constexpr cxl_kv_bench::EngineCapabilities StaticCapabilities() {
  return {true, false, 8, 63};
}

enum class ShadowMode { SwccPriv, Local };

template <size_t MaxKeyBytes, class Access>
class XtraKvEngine final : public cxl_kv_bench::SharedKvEngine {
 public:
  using Table = CXLTableBTreeOLC_NHCC<MaxKeyBytes, Access>;
  using Key = FixedBytesKey<MaxKeyBytes>;
  XtraKvEngine(const MemoryConfig &config, size_t fixed_value_size);
  ~XtraKvEngine() override;
  bool SupportsScan() const override { return true; }
  bool SupportsDelete() const override { return false; }
  uint32_t MaxWorkersPerHost() const override { return 8; }
  uint32_t MaxTotalWorkers() const override { return 63; }
  static constexpr uint32_t MaxHosts() { return 8; }

  void RegisterWorkerThread(uint32_t global_id, uint32_t local_idx) override;
  void UnregisterWorkerThread() override;
  void Put(std::string_view key, std::string_view value) override;
  bool Get(std::string_view key, std::string *out) override;
  void Scan(std::string_view start, std::string_view end, uint64_t limit, Rows *out) override;
  bool Delete(std::string_view) override {
    throw std::logic_error("XTRA does not support Delete");
  }
  void CollectSystemStats(Rows *fields) const override;

 private:
  friend struct XtraTestPeer;
  using Row = XTRAMetadataShared;
  Row *resolve(const BTreeOLCValue &value) const {
    return memory_.resolve<Row>(value.row.RawOffsetForLocalStaging(), kRowBytes);
  }
  bool read(Row *row, std::string *out);
  void update(Row *row, std::string_view value);
  const size_t kRowBytes;
  CXLMemory memory_;
  CoordDir<Access> dir_;
  CXL_EBR ebr_;
  Table tree_;
  alignas(64) typename Table::ScanBuffer buffers_[8];
};

std::unique_ptr<cxl_kv_bench::SharedKvEngine> OpenEngine(
    const MemoryConfig &config, size_t key_bytes, size_t fixed_value_size, ShadowMode mode);
}
