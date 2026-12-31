#include "tests/xtra_fixture.h"

using namespace star;
using namespace star::test;

template <class Access>
void Exercise() {
  PoolFile file(16, 1, 2, !Access::local);
  XtraKvEngine<32, Access> engine(file.config, 128);
  engine.RegisterWorkerThread(0, 0);
  std::string out;
  CX_CHECK(!engine.Get("absent", &out));
  for (int i = 199; i >= 0; --i) {
    auto key = Key(i, 32);
    engine.Put(key, std::string(128, 'x'));
    engine.Put(key, key);
    CX_CHECK(engine.Get(key, &out) && out == key);
  }
  CheckRange(engine, 200, 32);
  CX_CHECK(Leaves(engine).size() >= 3);
  auto &ebr = XtraTestPeer::ebr(engine);
  auto &a = XtraTestPeer::memory(engine).allocator;
  a.DrainAllCaches();
  auto before = a.GetFreeMemory(SW);
  {
    Scope scope(fg);
    EbrGuard guard(ebr);
    for (int i = 0; i < 101; ++i) ebr.add_retired_object(a.Allocate(SW, 4096));
  }
  for (int i = 0; i < 2; ++i) CX_CHECK(engine.Get(Key(i, 32), &out));
  a.DrainAllCaches();
  CX_CHECK(before == a.GetFreeMemory(SW));
  engine.UnregisterWorkerThread();
}

int main(int argc, char **argv) {
  std::string_view mode = argc > 1 ? argv[1] : "both";
  CX_CHECK(mode == "both" || mode == "swcc_priv" || mode == "local");
  if (mode != "local") Exercise<ShadowAccessSwccPriv>();
  if (mode != "swcc_priv") Exercise<ShadowAccessLocal>();
}
