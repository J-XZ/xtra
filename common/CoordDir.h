#pragma once

#include <atomic>
#include <memory>

#include "common/CXLCacheOps.h"
#include "common/CXLMemory.h"
#include "common/Version.h"

namespace star {
extern thread_local uint32_t CoordDirThreadId;

struct CoordSlot {
  static constexpr uint64_t kNestedLockCountOffset = 0;
  static constexpr uint64_t kNestedLockCountMask = 0x3F;  // 6 bits: 0-63 nested acquisitions
  static constexpr uint64_t kWriterIdOffset = 6;
  static constexpr uint64_t kWriterIdMask = 0x3F;  // 6 bits: 0-63 thread IDs
  static constexpr uint64_t kVersionOffset = 12;
  static constexpr uint64_t kVersionMask = 0xFFFFFFFFFFFFFull;  // 52 bits for version (bits 12-63)

  // Atomic word containing all fields
  HwWord word;
  static inline uint64_t getNestedLockCount(uint64_t w) {
    return (w >> kNestedLockCountOffset) & kNestedLockCountMask;
  }

  static inline uint64_t getWriterId(uint64_t w) {
    return (w >> kWriterIdOffset) & kWriterIdMask;
  }

  static inline uint64_t getVersion(uint64_t w) {
    return (w >> kVersionOffset) & kVersionMask;
  }

  // Construct a new word from individual fields
  static inline uint64_t makeWord(uint64_t version, uint64_t writerId,
                                  uint64_t nestedLockCount) {
    return ((version & kVersionMask) << kVersionOffset) |
           ((writerId & kWriterIdMask) << kWriterIdOffset) |
           ((nestedLockCount & kNestedLockCountMask) << kNestedLockCountOffset);
  }

  // Check if write-locked
  static inline bool isLocked(uint64_t w) {
    return getWriterId(w) != 0;
  }

  static inline bool isLockedByAnother(uint64_t w) {
    uint64_t writer_id = getWriterId(w);
    return writer_id != 0 && writer_id != CoordDirThreadId;
  }
};
static_assert(sizeof(CoordSlot) == 8);

struct alignas(64) DirectoryCounters {
  std::atomic<uint64_t> coord_retries{0}, shadow_invalidations{0};
};

struct ShadowAccessLocal {
  static constexpr bool local = true;
  using Word = std::atomic<uint64_t>;
  struct View {
    Word *words;
    LATENCY_SIM_FORCE_INLINE uint64_t Load(size_t i, std::memory_order order) const {
      return words[i].load(order);
    }
  };
  static LATENCY_SIM_FORCE_INLINE View view(Word *words, size_t) { return {words}; }

  static LATENCY_SIM_FORCE_INLINE uint64_t load(Word &word, std::memory_order order) {
    return word.load(order);
  }
  static LATENCY_SIM_FORCE_INLINE void store(Word &word, uint64_t value, std::memory_order order) {
    word.store(value, order);
  }
  static LATENCY_SIM_FORCE_INLINE bool cas(Word &word, uint64_t expected, uint64_t value,
                                            std::memory_order order) {
    return word.compare_exchange_strong(expected, value, order, std::memory_order_relaxed);
  }
};

struct ShadowAccessSwccPriv {
  static constexpr bool local = false;
  static constexpr auto domain = MemoryDomain::kOwnerPrivateSwcc;
  using Word = std::atomic<uint64_t>;
  static LATENCY_SIM_FORCE_INLINE auto view(Word *words, size_t count) {
    return latency_sim::FixedLatencySharedAtomicReadView<Word>(domain, words, count);
  }

  static LATENCY_SIM_FORCE_INLINE uint64_t load(Word &word, std::memory_order order) {
    return latency_sim::FixedLatencyAtomicLoad(word, order, domain);
  }
  static LATENCY_SIM_FORCE_INLINE void store(Word &word, uint64_t value, std::memory_order order) {
    latency_sim::FixedLatencyAtomicStore(word, value, order, domain);
  }
  static LATENCY_SIM_FORCE_INLINE bool cas(Word &word, uint64_t expected, uint64_t value,
                                            std::memory_order order) {
    return latency_sim::FixedLatencyAtomicCompareExchangeStrong(
        word, expected, value, order, std::memory_order_relaxed, domain);
  }
};

struct alignas(kCXLCacheLineSize) ShadowSlot {
  // Maximum number of tracked ranges per shadow slot.
  static constexpr int kMaxTrackingEntries = 7;

  // Packed tracking entry: address (48 bits) + size in cache lines (12 bits) + frequency (4 bits)
  // Frequency counter (4 bits) tracks access frequency for LFU eviction (0-15).
  //
  // Bit layout of packed_entry:
  // [63 .... 60][59 .......... 48][47 .................. 0]
  //   Freq (4)   Size (12 bits)        Address (48 bits)
  static constexpr uint64_t kAddressMask = 0x0000FFFFFFFFFFFFull;  // Lower 48 bits
  static constexpr uint64_t kSizeShift = 48;
  static constexpr uint64_t kSizeMask = 0xFFFull;  // 12 bits for size
  static constexpr uint64_t kFreqShift = 60;
  static constexpr uint64_t kFreqMask = 0xFull;  // 4 bits for frequency (0-15)
  static constexpr uint64_t kMaxFreq = 8;
  // meta_word layout (matches CoordSlot version layout)
  // [63 .......... 12][11 ... 6][5 .... 1][0]
  //     Version (52)      Unused   EntryCnt  Writer
  static constexpr uint64_t kWriterBitOffset = 0;
  static constexpr uint64_t kWriterBitMask = 0x1ull;
  static constexpr uint64_t kEntryCountOffset = 1;
  static constexpr uint64_t kEntryCountMask = 0xFull;  // 4 bits (0-15)
  static constexpr uint64_t kVersionOffset = CoordSlot::kVersionOffset;
  static constexpr uint64_t kVersionMask = CoordSlot::kVersionMask;

  static_assert(kMaxTrackingEntries <= kEntryCountMask, "entry_count bits too small");
  static_assert(kEntryCountOffset + 4 <= kVersionOffset, "meta_word layout overlaps version");

  static inline uint64_t get_meta_version(uint64_t meta) {
    return (meta >> kVersionOffset) & kVersionMask;
  }

  static inline uint32_t get_entry_count(uint64_t meta) {
    return static_cast<uint32_t>((meta >> kEntryCountOffset) & kEntryCountMask);
  }

  static inline bool has_writer(uint64_t meta) {
    return (meta & (kWriterBitMask << kWriterBitOffset)) != 0;
  }

  static inline uint64_t make_meta(uint64_t version, uint32_t entry_count, bool has_writer) {
    return ((version & kVersionMask) << kVersionOffset) |
           ((static_cast<uint64_t>(entry_count) & kEntryCountMask) << kEntryCountOffset) |
           (has_writer ? (kWriterBitMask << kWriterBitOffset) : 0);
  }

  // Pack address, size, and frequency into a single 64-bit value
  static uint64_t pack_entry(uint64_t offset, size_t size_bytes, uint64_t freq = 0) {
    auto size_cachelines = size_bytes / 64 + (size_bytes % 64 != 0);
    CX_CHECK(size_bytes > 0 && size_cachelines <= kSizeMask && offset <= kAddressMask);
    return offset | (size_cachelines << kSizeShift) | (freq << kFreqShift);
  }

  static size_t unpack_size(uint64_t packed) {
    return ((packed >> kSizeShift) & kSizeMask) * kCXLCacheLineSize;
  }

  std::atomic<uint64_t> meta_word;
  std::atomic<uint64_t> tracking_entries[kMaxTrackingEntries];

  template <class Access>
  bool is_address_tracked(uint64_t offset, size_t size_bytes, uint32_t entry_count) {
    uint32_t i = 0;
    uint64_t entry = 0;
    {
      auto entries = Access::view(tracking_entries, entry_count);
      for (; i < entry_count; ++i) {
        entry = entries.Load(i, std::memory_order_relaxed);
        if ((entry & kAddressMask) == offset && unpack_size(entry) >= size_bytes) break;
      }
    }
    if (i == entry_count) return false;
    if ((entry >> kFreqShift) < kMaxFreq)
      Access::cas(tracking_entries[i], entry, entry + (1ULL << kFreqShift), std::memory_order_relaxed);
    return true;
  }

  template <class Access>
  bool add_tracking_entry_unsafe(uint64_t offset, size_t size, uint32_t count) {
    uint64_t min_freq = kFreqMask + 1;
    uint32_t victim = count;
    uint32_t i = 0;
    uint64_t entry = 0;
    {
      auto entries = Access::view(tracking_entries, count);
      for (; i < count; ++i) {
        entry = entries.Load(i, std::memory_order_relaxed);
        if ((entry & kAddressMask) == offset) break;
        auto freq = entry >> kFreqShift;
        if (count == kMaxTrackingEntries && freq < min_freq) {
          min_freq = freq;
          victim = i;
        }
      }
    }
    if (i < count) {
      auto freq = entry >> kFreqShift;
      if (unpack_size(entry) < size)
        Access::store(tracking_entries[i], pack_entry(offset, size, freq), std::memory_order_relaxed);
      else if (freq < kMaxFreq)
        Access::cas(tracking_entries[i], entry, entry + (1ULL << kFreqShift), std::memory_order_relaxed);
      return false;
    }
    if (count == kMaxTrackingEntries) {
      for (uint32_t i = 0; i < count; ++i) {
        if (i == victim) continue;
        auto entry = Access::load(tracking_entries[i], std::memory_order_relaxed);
        Access::store(tracking_entries[i], entry - (min_freq << kFreqShift), std::memory_order_relaxed);
      }
    }
    Access::store(tracking_entries[victim], pack_entry(offset, size), std::memory_order_relaxed);
    return count < kMaxTrackingEntries;
  }
};
static_assert(sizeof(ShadowSlot) == 64 && alignof(ShadowSlot) == 64);
static_assert(std::atomic<uint64_t>::is_always_lock_free);

enum class CoherenceResult { kOk, kRetry };

template <class Access>
class ShadowDir {
 public:
  explicit ShadowDir(CXLMemory &memory)
      : memory_(memory), slots_(static_cast<CoordSlot *>(memory.slots)) {
    Scope scope(latency_sim::ExecutionClass::kBackground);
    if constexpr (Access::local) {
      local_ = std::make_unique<ShadowSlot[]>(memory.capacity);
      shadow_slots_ = local_.get();
    } else {
      auto bytes = memory.capacity * sizeof(ShadowSlot);
      shadow_slots_ = static_cast<ShadowSlot *>(memory.pool.ExtraAddr(0, bytes));
      latency_sim::FixedLatencyMemsetShared(MemoryDomain::kOwnerPrivateSwcc, shadow_slots_, 0, bytes);
    }
  }

  [[nodiscard]] CoherenceResult ensure_coherent(size_t slot_index, uint64_t global_version,
                                               void *node_addr, size_t size) {
    const auto offset = memory_.pointer_to_offset(node_addr, size);
    CX_CHECK(size <= ShadowSlot::kSizeMask * 64);
    auto &slot = shadow_slots_[slot_index];
    auto global_version_bits = CoordSlot::getVersion(global_version);
    for (;;) {
      auto meta = Access::load(slot.meta_word, std::memory_order_acquire);
      if (ShadowSlot::has_writer(meta)) {
        _mm_pause();
        continue;
      }
      auto local_version = ShadowSlot::get_meta_version(meta);
      if (local_version > global_version_bits) return CoherenceResult::kRetry;
      auto count = ShadowSlot::get_entry_count(meta);
      if (local_version < global_version_bits) {
        count = 0;
      } else if (slot.is_address_tracked<Access>(offset, size, count)) {
        std::atomic_thread_fence(std::memory_order_acquire);
        auto meta_after = Access::load(slot.meta_word, std::memory_order_acquire);
        if (!ShadowSlot::has_writer(meta_after) && ShadowSlot::get_meta_version(meta_after) == local_version)
          return CoherenceResult::kOk;
        _mm_pause();
        continue;
      }
      auto locked = ShadowSlot::make_meta(global_version_bits, count, true);
      if (!Access::cas(slot.meta_word, meta, locked, std::memory_order_seq_cst)) {
        _mm_pause();
        continue;
      }
      auto cur = slots_[slot_index].word.load(std::memory_order_seq_cst);
      if (CoordSlot::getVersion(cur) != global_version_bits || CoordSlot::isLockedByAnother(cur)) {
        Access::store(slot.meta_word, meta, std::memory_order_release);
        return CoherenceResult::kRetry;
      }
      cxl_invalidate_range_before_read(node_addr, size);
      counters_[CoordDirThreadId].shadow_invalidations.fetch_add(1, std::memory_order_relaxed);
      if (slot.add_tracking_entry_unsafe<Access>(offset, size, count)) ++count;
      Access::store(slot.meta_word, ShadowSlot::make_meta(global_version_bits, count, false),
                    std::memory_order_release);
      return CoherenceResult::kOk;
    }
  }

  void advance_shadow_version(size_t slot_index, uint64_t new_version) {
    auto &word = shadow_slots_[slot_index].meta_word;
    for (;;) {
      auto meta = Access::load(word, std::memory_order_acquire);
      auto updated = ShadowSlot::make_meta(CoordSlot::getVersion(new_version),
                                           ShadowSlot::get_entry_count(meta), false);
      if (!ShadowSlot::has_writer(meta) && Access::cas(word, meta, updated, std::memory_order_acq_rel))
        return;
      _mm_pause();
    }
  }

  DirectoryCounters counters_[64];

 private:
  CXLMemory &memory_;
  CoordSlot *slots_;
  std::unique_ptr<ShadowSlot[]> local_;
  ShadowSlot *shadow_slots_;
};

template <class Access>
class CoordDir {
 public:
  enum class Domain { Data, Index };
  explicit CoordDir(CXLMemory &memory)
      : shadow_dir(memory), memory_(memory), capacity_(memory.capacity),
        slots_(static_cast<CoordSlot *>(memory.slots)) {
    if (memory.pool.is_initializer()) {
      Scope scope(latency_sim::ExecutionClass::kBackground);
      latency_sim::FixedLatencyMemsetShared(hw, slots_, 0, capacity_ * sizeof(CoordSlot));
    }
  }

  static inline uint64_t hash_core(uint64_t key) {
    // MurmurHash3 64-bit finalizer
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdULL;
    key ^= key >> 29;
    key *= 0xc4ceb9fe1a85ec53ULL;
    key ^= key >> 32;
    return key;
  }

  size_t capacity() const { return capacity_; }
  CoordSlot *get_slot(void *node_addr, uint64_t &version, Domain domain = Domain::Data) {
    uint64_t hash = hash_core(memory_.pointer_to_offset(node_addr, 1));
    const size_t index_slots = capacity_ / 8;
    const size_t data_slots = capacity_ - index_slots;
    const size_t index = domain == Domain::Index ? data_slots + hash % index_slots : hash % data_slots;
    auto *slot = &slots_[index];
    version = slot->word.load(std::memory_order_acquire);
    return slot;
  }
  size_t get_slot_index(CoordSlot *slot) const { return slot - slots_; }

  inline bool isValid(uint64_t startRead, uint64_t currentVersion) {
    // Extract version, writerId from start and current snapshots
    uint64_t startVersionBits = CoordSlot::getVersion(startRead);
    uint64_t startWriterId = CoordSlot::getWriterId(startRead);
    uint64_t currentVersionBits = CoordSlot::getVersion(currentVersion);
    uint64_t currentWriterId = CoordSlot::getWriterId(currentVersion);

    // Validation succeeds if any of these conditions is true:
    // 1. Version and writerId unchanged (standard case)
    // 2. Snapshot observed unlocked, now owned by this thread at the same version
    // 3. Snapshot observed this thread's ownership, now released at version+1
    return (startVersionBits == currentVersionBits && startWriterId == currentWriterId) ||
           (startVersionBits == currentVersionBits && currentWriterId == CoordDirThreadId) ||
           (currentVersionBits == startVersionBits + 1 && startWriterId == CoordDirThreadId);
  }

  uint64_t readVersionOrRestart(void *node_addr, bool &needRestart, size_t size,
                                Domain domain = Domain::Data) {
    uint64_t version;
    auto *slot = get_slot(node_addr, version, domain);
    if (CoordSlot::isLockedByAnother(version) ||
        shadow_dir.ensure_coherent(get_slot_index(slot), version, node_addr, size) == CoherenceResult::kRetry)
      retry(needRestart);
    return version;
  }

  void validateVersionOrRestart(void *node_addr, uint64_t startRead, bool &needRestart,
                                Domain domain = Domain::Data) {
    std::atomic_thread_fence(std::memory_order_acquire);
    uint64_t currentVersion;
    get_slot(node_addr, currentVersion, domain);
    if (!isValid(startRead, currentVersion)) retry(needRestart);
  }

  void upgradeToWriteLockOrRestart(void *node_addr, uint64_t &version, bool &needRestart,
                                   size_t size, Domain domain = Domain::Data) {
    CX_CHECK(size > 0 && CoordDirThreadId > 0 && CoordDirThreadId <= CoordSlot::kWriterIdMask);
    uint64_t currentVersion;
    auto *slot = get_slot(node_addr, currentVersion, domain);
    for (;;) {
      if ((version != INVALID_VERSION && !isValid(version, currentVersion)) ||
          CoordSlot::isLockedByAnother(currentVersion))
        return retry(needRestart);
      if (CoordSlot::getWriterId(currentVersion) == CoordDirThreadId) {
        auto count = CoordSlot::getNestedLockCount(currentVersion);
        CX_CHECK(count < CoordSlot::kNestedLockCountMask);
        version = CoordSlot::makeWord(CoordSlot::getVersion(currentVersion), CoordDirThreadId, count + 1);
        slot->word.store(version, std::memory_order_relaxed);
        break;
      }
      auto desired = CoordSlot::makeWord(CoordSlot::getVersion(currentVersion), CoordDirThreadId, 0);
      if (slot->word.cas(currentVersion, desired)) {
        version = desired;
        break;
      }
      _mm_pause();
    }
    if (shadow_dir.ensure_coherent(get_slot_index(slot), version, node_addr, size) == CoherenceResult::kRetry) {
      writeUnlockAbort(node_addr, domain);
      retry(needRestart);
    }
  }

  void writeLockOrRestart(void *node_addr, uint64_t &version, bool &needRestart,
                          size_t size, Domain domain = Domain::Data) {
    CX_CHECK(size > 0);
    version = INVALID_VERSION;
    upgradeToWriteLockOrRestart(node_addr, version, needRestart, size, domain);
  }

  void writeUnlockAndGetVersion(void *node_addr, uint64_t &version, size_t writeback_size,
                                Domain domain = Domain::Data) {
    if (writeback_size) cxl_writeback_range(node_addr, writeback_size);
    release(node_addr, version, domain, true);
  }

  void writeUnlockAbort(void *node_addr, Domain domain = Domain::Data) {
    uint64_t version;
    release(node_addr, version, domain, false);
  }

  ShadowDir<Access> shadow_dir;

 private:
  void retry(bool &needRestart) {
    needRestart = true;
    shadow_dir.counters_[CoordDirThreadId].coord_retries.fetch_add(1, std::memory_order_relaxed);
  }

  void release(void *node_addr, uint64_t &version, Domain domain, bool publish) {
    auto *slot = get_slot(node_addr, version, domain);
    CX_CHECK(CoordSlot::getWriterId(version) == CoordDirThreadId);
    if (CoordSlot::getNestedLockCount(version)) {
      slot->word.store(--version, std::memory_order_relaxed);
    } else {
      version = CoordSlot::makeWord(CoordSlot::getVersion(version) + publish, 0, 0);
      if (publish) shadow_dir.advance_shadow_version(get_slot_index(slot), version);
      slot->word.store(version, std::memory_order_release);
    }
  }
  CXLMemory &memory_;
  const size_t capacity_;
  CoordSlot *slots_;
};
}
