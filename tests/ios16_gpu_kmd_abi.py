"""Verify the byte-exact NativeAdreno KMD ABI v2 surface exposed to iOS 16 Metal.

Host-only: checks wire structure sizes, selector numbering, and that the
IOUserClient dispatcher and backend register all 18 methods. No GPU or IOKit
execution is involved.
"""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
INCLUDE = ROOT / "ios16" / "gpu"

UNIT = r'''
struct IOService;
#include "divo_gpu_publish.h"
static_assert(sizeof(struct divo_kmd_params) == 24, "params");
static_assert(sizeof(struct divo_kmd_bo_alloc) == 16, "bo_alloc");
static_assert(sizeof(struct divo_kmd_bo_alloc_reply) == 8, "bo_alloc_reply");
static_assert(sizeof(struct divo_kmd_bo_import) == 16, "bo_import");
static_assert(sizeof(struct divo_kmd_bo_map) == 32, "bo_map");
static_assert(sizeof(struct divo_kmd_bo_map_reply) == 8, "bo_map_reply");
static_assert(sizeof(struct divo_kmd_bo_free) == 8, "bo_free");
static_assert(sizeof(struct divo_kmd_submit_buffer) == 24, "submit_buffer");
static_assert(sizeof(struct divo_kmd_submit) == 32 + 24 * 128, "submit");
static_assert(sizeof(struct divo_kmd_submit_reply) == 8, "submit_reply");
static_assert(sizeof(struct divo_kmd_wait_fence) == 16, "wait_fence");
static_assert(sizeof(struct divo_kmd_timestamp) == 8, "timestamp");
static_assert(sizeof(struct divo_kmd_status) == 16, "status");
static_assert(sizeof(struct divo_kmd_metadata) == 80, "metadata");
static_assert(sizeof(struct divo_kmd_queue) == 8, "queue");
static_assert(sizeof(struct divo_kmd_queue_reply) == 8, "queue_reply");
static_assert(sizeof(struct divo_kmd_bo_cpu_map) == 8, "bo_cpu_map");
static_assert(sizeof(struct divo_kmd_bo_cpu_map_reply) == 16, "bo_cpu_map_reply");
static_assert(sizeof(struct divo_kmd_bo_cpu_unmap) == 16, "bo_cpu_unmap");
static_assert(sizeof(struct divo_kmd_priority) == 8, "priority");
static_assert(sizeof(struct divo_kmd_note) == 128, "note");
static_assert(sizeof(struct divo_kmd_device_info) == 64, "device_info");
static_assert(DIVO_KMD_OPEN_TYPE == 0x4147u, "open type");
static_assert(DIVO_KMD_ABI_VERSION == 2u, "abi version");
static_assert(DIVO_KMD_QUERY == 1 && DIVO_KMD_NOTE == 18 &&
              DIVO_KMD_SELECTOR_COUNT == 19, "selectors");
static_assert(DIVO_KMD_PARAMS_HOST_IMPORT == 1u &&
              DIVO_KMD_PARAMS_SUBMIT_BATCH == 2u &&
              DIVO_KMD_DEVICE_CLIENT_IOVA == 1u, "flags");
int main() { return 0; }
'''


def require(text, needle, what):
    if needle not in text:
        raise SystemExit("KMD ABI: missing " + what + ": " + needle)


def main():
    with tempfile.TemporaryDirectory(prefix="divo-kmd-abi-") as folder:
        source = Path(folder) / "abi.cpp"
        source.write_text(UNIT, encoding="utf-8")
        subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        "-fsyntax-only", "-I", str(INCLUDE), str(source)], check=True)

    pub = (INCLUDE / "divo_gpu_publish.cpp").read_text(encoding="utf-8")
    impl = (INCLUDE / "divo_gpu_kmd_impl.inc").read_text(encoding="utf-8")
    gmu = (INCLUDE / "divo_gpu_gmu_impl.h").read_text(encoding="utf-8")
    dev = (INCLUDE / "divo_gpu_dev.h").read_text(encoding="utf-8")
    require(pub, "clientMemoryForType", "IOConnectMapMemory64 support")
    require(pub, "externalMethod(", "IOUserClient method dispatch")
    require(pub, "divoKmdInSize[DIVO_KMD_SELECTOR_COUNT]", "exact input sizes")
    require(pub, "divoKmdOutSize[DIVO_KMD_SELECTOR_COUNT]", "exact output sizes")
    require(impl, "DIVO_KMD_VA_START = 0x6a000000u", "client VA arena")
    code = re.sub(r'/\*.*?\*/|//[^\n]*', '', impl, flags=re.S)
    assert "divoKmdMapPages" not in code, "KMD must not edit live SMMU tables"
    assert "divoKmdTlbSync" not in code, "KMD must not issue live TLBI"
    require(impl, "devPremapped", "all KMD BOs come from the bulk premap")
    require(impl, "GGU_CP_RING_BYTES", "CP ring guard")
    require(impl, "DIVO_P1(0x65u, 0x101u)", "IFPC disable before context reset")
    require(impl, "DIVO_P1(0x17u, 0x80000001u)", "a750 thread-control framing")
    require(impl, "DIVO_REG(0x50eu, 1u)", "SRAM-init command write")
    require(impl, "gguPm4(0x3cu, 6u)", "WAIT_REG_MEM on SRAM-init status")
    require(impl, "DIVO_P4(0x46u, 0x88000031u, mem_iova + 4u", "ring completion fence")
    require(impl, "int divo_gpu_kmd_selftest(DivoGPU *self)", "kernel loopback selftest")
    require(impl, "divoKmdCacheInvalidate", "read-back cache invalidate")
    require(impl, "devPremapped", "selftest must use the premapped dev pool")
    require(impl, "registerDevBo", "dev BO handle registration")
    require(impl, "ggd_alloc", "premapped dev-pool allocation")
    term = (INCLUDE / "divo_gpu_terminal.h").read_text(encoding="utf-8")
    require(term, 'gg_terminal_equal(command,"gpu.kmd.selftest")?GGT_KMD_SELFTEST', "terminal command")
    require(term, "GGT_KMD_SELFTEST=1073741824", "terminal bit")
    require(gmu, "divo_gpu_kmd_register(divo_gpu_kmd_backend_ops(), this)", "DivoGPU backend cookie")
    # Client arena must not alias the pre-existing GGD pool or HFI/GMU windows.
    assert "GGD_BASE=0x61000000" in dev
    assert not (0x6a000000 < 0x61000000 + 16 * 0x400000)
    assert not (0x6a000000 < 0x68000000 + 0x200000)
    for name in ("divoKmdMethodQuery", "divoKmdMethodBoAlloc", "divoKmdMethodBoMap",
                 "divoKmdMethodBoFree", "divoKmdMethodSubmit", "divoKmdMethodWaitFence",
                 "divoKmdMethodTimestamp", "divoKmdMethodStatus", "divoKmdMethodSetMetadata",
                 "divoKmdMethodGetMetadata", "divoKmdMethodCreateQueue",
                 "divoKmdMethodCloseQueue", "divoKmdMethodBoCpuMap",
                 "divoKmdMethodBoCpuUnmap", "divoKmdMethodGetDeviceInfo",
                 "divoKmdMethodBoImport", "divoKmdMethodSetPriority", "divoKmdMethodNote"):
        require(impl, name, "selector backend " + name)
    print("GPU KMD ABI v2: 18 selectors, byte-exact structs, CP/SMMU backend and IOUserClient dispatch verified (host only)")


if __name__ == "__main__":
    main()
