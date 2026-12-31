#pragma once

#include <charconv>
#include <cstdlib>

#include "cxl_kv_bench/system_stats.h"
#include "cxl_vm_infra/experiment_config_loader.h"
#include "kv/xtra_kv_engine.h"

namespace star {
inline ShadowMode ParseShadowMode(int &argc, char **argv) {
  const char *env = std::getenv("XTRA_SHADOW_DIR_MODE");
  std::string_view mode = env && *env ? env : "swcc_priv";
  constexpr std::string_view prefix = "--shadow_dir_mode=";
  int dst = 1;
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg.substr(0, prefix.size()) == prefix) mode = arg.substr(prefix.size());
    else argv[dst++] = argv[i];
  }
  argc = dst;
  argv[dst] = nullptr;
  if (mode == "local") return ShadowMode::Local;
  if (mode == "swcc_priv") return ShadowMode::SwccPriv;
  throw std::invalid_argument("invalid shadow_dir_mode");
}

inline bool CheckHosts(size_t count) {
  if (count <= 8) return true;
  std::puts("not support: hosts exceed MaxHosts");
  return false;
}

inline uint64_t Number(std::string_view value) {
  uint64_t n;
  auto end = value.data() + value.size();
  auto parsed = std::from_chars(value.data(), end, n);
  if (parsed.ec != std::errc{} || parsed.ptr != end) throw std::invalid_argument("invalid number");
  return n;
}

inline std::filesystem::path ProjectRoot() {
  auto root = cxlkv_experiment_config::FindProjectRoot();
  if (!root) throw std::runtime_error("cannot locate XTRA root");
  return *root;
}

inline MemoryConfig ConfigureRunner(cxl_kv_bench::RunnerOptions &options, uint32_t role,
                                    const std::string &main_name) {
  rapidjson::Document doc;
  cxlkv_experiment_config::LoadMergedExperimentConfig(ProjectRoot(), &doc);
  const auto &shared = doc["shared_memory"];
  const auto &vm = doc["vm"];
  const auto &guest = doc["guest_cpu"];
  auto bytes = [&](const char *name) { return shared[name].GetUint64() << 20; };
  auto count = vm["count"].GetUint();
  const auto *env = std::getenv("CXLKV_NODE_ID");
  auto id = env && *env ? Number(env) : role;
  if (id >= count) throw std::invalid_argument("CXLKV_NODE_ID out of range");
  auto h = bytes("hwcc_size_mb"), s = bytes("swcc_size_mb"), e = bytes("extra_swcc_size_mb");
  options.memory = {h, s, e};
  options.barrier.node_id = id;
  std::string ip = vm["first_ip"].GetString();
  auto dot = ip.rfind('.');
  if (dot == ip.npos) throw std::invalid_argument("invalid first_ip");
  auto last = Number(ip.substr(dot + 1));
  if (count <= 8) {
    if (!last || last > 255 - count) throw std::invalid_argument("invalid first_ip");
    for (uint32_t i = 0; i < count; ++i)
      options.barrier.node_ips.push_back(ip.substr(0, dot + 1) + std::to_string(last + i));
  }
  auto &affinity = options.affinity;
  for (auto &cpu : guest["foreground"].GetArray()) affinity.foreground_cores.push_back(cpu.GetInt());
  for (auto &cpu : guest["background"].GetArray()) affinity.background_cores.push_back(cpu.GetInt());
  affinity.main_thread_name = main_name;
  affinity.allow_zero_background_threads = true;
  return {shared["device_path"].GetString(), h, s, e, static_cast<uint32_t>(id), count};
}

inline void PinMain(const cxl_kv_bench::ThreadAffinityExpectation &a) {
  cxl_kv_bench::ConfigureCurrentThread(a.main_thread_name,
      a.background_cores.empty() ? -1 : a.background_cores.front());
}
}
