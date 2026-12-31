#include <sstream>

#include "tools/xtra_runner.h"
#include "cxl_kv_bench/trace_runner.h"

int main(int argc, char **argv) try {
  auto mode = star::ParseShadowMode(argc, argv);
  if (argc != 1) throw std::invalid_argument("unknown trace argument");
  cxl_kv_bench::RunnerOptions options;
  auto config = star::ConfigureRunner(options, 0, "e2e_trace_main");
  if (!star::CheckHosts(config.node_count)) return 0;
  auto node_id = config.node_id;
  options.affinity.worker_name_prefix = "tr_n" + std::to_string(node_id) + "_w";
  const char *path = std::getenv("CXLKV_E2E_TRACE_CONFIG_JSONC");
  auto file = star::ProjectRoot() / (path && *path ? path : "tools/trace_config_example.jsonc");
  rapidjson::Document doc;
  cxlkv_experiment_config::ParseJsoncFile(file, &doc);
  const char *flag = std::getenv("CXLKV_E2E_TRACE_SESSION");
  bool session = flag && std::string_view(flag) == "1";
  std::stringstream single;
  if (!session) {
    const char *phase = std::getenv("CXLKV_E2E_TRACE_PHASE");
    if (!phase && (!doc.HasMember("phase") || !doc["phase"].IsString()))
      throw std::invalid_argument("missing trace phase");
    single << (phase ? phase : doc["phase"].GetString()) << "\t1\tmeasured\n";
  }
  auto available = options.affinity.foreground_cores.size();
  auto phases = cxl_kv_bench::LoadTraceSession(file, session ? std::cin : single,
                                               config.node_count, available);
  if (!cxl_kv_bench::CheckTraceCapabilities(phases, star::StaticCapabilities())) return 0;
  if (doc.HasMember("trace_workers_per_vm") && doc["trace_workers_per_vm"].IsUint64() &&
      doc["trace_workers_per_vm"].GetUint64() > available) {
    throw std::invalid_argument("trace_workers_per_vm exceeds guest_cpu.foreground");
  }
  size_t value_bytes = 0;
  for (const auto &phase : phases) {
    value_bytes = std::max(value_bytes, phase.value_size_bytes);
    for (auto &node : phase.nodes) {
      if (node.trace_workers > available) {
        throw std::invalid_argument("node trace_workers exceeds guest_cpu.foreground");
      }
    }
  }
  size_t key_bytes = doc.HasMember("key_bytes") ? doc["key_bytes"].GetUint64() : 32;
  if (auto *key = std::getenv("CXL_KV_BENCH_KEY_BYTES"); key && *key) key_bytes = star::Number(key);
  options.barrier.base_port = phases.front().phase_barrier_base_port;
  star::PinMain(options.affinity);
  auto engine = star::OpenEngine(config, key_bytes, value_bytes, mode);
  cxl_kv_bench::RunTraceSession(*engine, phases, options);
  return 0;
} catch (const std::exception &e) {
  std::fprintf(stderr, "E2E_TRACE_EXCEPTION: %s\nE2E_TRACE_TERMINATE\n", e.what());
  return 1;
}
