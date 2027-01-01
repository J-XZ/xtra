#include <sys/wait.h>

#include "tests/xtra_fixture.h"

using namespace star;
using namespace star::test;

namespace {
struct Channel {
  int send, receive;
  void signal() const { CX_CHECK(write(send, "x", 1) == 1); }
  void wait() const {
    char c;
    CX_CHECK(read(receive, &c, 1) == 1 && c == 'x');
  }
  void barrier() const {
    signal();
    wait();
  }
  ~Channel() {
    close(send);
    close(receive);
  }
};

template <class Access>
void Node(MemoryConfig config, const Channel &sync) {
  const auto id = config.node_id;
  XtraKvEngine<32, Access> e(config, 128);
  cxl_shm::coherence::SetRandomPrefetchForTest(true);
  e.RegisterWorkerThread(id, 0);
  constexpr int n = 768;
  auto put = [&](int i) { e.Put(Key(i, 32), Key(i, 32)); };
  if (!id) {
    for (int i = n - 1; i >= n / 2; --i) put(i);
  }
  sync.barrier();
  if (id) {
    CX_CHECK(Leaves(e).size() > 3);
    for (int i = n / 2 - 1; i >= 0; --i) put(i);
  }
  sync.barrier();
  CX_CHECK(Leaves(e).size() > 10);
  CheckRange(e, n, 32);
  sync.barrier();

  std::string out;
  for (bool hit : {true, false}) {
    const auto key = Key(hit ? 7 : n, 32);
    const std::string changed(128, 'w');
    if (!hit && !id) put(n);
    sync.barrier();
    if (id) {
      Scope scope(fg);
      auto &dir = XtraTestPeer::dir(e);
      auto *p = XtraTestPeer::row(e, key);
      if (hit) CX_CHECK(e.Get(key, &out) && out == key);
      uint64_t old;
      auto index = dir.get_slot_index(dir.get_slot(p, old));
      auto &misses = dir.shadow_dir.counters_[CoordDirThreadId].shadow_invalidations;
      auto before = misses.load();
      sync.signal();
      sync.wait();
      auto result = dir.shadow_dir.ensure_coherent(index, old, p, 136);
      CX_CHECK(result == (hit ? CoherenceResult::kOk : CoherenceResult::kRetry));
      CX_CHECK(misses.load() == before);
      bool restart = false;
      dir.validateVersionOrRestart(p, old, restart);
      CX_CHECK(restart);
      CX_CHECK(e.Get(key, &out) && out == changed);
      e.Put(key, key);
    } else {
      sync.wait();
      e.Put(key, changed);
      sync.signal();
    }
    sync.barrier();
    CX_CHECK(e.Get(key, &out) && out == key);
    sync.barrier();
  }

  Rows rows;
  for (int i = n + id; i < n * 2; i += 2) {
    put(i);
    e.Put(Key(0, 32), std::string(128, char('a' + id)));
    CX_CHECK(e.Get(Key(0, 32), &out));
    CX_CHECK(out == std::string(128, 'a') || out == std::string(128, 'b'));
    if ((i / 2) % 17 == 0) {
      e.Scan(Key(i - 32, 32), "", 32, &rows);
      CX_CHECK(!rows.empty());
      for (size_t j = 0; j < rows.size(); ++j) {
        CX_CHECK(rows[j].first == rows[j].second);
        CX_CHECK(!j || rows[j - 1].first < rows[j].first);
      }
    }
  }
  sync.barrier();
  if (id) put(0);
  sync.barrier();
  CheckRange(e, n * 2, 32);
  CX_CHECK(Leaves(e).size() > 20);
  sync.barrier();
  {
    Scope scope(fg);
    auto &ebr = XtraTestPeer::ebr(e);
    auto &a = XtraTestPeer::memory(e).allocator;
    a.DrainAllCaches();
    sync.barrier();
    if (id) {
      {
        EbrGuard guard(ebr);
        sync.signal();
        sync.wait();
        CX_CHECK(ebr.read_global_epoch() == 1);
      }
      sync.signal();
    } else {
      sync.wait();
      auto free = a.GetFreeMemory(SW);
      {
        EbrGuard guard(ebr);
        for (int i = 0; i < 101; ++i) ebr.add_retired_object(a.Allocate(SW, 4096));
      }
      e.UnregisterWorkerThread();
      e.RegisterWorkerThread(2, 1);
      for (int i = 0; i < 4; ++i) CX_CHECK(e.Get(Key(0, 32), &out));
      a.DrainAllCaches();
      CX_CHECK(a.GetFreeMemory(SW) == free - 101 * 4096);
      sync.signal();
      sync.wait();
      CX_CHECK(e.Get(Key(0, 32), &out));
      a.DrainAllCaches();
      CX_CHECK(a.GetFreeMemory(SW) == free);
    }
  }
  e.UnregisterWorkerThread();
  sync.barrier();
}

template <class Access>
void PersistenceAndResume() {
  using Engine = XtraKvEngine<32, Access>;
  PoolFile file(32, 2, 3, !Access::local);
  int to_child[2], to_parent[2];
  CX_CHECK(!pipe(to_child) && !pipe(to_parent));
  auto pid = fork();
  CX_CHECK(pid >= 0);
  if (!pid) {
    close(to_child[1]);
    close(to_parent[0]);
    Channel sync{to_parent[1], to_child[0]};
    file.config.node_id = 1;
    uint64_t last = 0;
    for (size_t first : {0, 8}) {
      sync.wait();
      {
        Engine e(file.config, 32);
        e.RegisterWorkerThread(1, 0);
        for (size_t i = first; i < first + 8; ++i) e.Put(Key(i, 32), Key(i, 32));
        Scope scope(fg);
        auto &mem = XtraTestPeer::memory(e);
        CX_CHECK(!mem.fresh_init);
        if (!first) last = mem.pointer_to_offset(XtraTestPeer::row(e, Key(7, 32)), 64);
        else CX_CHECK(mem.pointer_to_offset(XtraTestPeer::row(e, Key(8, 32)), 64) == last + 64);
        mem.allocator.DrainAllCaches();
      }
      sync.signal();
    }
    _exit(0);
  }
  close(to_child[0]);
  close(to_parent[1]);
  Channel sync{to_child[1], to_parent[0]};
  Engine e(file.config, 32);
  e.RegisterWorkerThread(0, 0);
  Scope scope(fg);
  auto &a = XtraTestPeer::memory(e).allocator;
  a.DrainAllCaches();
  const auto before = a.GetFreeMemory(SW);
  uint64_t after = 0;
  for (size_t count : {8, 16}) {
    sync.signal();
    sync.wait();
    a.DrainAllCaches();
    if (count == 8) {
      after = a.GetFreeMemory(SW);
      CX_CHECK(after == before - cxl_shm::kSwccSlabBytes);
    } else {
      CX_CHECK(a.GetFreeMemory(SW) == after);
    }
    Rows rows;
    e.Scan("", "", UINT64_MAX, &rows);
    CX_CHECK(rows.size() == count);
    for (size_t i = 0; i < count; ++i) {
      auto key = Key(i, 32);
      std::string out;
      CX_CHECK(e.Get(key, &out) && out == key);
      CX_CHECK(rows[i].first == key && rows[i].second == key);
    }
  }
  int status;
  CX_CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

template <class Access>
void Exercise(size_t slots) {
  PoolFile file(slots, 2, 3, !Access::local);
  int to_child[2], to_parent[2];
  CX_CHECK(!pipe(to_child) && !pipe(to_parent));
  auto pid = fork();
  CX_CHECK(pid >= 0);
  if (!pid) {
    close(to_child[1]);
    close(to_parent[0]);
    file.config.node_id = 1;
    Node<Access>(file.config, {to_parent[1], to_child[0]});
    _exit(0);
  }
  close(to_child[0]);
  close(to_parent[1]);
  Node<Access>(file.config, {to_child[1], to_parent[0]});
  int status;
  CX_CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
}

int main() {
  PersistenceAndResume<ShadowAccessSwccPriv>();
  PersistenceAndResume<ShadowAccessLocal>();
  Exercise<ShadowAccessSwccPriv>(16);
  Exercise<ShadowAccessLocal>(32);
}
