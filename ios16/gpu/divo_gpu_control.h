/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef DIVO_GPU_CONTROL_H
#define DIVO_GPU_CONTROL_H
#include "divo_gpu_power_control.h"
#include "divo_gpu_smmu.h"
#include "divo_gpu_gmu.h"
#ifdef __cplusplus
extern "C" {
#endif
int divo_gpu_power_acquire(const struct gg_power_ops *,struct gg_power_state *);
int divo_gpu_power_release(const struct gg_power_ops *,struct gg_power_state *);
ArmSmmu4KStatus divo_gpu_smmu_start(const struct gg_smmu_ops *,struct gg_smmu_state *,const ArmSmmu4KContextConfig *,unsigned,unsigned);
ArmSmmu4KStatus divo_gpu_smmu_stop(const struct gg_smmu_ops *,struct gg_smmu_state *,const ArmSmmu4KContextConfig *);
int divo_gpu_gmu_load(const struct gg_gmu_ops *,struct gg_gmu_state *,const void *,size_t,struct gg_fw_block *,size_t);
int divo_gpu_gmu_start(const struct gg_gmu_ops *,struct gg_gmu_state *);
void divo_gpu_log_event(void *,const struct gg_event *);
#ifdef __cplusplus
}
#endif
#endif
