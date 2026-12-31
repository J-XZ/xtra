#include "tools/xtra_runner.h"
#include "cxl_kv_bench/e2e_microbench.h"

int main(int argc, char **argv) {
  auto mode = star::ParseShadowMode(argc, argv);
  auto options = cxl_kv_bench::ParseMicrobenchOptions(argc, argv);
#ifdef XTRA_E2E_CANARY
  if (auto *keys = std::getenv("CXLKV_E2E_LATENCY_CANARY_TOTAL_KEYS"); keys && *keys) {
    options.total_keys = star::Number(keys);
    if (!options.total_keys) throw std::invalid_argument("invalid canary size");
  }
  options.workload = "latency_canary";
  options.canary_mode = true;
#endif
  std::string role = E2E_VM_ROLE == 0 ? "vm0" : "vm1";
  auto config = star::ConfigureRunner(options, E2E_VM_ROLE, role + "_e2e_main");
  options.affinity.worker_name_prefix = role + "_e2e_w";
  options.barrier.base_port = 28898;
  options.workers_per_host = options.affinity.foreground_cores.size();
  if (!star::CheckHosts(config.node_count) ||
      !cxl_kv_bench::CheckMicrobenchCapabilities(options, star::StaticCapabilities())) return 0;
  star::PinMain(options.affinity);
  auto engine = star::OpenEngine(config, options.key_bytes, options.value_bytes, mode);
  if (!cxl_kv_bench::RunMicrobench(*engine, options)) return 0;
  engine.reset();
  auto tag = role + "_e2e_" E2E_SUITE_NAME;
  if (E2E_VM_ROLE) tag += "[node" + std::to_string(config.node_id) + "]";
  std::printf("%s: passed.\n", tag.c_str());
}
