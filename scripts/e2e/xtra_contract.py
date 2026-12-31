import hashlib
import json
import os
import sys
import tempfile
from pathlib import Path

from trace_contract import ecg


def config_sha256(path):
    effective, _ = ecg.load_experiment_config(path)
    content = json.dumps(effective, sort_keys=True, separators=(",", ":")).encode()
    return hashlib.sha256(content).hexdigest()


def extra_swcc_mb(vms, hwcc, mode):
    if mode == "local":
        return 0
    if mode != "swcc_priv" or hwcc < 4:
        raise ValueError("invalid shadow_dir_mode or HWCC capacity")
    return vms * (8 * hwcc - 30)


def derive(path, directory, vms, workers, hwcc, swcc):
    effective, source = ecg.load_experiment_config(path, allow_excess=True)
    overlay = ecg.load_jsonc(source)
    shared = effective["shared_memory"]
    vms = int(vms or effective["vm"]["count"])
    hwcc = int(hwcc or shared["hwcc_size_mb"])
    swcc = int(swcc or shared["swcc_size_mb"])
    mode = os.environ.get("XTRA_SHADOW_DIR_MODE") or "swcc_priv"
    extra = extra_swcc_mb(vms, hwcc, mode)
    sizes = dict(hwcc_size_mb=hwcc, swcc_size_mb=swcc, extra_swcc_size_mb=extra)
    guest = overlay["guest_cpu"]
    workers = int(workers or len(guest["foreground"]))
    if workers > len(guest["foreground"]):
        raise ValueError(f"--workers {workers} exceeds overlay default {len(guest['foreground'])}")
    if (vms == overlay["vm"]["count"] and workers == len(guest["foreground"])
            and all(shared[k] == v for k, v in sizes.items())
            and source.is_relative_to(ecg.project_root())):
        return source
    overlay["vm"]["count"] = vms
    guest["foreground"] = guest["foreground"][:workers]
    overlay["shared_memory"].update(sizes)
    with tempfile.NamedTemporaryFile(mode="w", dir=directory, suffix=".jsonc", delete=False) as f:
        json.dump(overlay, f, indent=2, sort_keys=True)
        f.write("\n")
        return f.name


def slab_estimate(workload, records, fixed_value_size, key_bytes, vm_count, workers_per_vm):
    if min(records, fixed_value_size, vm_count, workers_per_vm) < 1 or key_bytes not in (8, 16, 32):
        raise ValueError("invalid record, key, value or worker count")
    row_bytes = ((8 + fixed_value_size + 63) // 64) * 64
    rows_per_slab = (16 * 1024 * 1024) // row_bytes
    if row_bytes // 64 > 4095:
        raise ValueError("row exceeds 12-bit cache line count")
    data_slabs_mb = ((records // rows_per_slab) + vm_count * workers_per_vm) * 16
    entry_bytes = ((key_bytes + 2 + 7) // 8) * 8 + 8
    fanout = (4096 - 64) // entry_bytes // 2
    pages, level = 0, records
    while True:
        level = (level + fanout - 1) // fanout
        pages += level
        if level == 1:
            break
    index_mb = ((pages + 4095) // 4096) * 16
    update_mb = 64
    if workload in ("trace", "large"):
        update_mb += ((records + 10 * rows_per_slab - 1) // (10 * rows_per_slab)) * 16
    return dict(row_bytes=row_bytes, rows_per_slab=rows_per_slab, data_slabs_mb=data_slabs_mb,
                index_mb=index_mb, update_mb=update_mb, minimum=data_slabs_mb + index_mb + update_mb)


if __name__ == "__main__":
    try:
        if sys.argv[1] == "derive":
            print(derive(*sys.argv[2:]))
        elif sys.argv[1] == "minimum":
            print(slab_estimate(sys.argv[2], *map(int, sys.argv[3:]))["minimum"])
        else:
            raise ValueError("unknown XTRA contract")
    except (ValueError, ecg.ConfigError) as exc:
        sys.exit(str(exc))
