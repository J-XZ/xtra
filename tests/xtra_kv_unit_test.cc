#include "tests/xtra_fixture.h"
#include "tools/xtra_runner.h"
#include "cxl_kv_bench/e2e_microbench.h"
#include "cxl_kv_bench/trace_runner.h"

using namespace star;
using namespace star::test;

template <class Exception, class F>
void Reject(F &&fn) {
  try {
    fn();
  } catch (const Exception &) {
    return;
  }
  CX_FATAL("expected rejection");
}

void Capabilities() {
  CX_CHECK(star::CheckHosts(8) && !star::CheckHosts(9));
  cxl_kv_bench::MicrobenchOptions micro;
  micro.workers_per_host = 9;
  CX_CHECK(!CheckMicrobenchCapabilities(micro, StaticCapabilities()));
  micro.workers_per_host = 8;
  micro.barrier.node_ips.resize(8);
  CX_CHECK(!CheckMicrobenchCapabilities(micro, StaticCapabilities()));
  cxl_kv_bench::TraceSessionPhase phase;
  phase.nodes.resize(8);
  for (auto &node : phase.nodes) node.trace_workers = 8;
  phase.ops = {"GET"};
  CX_CHECK(!CheckTraceCapabilities({phase}, StaticCapabilities()));
  phase.nodes.back().trace_workers = 7;
  CX_CHECK(CheckTraceCapabilities({phase}, StaticCapabilities()));
  phase.ops = {"DELETE"};
  CX_CHECK(!CheckTraceCapabilities({phase}, StaticCapabilities()));
}

template <size_t Width, class Access>
void Concurrent(size_t count) {
  PoolFile file(Width == 16 ? 32 : 16, 1, 5, !Access::local);
  XtraKvEngine<Width, Access> engine(file.config, 96);
  std::atomic<int> ready{0};
  std::thread workers[4];
  for (size_t i = 0; i < 4; ++i) {
    workers[i] = std::thread([&, i] {
      engine.RegisterWorkerThread(i, i);
      ++ready;
      while (ready != 4) _mm_pause();
      std::string out;
      Rows rows;
      for (size_t j = i; j < count; j += 4) {
        auto key = Key(count - j - 1, Width);
        engine.Put(key, key);
        CX_CHECK(engine.Get(key, &out) && out == key);
        if ((j / 4) % 11 == 0) {
          engine.Put(Key(0, Width), Key(0, Width));
          engine.Scan(key, "", 13, &rows);
          CX_CHECK(!rows.empty() && rows.front().first == key && rows.size() <= 13);
          for (size_t k = 0; k < rows.size(); ++k) {
            CX_CHECK(rows[k].first == rows[k].second);
            CX_CHECK(!k || rows[k - 1].first < rows[k].first);
          }
        }
      }
      engine.UnregisterWorkerThread();
    });
  }
  for (auto &worker : workers) worker.join();
  engine.RegisterWorkerThread(0, 0);
  CheckRange(engine, count, Width);
  CX_CHECK(Leaves(engine).size() >= 3);
  Rows stats;
  engine.CollectSystemStats(&stats);
  auto has = [&](std::string name, std::string value) {
    return std::find(stats.begin(), stats.end(), std::make_pair(name, value)) != stats.end();
  };
  CX_CHECK(has("shadow_dir_mode", Access::local ? "local" : "swcc_priv"));
  CX_CHECK(has("coord_dir_slots", std::to_string(file.config.coord_dir_capacity_override)));
  CX_CHECK(stats.size() == 9);
  engine.UnregisterWorkerThread();
}

template <class Access>
void SuccessorConflict() {
  using Engine = XtraKvEngine<32, Access>;
  using Dir = CoordDir<Access>;
  constexpr size_t n = Engine::Table::BTreeLeaf::maxEntries;
  PoolFile file(1024, 1, 3, !Access::local);
  Engine engine(file.config, 8);
  engine.RegisterWorkerThread(0, 0);
  for (size_t i = 0; i <= n; ++i) engine.Put(Key(n * 2 - i), "x");
  auto leaves = Leaves(engine);
  CX_CHECK(leaves.size() == 2);
  for (size_t i = n / 2 + 1; i < n; ++i) engine.Put(Key(i), "x");
  auto &dir = XtraTestPeer::dir(engine);
  auto *next = leaves.back();
  Scope scope(fg);
  uint64_t v;
  auto *slot = dir.get_slot(next, v, Dir::Domain::Index);
  CX_CHECK(slot != dir.get_slot(leaves.front(), v, Dir::Domain::Index));
  CX_CHECK(slot != dir.get_slot(XtraTestPeer::tree(engine).root(), v, Dir::Domain::Index));
  bool restart = false;
  next->writeLockOrRestart(dir, restart);
  CX_CHECK(!restart && leaves.front()->getCount() == n);
  std::thread contender([&] {
    engine.RegisterWorkerThread(1, 1);
    engine.Put(Key(0), "split");
    engine.UnregisterWorkerThread();
  });
  while (!dir.shadow_dir.counters_[2].coord_retries.load()) _mm_pause();
  CX_CHECK(leaves.front()->next_.Load(XtraTestPeer::memory(engine).base()) == next);
  next->writeUnlockAbort(dir);
  contender.join();
  CX_CHECK(Leaves(engine).size() == 3);
  engine.UnregisterWorkerThread();
}

template <class Access>
void Directory(size_t capacity) {
  PoolFile file(capacity, 1, 2, !Access::local);
  XtraKvEngine<8, Access> e(file.config, 120);
  e.RegisterWorkerThread(0, 0);
  auto &mem = XtraTestPeer::memory(e);
  auto &dir = XtraTestPeer::dir(e);
  Scope scope(fg);
  auto *p = static_cast<char *>(mem.allocator.Allocate(SW, 65536));
  uint64_t snapshot;
  auto *slot = dir.get_slot(p, snapshot);
  const auto index = dir.get_slot_index(slot);
  bool restart = false;
  auto before = cxl_kv_bench::CaptureSimCounters();
  auto v = dir.readVersionOrRestart(p, restart, 64);
  CX_CHECK(!restart);
  dir.validateVersionOrRestart(p, v, restart);
  CX_CHECK(!restart);
  CX_CHECK(dir.shadow_dir.ensure_coherent(index, v, p, 128) == CoherenceResult::kOk);
  auto &miss = dir.shadow_dir.counters_[1].shadow_invalidations;
  CX_CHECK(miss == 2);
  dir.readVersionOrRestart(p, restart, 128);
  CX_CHECK(!restart && miss == 2);
  std::vector<char *> collisions;
  for (size_t i = 128; i < 65536 && collisions.size() < 9; i += 128) {
    uint64_t other;
    if (dir.get_slot(p + i, other) == slot) collisions.push_back(p + i);
  }
  CX_CHECK(collisions.size() == 9);
  for (auto *q : collisions) dir.readVersionOrRestart(q, restart, 128);
  CX_CHECK(!restart && miss == 11);
  auto *evicted = collisions.front();
  std::atomic<int> stage{0};
  std::thread delayed([&] {
    e.RegisterWorkerThread(1, 1);
    Scope reader(fg);
    uint64_t old;
    CX_CHECK(dir.get_slot(evicted, old) == slot);
    stage.store(1);
    while (stage.load() < 2) _mm_pause();
    CX_CHECK(dir.shadow_dir.ensure_coherent(index, old, evicted, 128) == CoherenceResult::kRetry);
    stage.store(3);
    while (stage.load() < 4) _mm_pause();
    CX_CHECK(dir.shadow_dir.ensure_coherent(index, old, evicted, 128) == CoherenceResult::kRetry);
    bool retry = false;
    dir.validateVersionOrRestart(evicted, old, retry);
    CX_CHECK(retry);
    e.UnregisterWorkerThread();
  });
  while (!stage.load()) _mm_pause();
  dir.writeLockOrRestart(p, v, restart, 128);
  CX_CHECK(!restart);
  auto prev = miss.load();
  dir.writeLockOrRestart(evicted, v, restart, 128);
  CX_CHECK(!restart && CoordSlot::getNestedLockCount(v) == 1 && miss == prev + 1);
  latency_sim::FixedLatencyMemoryStore(sw, evicted, 'q');
  for (auto *q : collisions) {
    if (q != evicted) dir.readVersionOrRestart(q, restart, 128);
  }
  stage.store(2);
  while (stage.load() < 3) _mm_pause();
  CX_CHECK(latency_sim::FixedLatencyMemoryLoad(sw, evicted) == 'q');
  dir.writeUnlockAndGetVersion(evicted, v, 128);
  dir.writeUnlockAndGetVersion(p, v, 128);
  stage.store(4);
  delayed.join();
  auto delta = cxl_kv_bench::DiffSimCounters(before, cxl_kv_bench::CaptureSimCounters());
  CX_CHECK(delta.enabled && !delta.counters[3] && !delta.counters[4]);
  CX_CHECK(!delta.counters[13] && !delta.counters[14]);
  if (Access::local) CX_CHECK(!delta.counters[10] && !delta.counters[11]);
  else CX_CHECK(delta.counters[10] && delta.counters[11]);
  before = cxl_kv_bench::CaptureSimCounters();
  auto local = BTreeOLCValue::Row::FromLocal(mem.base(), p);
  auto copy = BTreeOLCValue::stage(local.RawOffsetForLocalStaging());
  CX_CHECK(mem.resolve(copy.row.RawOffsetForLocalStaging(), 128) == p);
  CX_CHECK(before.counters == cxl_kv_bench::CaptureSimCounters().counters);
  mem.allocator.Free(SW, p, 65536);
  e.UnregisterWorkerThread();
}

void Epochs() {
  PoolFile file(16, 2, 2);
  CXLMemory memory(file.config);
  auto &a = memory.allocator;
  Scope scope(fg);
  const auto before = a.GetFreeMemory(SW);
  auto &remote = static_cast<CXL_EBR::Shared *>(memory.ebr_table)->cxl_ebr_meta_vec[1][7].local_epoch;
  {
    CXL_EBR ebr(memory);
    CX_CHECK(ebr.all_quiescent());
    std::atomic<unsigned> phase{0};
    std::thread reader([&] {
      Scope active(fg);
      ebr.thread_init_ebr_meta(1);
      {
        EbrGuard guard(ebr);
        phase.store(1);
        while (phase.load() == 1) _mm_pause();
      }
      phase.store(3);
      while (phase.load() == 3) _mm_pause();
      ebr.UnregisterWorkerThread();
    });
    while (!phase.load()) _mm_pause();
    remote.store(0);
    std::thread retire([&] {
      Scope active(fg);
      ebr.thread_init_ebr_meta(0);
      {
        EbrGuard guard(ebr);
        for (int i = 0; i < 105; ++i) ebr.add_retired_object(a.Allocate(SW, 4096));
      }
      ebr.UnregisterWorkerThread();
    });
    retire.join();
    ebr.thread_init_ebr_meta(2);
    for (int i = 0; i < 5; ++i) {
      EbrGuard guard(ebr);
    }
    CX_CHECK(ebr.read_global_epoch() == 1);
    a.DrainAllCaches();
    CX_CHECK(a.GetFreeMemory(SW) == before - 105 * 4096);
    phase.store(2);
    while (phase.load() != 3) _mm_pause();
    {
      EbrGuard guard(ebr);
      CX_CHECK(ebr.read_global_epoch() == 1);
    }
    remote.store(UINT64_MAX);
    {
      EbrGuard guard(ebr);
      CX_CHECK(ebr.read_global_epoch() == 2);
    }
    a.DrainAllCaches();
    CX_CHECK(a.GetFreeMemory(SW) == before);
    phase.store(4);
    reader.join();
    ebr.add_retired_object(a.Allocate(SW, 4096));
    ebr.UnregisterWorkerThread();
    ebr.thread_init_ebr_meta(3);
    for (int i = 0; i < 2; ++i) {
      EbrGuard guard(ebr);
    }
    a.DrainAllCaches();
    CX_CHECK(a.GetFreeMemory(SW) == before);
    ebr.UnregisterWorkerThread();
    CX_CHECK(ebr.all_quiescent());
  }
  void *held = nullptr;
  {
    CXL_EBR ebr(memory);
    ebr.thread_init_ebr_meta(0);
    held = a.Allocate(SW, 4096);
    ebr.add_retired_object(held);
    ebr.UnregisterWorkerThread();
    remote.store(0);
    CX_CHECK(!ebr.all_quiescent());
  }
  a.DrainAllCaches();
  CX_CHECK(a.GetFreeMemory(SW) == before - 4096);
  remote.store(UINT64_MAX);
  a.Free(SW, held, 4096);
  {
    CXL_EBR ebr(memory);
    ebr.thread_init_ebr_meta(0);
    ebr.add_retired_object(a.Allocate(SW, 4096));
    ebr.UnregisterWorkerThread();
  }
  a.DrainAllCaches();
  CX_CHECK(a.GetFreeMemory(SW) == before);
}

void BinaryKeys() {
  PoolFile file(32, 1, 2);
  XtraKvEngine<16, ShadowAccessSwccPriv> e(file.config, 96);
  e.RegisterWorkerThread(0, 0);
  Reject<std::invalid_argument>([&] { e.Put("", "v"); });
  std::string out;
  for (const auto &key : {std::string("missing"), std::string(33, 'x'), std::string()}) {
    out = "stale";
    CX_CHECK(!e.Get(key, &out) && out.empty());
  }
  std::vector<std::string> keys{std::string(1, 0), "a", std::string("a\0", 2),
                                std::string(16, 'a'), std::string(1, char(128)), std::string(1, char(255))};
  const std::string payload(96, char(255));
  for (auto &key : keys) e.Put(key, payload);
  Rows rows;
  e.Scan("", "", UINT64_MAX, &rows);
  CX_CHECK(rows.size() == keys.size());
  for (size_t i = 0; i < keys.size(); ++i) {
    CX_CHECK(rows[i].first == keys[i] && rows[i].second == payload);
    auto alias = keys[i];
    CX_CHECK(e.Get(alias, &alias) && alias == payload);
  }
  e.Scan(rows[2].first, rows[5].first, 2, &rows);
  CX_CHECK(rows.size() == 2 && rows[0].first == keys[2] && rows[1].first == keys[3]);
  e.Scan("", "", 0, &rows);
  CX_CHECK(rows.empty());
  e.Put("k", "");
  out = "stale";
  CX_CHECK(e.Get("k", &out) && out.empty());
  e.UnregisterWorkerThread();
}

void ReopenAndAutoCleanup() {
  using Engine = XtraKvEngine<16, ShadowAccessLocal>;
  PoolFile file(32, 1, 3, false);
  uint64_t last, free_before;
  {
    Engine e(file.config, 32);
    e.RegisterWorkerThread(0, 0);
    for (size_t i = 0; i < 8; ++i) e.Put(Key(i, 16), Key(i, 16));
    Scope scope(fg);
    auto &mem = XtraTestPeer::memory(e);
    CX_CHECK(mem.fresh_init);
    last = mem.pointer_to_offset(XtraTestPeer::row(e, Key(7, 16)), 64);
    mem.allocator.DrainAllCaches();
    free_before = mem.allocator.GetFreeMemory(SW);
  }
  CX_CHECK(!CoordDirThreadId);
  {
    Engine e(file.config, 32);
    e.RegisterWorkerThread(0, 0);
    std::thread duplicate([&] {
      Reject<std::invalid_argument>([&] { e.RegisterWorkerThread(1, 0); });
      e.UnregisterWorkerThread();
    });
    duplicate.join();
    for (size_t i = 8; i < 16; ++i) e.Put(Key(i, 16), Key(i, 16));
    Scope scope(fg);
    auto &mem = XtraTestPeer::memory(e);
    CX_CHECK(!mem.fresh_init);
    CX_CHECK(mem.pointer_to_offset(XtraTestPeer::row(e, Key(8, 16)), 64) == last + 64);
    mem.allocator.DrainAllCaches();
    CX_CHECK(mem.allocator.GetFreeMemory(SW) == free_before);
    Rows rows;
    e.Scan("", "", UINT64_MAX, &rows);
    CX_CHECK(rows.size() == 16);
    for (size_t i = 0; i < 16; ++i) {
      auto key = Key(i, 16);
      std::string out;
      CX_CHECK(e.Get(key, &out) && out == key);
      CX_CHECK(rows[i].first == key && rows[i].second == key);
    }
    e.UnregisterWorkerThread();
    e.UnregisterWorkerThread();
  }
  Reject<std::invalid_argument>([&] { XtraKvEngine<8, ShadowAccessLocal> e(file.config, 32); });
  Reject<std::invalid_argument>([&] { Engine e(file.config, 31); });
}

void ScanBoundariesAndConcurrentSplit() {
  using Engine = XtraKvEngine<32, ShadowAccessLocal>;
  constexpr size_t n = Engine::Table::BTreeLeaf::maxEntries;
  constexpr size_t stable = 3 * n;
  PoolFile file(1024, 1, 3, false);
  Engine e(file.config, 32);
  e.RegisterWorkerThread(0, 0);
  auto put = [&](size_t i) { e.Put(Key(i, 32), Key(i, 32)); };
  for (size_t i = 0; i < stable; ++i) put(4 * i);
  const auto leaves = Leaves(e).size();
  CX_CHECK(leaves > 2);
  Rows rows;
  const auto next = 4 * (n / 2);
  for (auto end : {next, next - 1}) {
    e.Scan("", Key(end, 32), UINT64_MAX, &rows);
    CX_CHECK(rows.size() == n / 2);
    for (size_t i = 0; i < rows.size(); ++i)
      CX_CHECK(rows[i].first == Key(4 * i, 32) && rows[i].second == rows[i].first);
  }
  for (size_t end : {0, 1}) {
    rows = {{Key(1, 32), Key(end, 32)}};
    e.Scan(rows.front().first, rows.front().second, UINT64_MAX, &rows);
    CX_CHECK(rows.empty());
  }
  std::atomic<size_t> scans{0};
  std::atomic<bool> done{false};
  std::thread writer([&] {
    e.RegisterWorkerThread(1, 1);
    for (size_t i = 0; i < stable; ++i) {
      while (scans.load() <= i / n) _mm_pause();
      for (size_t j = 1; j <= 3; ++j) put(4 * i + j);
    }
    e.UnregisterWorkerThread();
    done.store(true);
  });
  do {
    e.Scan("", "", UINT64_MAX, &rows);
    size_t found = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      CX_CHECK(rows[i].first == rows[i].second);
      CX_CHECK(!i || rows[i - 1].first < rows[i].first);
      if (rows[i].first == Key(4 * found, 32)) ++found;
    }
    CX_CHECK(found == stable);
    ++scans;
  } while (!done.load());
  writer.join();
  CX_CHECK(Leaves(e).size() > leaves);
  CheckRange(e, 4 * stable, 32);
  e.UnregisterWorkerThread();
}

void Capacity() {
  for (size_t h : {32, 64, 128, 256, 512, 1024}) {
    auto layout = cxl_shm::SharedAllocator::ComputeLayout(h * MiB, 65536 * MiB);
    CX_CHECK(layout.hwcc_slabs == 4 * h - 14);
    auto slots = (layout.hwcc_slabs - 1) * cxl_shm::kHwccSlabBytes / sizeof(CoordSlot);
    CX_CHECK(slots * sizeof(ShadowSlot) == (8 * h - 30) * MiB);
  }
  constexpr uint64_t high = 1ULL << 56;
  constexpr uint64_t max = ShadowSlot::kAddressMask;
  CX_CHECK(CXLMemory::valid_range(high, high + 64, 64, 64, 64));
  CX_CHECK(!CXLMemory::valid_range(high, high + 64, 65, 64, 64));
  CX_CHECK(!CXLMemory::valid_range(high, high + 128, 1, 64, 64));
  CX_CHECK(!CXLMemory::valid_range(high, high + 63, 1, 64, 64));
  CX_CHECK(!CXLMemory::valid_range(high, high, 0, 64, 64));
  CX_CHECK(!CXLMemory::valid_range(UINTPTR_MAX - 128, UINTPTR_MAX - 64, 65, 64, 128));
  CX_CHECK(CXLMemory::valid_range(high, high + max, 1, 64, max));
  CX_CHECK(!CXLMemory::valid_range(high, high + max, 2, 64, max));
  CX_CHECK(!CXLMemory::valid_range(high, high + max + 1, 1, 64, max));
  CX_CHECK(ShadowSlot::unpack_size(ShadowSlot::pack_entry(max, 262080)) == 262080);
  PoolFile file(0, 1, 3, false);
  using Engine = XtraKvEngine<8, ShadowAccessLocal>;
  for (size_t size : {size_t(262073), SIZE_MAX})
    Reject<std::invalid_argument>([&] { Engine invalid(file.config, size); });
  Engine e(file.config, 262072);
  auto &mem = XtraTestPeer::memory(e);
  CX_CHECK(mem.capacity == 49 * cxl_shm::kHwccSlabBytes / 8);
  CX_CHECK(mem.pointer_to_offset(mem.pool.get_swcc_base_addr(), 4096) == 16 * MiB);
  Reject<std::invalid_argument>([&] { e.RegisterWorkerThread(63, 0); });
  Reject<std::invalid_argument>([&] { e.RegisterWorkerThread(0, 8); });
  e.RegisterWorkerThread(62, 7);
  CX_CHECK(CoordDirThreadId == 63);
  for (int i = 0; i < 65; ++i) e.Put(Key(i), Key(i));
  {
    Scope scope(fg);
    auto *a = XtraTestPeer::row(e, Key(0));
    auto *b = XtraTestPeer::row(e, Key(64));
    CX_CHECK(uintptr_t(b) - uintptr_t(a) == cxl_shm::kSwccSlabBytes);
  }
  Reject<std::invalid_argument>([&] { e.Put("123456789", "bad"); });
  Reject<std::invalid_argument>([&] { e.Put(Key(0), std::string(262073, 'z')); });
  Reject<std::logic_error>([&] { e.Delete(Key(0)); });
  std::string out;
  CX_CHECK(e.Get(Key(0), &out) && out == Key(0));
  CX_CHECK(e.Get(Key(1), &out) && out == Key(1));
  e.Put(Key(0), std::string(262072, 'z'));
  CX_CHECK(e.Get(Key(0), &out) && out == std::string(262072, 'z'));
  CX_CHECK(e.Get(Key(1), &out) && out == Key(1));
  e.Put(Key(0), "");
  CX_CHECK(e.Get(Key(0), &out) && out.empty());
  e.UnregisterWorkerThread();
}

void Fragmented() {
  PoolFile file(16, 1, 2);
  XtraKvEngine<8, ShadowAccessSwccPriv> e(file.config, 64);
  auto &a = XtraTestPeer::memory(e).allocator;
  auto *p = a.Allocate(SW, 8192);
  a.DrainAllCaches();
  CX_CHECK(a.GetFreeMemory(SW) >= cxl_shm::kSwccSlabBytes);
  CX_CHECK(a.GetMaxFreeBlock(SW) < cxl_shm::kSwccSlabBytes);
  e.RegisterWorkerThread(0, 0);
  Reject<std::bad_alloc>([&] { e.Put("k", "v"); });
  std::string out;
  CX_CHECK(!e.Get("k", &out));
  a.Free(SW, p, 8192);
  a.DrainAllCaches();
  e.Put("k", "v");
  CX_CHECK(e.Get("k", &out) && out == "v");
  e.UnregisterWorkerThread();
}

template <class Access>
void Suite() {
  for (size_t slots : {16, 32}) Directory<Access>(slots);
  SuccessorConflict<Access>();
  Concurrent<8, Access>(640);
  Concurrent<16, Access>(640);
  Concurrent<32, Access>(4608);
}

int main() {
  Capabilities();
  BinaryKeys();
  ReopenAndAutoCleanup();
  ScanBoundariesAndConcurrentSplit();
  Capacity();
  Fragmented();
  Epochs();
  Suite<ShadowAccessSwccPriv>();
  Suite<ShadowAccessLocal>();
}
