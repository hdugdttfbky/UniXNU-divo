/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Kernel-side Metal accelerator publication contract for DivoGPU.
 */
#ifndef DIVO_GPU_PUBLISH_H
#define DIVO_GPU_PUBLISH_H
#include <stdint.h>
class IOService;
extern "C" IOService *divo_gpu_publish_accelerator(IOService *provider, bool attach);
extern "C" void divo_gpu_publish_counts(uint32_t *opens, uint32_t *refusals, uint32_t *last_type);
#endif
