#pragma once

#include "common/btree_olc_nhcc/BTreeOLC_CXL.h"

namespace star {
template <size_t MaxKeyBytes>
struct FixedBytesKey {
  uint16_t len;
  char data[MaxKeyBytes];

  FixedBytesKey() = default;
  FixedBytesKey(const FixedBytesKey &) = default;
  FixedBytesKey &operator=(const FixedBytesKey &) = default;

  static FixedBytesKey from(std::string_view key) {
    CX_CHECK(key.size() <= MaxKeyBytes);
    FixedBytesKey k{};
    k.len = key.size();
    if (k.len) std::memcpy(k.data, key.data(), k.len);
    return k;
  }
  std::string_view view() const { return {data, len}; }

  LATENCY_SIM_FORCE_INLINE uint16_t shared_length() const {
    latency_sim::FixedLatencySharedReadView length(sw, &len, sizeof(len));
    return *length.as<uint16_t>();
  }
  LATENCY_SIM_FORCE_INLINE int compare(std::string_view key, bool &restart) const {
    auto n = shared_length();
    if (n > MaxKeyBytes) {
      restart = true;
      return 0;
    }
    latency_sim::FixedLatencySharedReadView bytes(sw, data, n);
    return bytes.sv().compare(key);
  }
  LATENCY_SIM_FORCE_INLINE bool stage(FixedBytesKey &out) const {
    auto n = shared_length();
    if (n > MaxKeyBytes) return false;
    out.len = n;
    if (n) {
      latency_sim::FixedLatencySharedReadView bytes(sw, data, n);
      std::memcpy(out.data, bytes.data(), n);
    }
    return true;
  }
};

struct BTreeOLCValue {
  using Row = cxl_shm::CxlOffsetPtr<void, MemoryDomain::kSwcc>;
  Row row;
  BTreeOLCValue() = default;
  BTreeOLCValue(const BTreeOLCValue &) = default;
  BTreeOLCValue &operator=(const BTreeOLCValue &) = default;
  static BTreeOLCValue stage(uint64_t offset) {
    return {Row::FromOffsetForLocalStaging(offset)};
  }
};

static_assert(std::is_trivial_v<FixedBytesKey<8>>);
static_assert(std::is_trivial_v<FixedBytesKey<16>>);
static_assert(std::is_trivial_v<FixedBytesKey<32>>);
static_assert(std::is_trivial_v<BTreeOLCValue> && sizeof(BTreeOLCValue) == 8);

template <size_t MaxKeyBytes, class Access>
using CXLTableBTreeOLC_NHCC = btreeolc_nhcc::BPlusTree<
    FixedBytesKey<MaxKeyBytes>, BTreeOLCValue, CoordDir<Access>>;
}
