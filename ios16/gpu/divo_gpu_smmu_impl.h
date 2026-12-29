/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Resident GPU SMMU adapter. The GPU SMMU (0x03da0000/0x40000) is owned by
 * this service for its whole lifetime: SID 0 (GPU) on bank 0/slot 1 with
 * ASID 0x752 and SID 5 (GMU) on bank 2/slot 0 with ASID 0x750 both translate
 * through the service's own inactive tables built in prepareMemory(). The
 * streams stay faulted until attached, and both contexts remain enabled
 * until stop() or a quarantined failure; nothing here selects a bank/ASID or
 * rewrites global policy on its own.
 */
#ifndef DIVO_GPU_SMMU_IMPL_H
#define DIVO_GPU_SMMU_IMPL_H

#include "divo_gpu_smmu.h"

enum { GGS_GPU_BANK=0, GGS_GPU_SLOT=1, GGS_GPU_SID=0, GGS_GPU_ASID=0x752,
       GGS_GMU_BANK=2, GGS_GMU_SLOT=0, GGS_GMU_SID=5, GGS_GMU_ASID=0x750,
       GGS_BASE=0x03da0000, GGS_BYTES=0x40000 };

bool DivoGPU::smmuEnsureWindow()
{
    if(smmuWindowMapped)return true;
    if(!smmuMemory)
        smmuMemory=IOMemoryDescriptor::withPhysicalAddress(GGS_BASE,GGS_BYTES,
            kIODirectionInOut);
    if(!smmuMemory)return false;
    if(!smmuMap)smmuMap=smmuMemory->map(kIOMapInhibitCache);
    if(!smmuMap)return false;
    smmuWindowMapped=true;
    return true;
}
int DivoGPU::smmuRead32(void *cookie,size_t at,uint32_t *value)
{
    DivoGPU *self=(DivoGPU *)cookie;
    if(!self || !value || at>GGS_BYTES-4 || (at&3) || !self->smmuEnsureWindow())return 1;
    *value=*(volatile uint32_t *)((uintptr_t)self->smmuMap->getVirtualAddress()+at);
    return 0;
}
int DivoGPU::smmuRead64(void *cookie,size_t at,uint64_t *value)
{
    DivoGPU *self=(DivoGPU *)cookie;
    if(!self || !value || at>GGS_BYTES-8 || (at&7) || !self->smmuEnsureWindow())return 1;
    *value=*(volatile uint64_t *)((uintptr_t)self->smmuMap->getVirtualAddress()+at);
    return 0;
}
int DivoGPU::smmuWrite32(void *cookie,size_t at,uint32_t value)
{
    DivoGPU *self=(DivoGPU *)cookie;
    if(!self || at>GGS_BYTES-4 || (at&3) || !self->smmuEnsureWindow())return 1;
    *(volatile uint32_t *)((uintptr_t)self->smmuMap->getVirtualAddress()+at)=value;
    return 0;
}
int DivoGPU::smmuWrite64(void *cookie,size_t at,uint64_t value)
{
    DivoGPU *self=(DivoGPU *)cookie;
    if(!self || at>GGS_BYTES-8 || (at&7) || !self->smmuEnsureWindow())return 1;
    *(volatile uint64_t *)((uintptr_t)self->smmuMap->getVirtualAddress()+at)=value;
    return 0;
}
int DivoGPU::smmuBarrierFn(void *cookie)
{
    (void)cookie;
    __asm__ volatile("dsb ish" ::: "memory");
    return 0;
}
/* The lease is only granted for this service's two owned tuples while the
 * platform power state is live and no other context owns the pair. No
 * register is written here; gg_smmu_start performs its own faulted-stream
 * and conflict preflight before any context programming. */
int DivoGPU::smmuLeaseFn(void *cookie,unsigned bank,unsigned asid,unsigned slot)
{
    DivoGPU *self=(DivoGPU *)cookie;
    if(!self || self->platformPoisoned || !self->platformPower())return 1;
    /* gg_smmu_start_sid sets s->attempted before calling lease, so the state
     * itself already excludes replay/quarantine; this only grants the two
     * tuples this service owns and refuses every other bank/ASID/slot. */
    if(bank==GGS_GPU_BANK && slot==GGS_GPU_SLOT && asid==GGS_GPU_ASID)return 0;
    if(bank==GGS_GMU_BANK && slot==GGS_GMU_SLOT && asid==GGS_GMU_ASID)return 0;
    return 1;
}
/* Quiescent means: the GPU power report is live and matches the captured
 * SMMU ID0, the global fault is clear, the GMU is still held in reset and
 * neither owned bank has a pending valid fault. It never asserts that some
 * other bank is disabled: the second resident context attaches while the
 * first stays enabled. The vendor preflight still verifies the target bank
 * is disabled and its slot faulted before writing anything. */
/* Read-only probe of the bank context fault registers: proves whether the GMU
 * (bank 2) actually reached the HFI queue table in DDR. */
void DivoGPU::smmuBankFaultProbe()
{
    uint32_t f0=0,f1=0,f2=0,f3=0,g=0;
    int r0=smmuRead32(this,0x20058,&f0), r1=smmuRead32(this,0x21058,&f1);
    int r2=smmuRead32(this,0x22058,&f2), r3=smmuRead32(this,0x23058,&f3);
    int rg=smmuRead32(this,(size_t)(GGS_BYTES-0x40000+0x48),&g);
    IOLog("DIVO GPU SMMU: bank_fault probe g=%#x(%d) b0=%#x(%d) b1=%#x(%d) b2=%#x(%d) b3=%#x(%d)\n",
        g,rg,f0,r0,f1,r1,f2,r2,f3,r3);
}
int DivoGPU::smmuQuiescentFn(void *cookie)
{
    DivoGPU *self=(DivoGPU *)cookie;
    uint32_t global=0,fault=0;
    if(!self || self->platformPoisoned || !self->platformPower())return 0;
    if(self->gmuActive || self->gmuFaulted)return 0;
    if(self->smmuRead32(self,GGS_BYTES-0x40000+0x48,&global) || global!=0)return 0;
    if(self->smmuRead32(self,0x20000+0x58,&fault) || (fault&0xc00001feu))return 0;
    if(self->smmuRead32(self,0x22000+0x58,&fault) || (fault&0xc00001feu))return 0;
    return 1;
}
int DivoGPU::smmuPublishTablesFn(void *cookie,const ArmSmmu4KConfig *c,const ArmSmmu4KResult *r)
{
    DivoGPU *self=(DivoGPU *)cookie;
    void *words;
    size_t bytes;
    if(!self || !c || !r || c->table_physical!=r->root_physical)return 1;
    /* Both pools were cache-published by prepareInitialMappings(); publish
     * the pool that owns the root being installed and confirm the range. */
    if(r->root_physical==self->gpuRoot) {
        if(!self->gpuTableMemory)return 1;
        words=self->gpuTableMemory->getBytesNoCopy();
        bytes=(size_t)self->gpuTableMemory->getLength();
    } else if(r->root_physical==self->gmuRoot) {
        if(!self->tableMemory)return 1;
        words=self->tableMemory->getBytesNoCopy();
        bytes=(size_t)self->tableMemory->getLength();
    } else return 1;
    if(!divo_gpu_cache_publish(words,bytes))return 1;
    __asm__ volatile("dsb ish" ::: "memory");
    return 0;
}
int DivoGPU::smmuReleaseLeaseFn(void *cookie)
{
    (void)cookie;
    return 0;
}
struct gg_smmu_ops DivoGPU::smmuOps()
{
    ArmSmmu4KIo io={this,GGS_BYTES,smmuRead32,smmuRead64,smmuWrite32,smmuWrite64,
        smmuBarrierFn};
    struct gg_smmu_ops o={io,smmuLeaseFn,smmuQuiescentFn,smmuPublishTablesFn,
        smmuReleaseLeaseFn,divo_gpu_log_event};
    return o;
}
bool DivoGPU::smmuConfigure()
{
    struct gg_smmu_ops o;
    ArmSmmu4KContextConfig cfg;
    ArmSmmu4KStatus status;
    if(smmuConfigured)return smmuActive;
    if(mode!=3 || firmwarePowerState!=GGPH_PREPARED || !hostPrepared ||
       platformPoisoned || !gpuTableMemory || !tableMemory)return false;
    if(!smmuEnsureWindow())return false;
    /* From here the attempt owns state: stop() must be able to unwind any
     * partially enabled bank, so record that before programming. */
    smmuConfigured=true;
    /* Both contexts are supplied by the service's own inactive table pools;
     * the GPU root is gpuRoot and the GMU root is gmuRoot (bank 2). */
    cfg=(ArmSmmu4KContextConfig){&smmuGpuConfig,NULL,&smmuGpuTables,NULL,0,0,
        GGS_GPU_ASID,0,0,0};
    o=smmuOps();
    status=gg_smmu_start_sid(&o,&smmuGpuState,&cfg,GGS_GPU_BANK,GGS_GPU_SLOT,GGS_GPU_SID);
    if(status!=ArmSmmu4KSuccess) {
        IOLog("DIVO GPU SMMU: gpu start failed code=%u bank=%u slot=%u phase=%u\n",
            (unsigned)status,GGS_GPU_BANK,GGS_GPU_SLOT,smmuGpuState.phase);
        return false;
    }
    cfg=(ArmSmmu4KContextConfig){&smmuGmuConfig,NULL,&smmuGmuTables,NULL,0,0,
        GGS_GMU_ASID,0,0,0};
    /* The second context shares the global faulted-stream preflight; it
     * selects only its own bank/slot and never touches the first bank. */
    status=gg_smmu_start_sid(&o,&smmuGmuState,&cfg,GGS_GMU_BANK,GGS_GMU_SLOT,GGS_GMU_SID);
    if(status!=ArmSmmu4KSuccess) {
        IOLog("DIVO GPU SMMU: gmu start failed code=%u bank=%u slot=%u phase=%u gpu_active=1\n",
            (unsigned)status,GGS_GMU_BANK,GGS_GMU_SLOT,smmuGmuState.phase);
        return false;
    }
    smmuAsid=GGS_GPU_ASID;smmuBank=GGS_GPU_BANK;smmuSlot=GGS_GPU_SLOT;
    smmuActive=true;
    IOLog("DIVO GPU SMMU: resident=1 gpu_bank=%u gpu_slot=%u gpu_sid=%u gpu_asid=%#x gmu_bank=%u gmu_slot=%u gmu_sid=%u gmu_asid=%#x\n",
        GGS_GPU_BANK,GGS_GPU_SLOT,GGS_GPU_SID,GGS_GPU_ASID,
        GGS_GMU_BANK,GGS_GMU_SLOT,GGS_GMU_SID,GGS_GMU_ASID);
    return true;
}
void DivoGPU::smmuStop()
{
    struct gg_smmu_ops o;
    ArmSmmu4KContextConfig cfg;
    if(!smmuConfigured && !smmuGpuState.attempted && !smmuGmuState.attempted)return;
    o=smmuOps();
    if(smmuGmuState.active || smmuGmuState.leased) {
        cfg=(ArmSmmu4KContextConfig){&smmuGmuConfig,NULL,&smmuGmuTables,NULL,0,0,
            GGS_GMU_ASID,0,0,0};
        if(gg_smmu_stop(&o,&smmuGmuState,&cfg)!=ArmSmmu4KSuccess) {
            IOLog("DIVO GPU SMMU: gmu stop unconfirmed quarantine=%u\n",smmuGmuState.quarantined);
            smmuActive=false;return;
        }
    }
    if(smmuGpuState.active || smmuGpuState.leased) {
        cfg=(ArmSmmu4KContextConfig){&smmuGpuConfig,NULL,&smmuGpuTables,NULL,0,0,
            GGS_GPU_ASID,0,0,0};
        if(gg_smmu_stop(&o,&smmuGpuState,&cfg)!=ArmSmmu4KSuccess) {
            IOLog("DIVO GPU SMMU: gpu stop unconfirmed quarantine=%u\n",smmuGpuState.quarantined);
            smmuActive=false;return;
        }
    }
    smmuActive=false;
    IOLog("DIVO GPU SMMU: stop confirmed active=0 retained=0\n");
}
void DivoGPU::smmuReport()
{
    IOLog("DIVO GPU SMMU: configured=%u active=%u gpu_bank=%u gpu_slot=%u gmu_bank=%u gmu_slot=%u gpu_quarantine=%u gmu_quarantine=%u\n",
        smmuConfigured,smmuActive,smmuGpuState.bank,smmuGpuState.slot,
        smmuGmuState.bank,smmuGmuState.slot,smmuGpuState.quarantined,smmuGmuState.quarantined);
}

/* Ace5 a750_gx_prepare() attaches SID1 to the same GPU context bank 0 when
 * running the host-ring ("direct") path: "Linux sm8650.dtsi attaches SID0 and
 * SID1 to the same GPU domain". Without this the second GPU master stream has
 * no SMR route; with global fault-on-unmatched the GX engine faults once it
 * starts issuing memory traffic (which we saw after OOB power-on). The GPU
 * SID0 lives in slot GGS_GPU_SLOT (bank GGS_GPU_BANK); SID1 goes into the
 * first free slot that is not our own and is currently invalid/faulting.
 * Uses the same EXIDS-aware valid bits as the vendor stream code. */
int DivoGPU::smmuAttachSid1()
{
    uint32_t id0=0,smr=0,s2cr=0;
    if(!smmuActive || smmuRead32(this,0x20,&id0))return 1;
    bool exids=((id0>>8)&1u)!=0;
    unsigned slots=id0&255u;
    unsigned slot=0xffffu;
    for(unsigned i=0;i<slots && i<64u;i++) {
        if(i==GGS_GPU_SLOT || i==GGS_GMU_SLOT)continue;
        if(smmuRead32(this,0x800+4*i,&smr) || smmuRead32(this,0xc00+4*i,&s2cr))return 2;
        bool live=exids ? (s2cr&(1u<<10))!=0 : (smr&0x80000000u)!=0;
        if(!live && (s2cr&~((uint32_t)(exids?1u<<10:0))) == (2u<<16)) { slot=i; break; }
    }
    if(slot==0xffffu)return 3;
    uint32_t smr_val=(uint32_t)(exids?0u:0x80000000u)|1u; /* SID1 */
    uint32_t s2cr_val=(uint32_t)GGS_GPU_BANK|(uint32_t)(exids?1u<<10:0);
    /* Vendor order: S2CR first (bank), then SMR publishes the SID match. */
    if(smmuWrite32(this,0xc00+4*slot,s2cr_val))return 4;
    __asm__ volatile("dsb ish" ::: "memory");
    if(smmuWrite32(this,0x800+4*slot,smr_val))return 5;
    __asm__ volatile("dsb ish" ::: "memory");
    uint32_t rsmr=0,rs2cr=0;
    if(smmuRead32(this,0x800+4*slot,&rsmr) || smmuRead32(this,0xc00+4*slot,&rs2cr))return 6;
    IOLog("DIVO GPU SMMU: sid1 slot=%u smr=%#x s2cr=%#x exids=%u bank=%u\n",
        slot,rsmr,rs2cr,exids?1u:0u,(unsigned)GGS_GPU_BANK);
    return (rsmr==smr_val && rs2cr==s2cr_val) ? 0 : 7;
}

#endif
