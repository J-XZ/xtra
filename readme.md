# XTRA

XTRA 在 CXL 共享内存上运行 HCC 单键 KV 引擎，支持 Get、Put、Scan 和 8、16、32 B 键。协调目录位于 HWCC，ShadowDir 默认使用每台 VM 私有的 SWCC 区域。

## 初始化与构建

从仓库根目录执行。选择与设备匹配的 [CloudLab](cloudlab/) 或 [本地](local/) 配置，脚本的 `--config` 优先于环境变量。

```bash
fish scripts/restore_thirdparty_deps.fish
export CXLKV_EXPERIMENT_CONFIG_JSONC=cloudlab/c6525_100g/experiment_config_1_numa_functional.jsonc
cmake --preset dev && cmake --build --preset dev
```

[构建预设](CMakePresets.json)包括开发用的 `dev`、性能用的 `bench`、零延迟计数用的 `bench-sim`、采样用的 `bench-prof` 和检查用的 `asan`、`coherence`、`valgrind`。产物位于 `build/<preset>/bin/`。用 `fish clean_all.fish` 清理构建与运行缓存，追加 `--ccache` 清理编译缓存。

## 本地门禁

```bash
bash scripts/run_full_test_flow.sh --fast
bash scripts/run_full_test_flow.sh --only harness-contracts,asan
bash scripts/run_full_test_flow.sh --only latencycheck
```

`--fast` 执行配置校验、开发单测和 SWCC 一致性检查。`--only checker` 运行模拟器自测。

## VM 与回归

先按[基础设施说明](cloudlab/readme.md)准备宿主机依赖、存储和 VM 镜像。在已获准启动的单 NUMA 功能机上执行下列命令。多 NUMA 机按配置隔离 VM 与共享内存，使用默认启动参数。

```bash
fish xz_scripts/init_scripts_env_1_init_vm.fish --allow-shared-vm-numa-overlap
bash scripts/run_full_test_flow.sh
```

无参回归依次运行配置、脚本契约、开发单测、ASan、SWCC 一致性、KV 微基准、延迟哨兵、Trace 和六档 HWCC 矩阵。单项计划用 `--dry-run` 查看，执行时用 `--execute`。外部 Trace 通过 `--skip-ycsb-gen --trace-config PATH` 载入，可用 `--phases` 指定阶段。

```bash
bash scripts/e2e/run_vm_e2e.sh --execute --profile production --suite kv_bench --workload uniform
bash scripts/e2e/run_vm_trace.sh --execute --profile production --workloads a,c,e --load-policy per-workload
bash scripts/e2e/run_hwcc_matrix.sh --execute --profile production
```

每次运行支持 2 至 8 台 VM，每台最多 8 个前台 worker，总计最多 63 个。Delete 和超限组合记为 `NOT_SUPPORT`。默认 `XTRA_SHADOW_DIR_MODE=swcc_priv` 时额外 SWCC 容量为 `VM 数 × (8 × HWCC MiB − 30)` MiB，设为 `local` 时使用本地 DRAM。

## 基线

在同一设备、同一代码版本下采集原生全量负载。复用归档目录可按部署身份续跑，使用 `--only microbench,ycsb,small-hwcc,cacheline` 选择章节。

```bash
bash scripts/e2e/run_baseline_perf.sh --out-dir exp_data/baseline_c6525_100g
```

采集前预检 1024 和 64 MiB 两档 HWCC 并固定相同业务 SWCC 容量。核对归档中的 `baseline_state.json`、`baseline_summary.json` 和 `baseline_summary.md`，按[模板](基线性能/示例.md)更新[本机记录](基线性能/c6525_100g.md)。
