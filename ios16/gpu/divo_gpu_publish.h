/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Kernel-side Metal accelerator publication contract for DivoGPU.
 * Byte-exact NativeAdreno KMD ABI v2 (open_type 0x4147, selectors 1..18)
 * used by the iOS 16.7 SnapMetal bundle and snapmetal-probe.
 */
#ifndef DIVO_GPU_PUBLISH_H
#define DIVO_GPU_PUBLISH_H
#include <stdint.h>
#ifdef __cplusplus
class IOService;
extern "C" {
#endif

enum {
    DIVO_KMD_OPEN_TYPE = 0x4147u,
    DIVO_KMD_ABI_VERSION = 2u,
    DIVO_KMD_MAX_SUBMIT_BUFFERS = 128u,
    DIVO_KMD_METADATA_BYTES = 64u,
    DIVO_KMD_NOTE_WORDS = 30u
};
enum {
    DIVO_KMD_QUERY = 1, DIVO_KMD_BO_ALLOC = 2, DIVO_KMD_BO_MAP = 3,
    DIVO_KMD_BO_FREE = 4, DIVO_KMD_SUBMIT = 5, DIVO_KMD_WAIT_FENCE = 6,
    DIVO_KMD_GET_TIMESTAMP = 7, DIVO_KMD_GET_STATUS = 8,
    DIVO_KMD_SET_METADATA = 9, DIVO_KMD_GET_METADATA = 10,
    DIVO_KMD_CREATE_QUEUE = 11, DIVO_KMD_CLOSE_QUEUE = 12,
    DIVO_KMD_BO_CPU_MAP = 13, DIVO_KMD_BO_CPU_UNMAP = 14,
    DIVO_KMD_GET_DEVICE_INFO = 15, DIVO_KMD_BO_IMPORT = 16,
    DIVO_KMD_SET_PRIORITY = 17, DIVO_KMD_NOTE = 18,
    DIVO_KMD_SELECTOR_COUNT = 19
};
enum {
    DIVO_KMD_PARAMS_HOST_IMPORT = 1u,
    DIVO_KMD_PARAMS_SUBMIT_BATCH = 2u,
    DIVO_KMD_PARAMS_MEMORY_PRESSURE = 4u,
    DIVO_KMD_DEVICE_CLIENT_IOVA = 1u,
    DIVO_KMD_DEVICE_CACHED_COHERENT = 2u
};

struct divo_kmd_params { uint32_t abi_version, input_bits, output_bits, flags; uint64_t max_bo_bytes; };
struct divo_kmd_bo_alloc { uint64_t bytes; uint32_t align_log2, contiguous; };
struct divo_kmd_bo_alloc_reply { uint64_t handle; };
struct divo_kmd_bo_import { uint64_t address, bytes; };
struct divo_kmd_bo_map {
    uint64_t handle, iova;
    uint32_t permissions, writeback, shareability, reserved;
};
struct divo_kmd_bo_map_reply { uint64_t iova; };
struct divo_kmd_bo_free { uint64_t handle; };
struct divo_kmd_submit_buffer { uint64_t handle, iova, bytes; };
struct divo_kmd_submit {
    uint32_t buffer_count, reserved;
    uint64_t queue, wait_fence, wait_timeout_ns;
    struct divo_kmd_submit_buffer buffers[DIVO_KMD_MAX_SUBMIT_BUFFERS];
};
struct divo_kmd_submit_reply { uint64_t fence; };
struct divo_kmd_wait_fence { uint64_t fence, timeout_ns; };
struct divo_kmd_timestamp { uint64_t ticks; };
struct divo_kmd_status { uint64_t faults, suspends; };
struct divo_kmd_metadata { uint64_t handle; uint32_t bytes, reserved; char text[DIVO_KMD_METADATA_BYTES]; };
struct divo_kmd_queue { uint64_t queue; };
struct divo_kmd_queue_reply { uint64_t queue; };
struct divo_kmd_bo_cpu_map { uint64_t handle; };
struct divo_kmd_bo_cpu_map_reply { uint32_t token, reserved; uint64_t bytes; };
struct divo_kmd_bo_cpu_unmap { uint64_t handle; uint32_t token, reserved; };
struct divo_kmd_priority { uint32_t foreground, background; };
struct divo_kmd_note { uint32_t kind, count, words[DIVO_KMD_NOTE_WORDS]; };
struct divo_kmd_device_info {
    uint32_t chip_id, gmem_bytes;
    uint64_t gmem_base, uche_trap_base, va_start, va_size;
    uint32_t highest_bank_bit, ubwc_swizzle, macrotile_mode, ubwc_version, flags, reserved;
};

/* The backend is owned by DivoGPU; the IOUserClient shells above it.
 * Each method returns 0 on success, non-zero on failure, and writes exactly
 * *out_size bytes to out when the selector has an output structure. */
typedef int (*divo_kmd_method_fn)(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size);
/* Returns a retained opaque IOMemoryDescriptor* for IOConnectMapMemory64. */
typedef void *(*divo_kmd_cpu_memory_fn)(void *cookie, uint32_t token);

struct divo_gpu_kmd_ops {
    divo_kmd_method_fn method[DIVO_KMD_SELECTOR_COUNT];
    divo_kmd_cpu_memory_fn cpu_memory;
};

IOService *divo_gpu_publish_accelerator(IOService *provider, bool attach);
void divo_gpu_publish_counts(uint32_t *opens, uint32_t *refusals, uint32_t *last_type);
void divo_gpu_kmd_register(const struct divo_gpu_kmd_ops *ops, void *cookie);
const struct divo_gpu_kmd_ops *divo_gpu_kmd_backend_ops(void);

#ifdef __cplusplus
}
#endif
#endif
