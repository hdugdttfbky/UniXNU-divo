/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * GMU boot adapter: the only place where gg_gmu_load()/gg_gmu_start() reach
 * real hardware. Included from DivoGPU.cpp after the class definition.
 *
 * The adapter maps the GMU window read/write (Normal NC), translates vendor
 * word offsets, and implements the vendor register preparation and HFI table
 * handoff from divo_gpu_gmu_boot.h. It never releases the CM3 reset, writes
 * TCM outside the state machine, starts HFI without a verified queue table or
 * publishes an accelerator.
 */
#ifndef DIVO_GPU_GMU_IMPL_H
#define DIVO_GPU_GMU_IMPL_H

/* GMU window from the captured DT: 0x03d68000 / 0x37000. Vendor word offsets
 * are relative to 0x03d00000, so the window covers 0x68000..0x9f000. */
enum { GGU_GMU_BASE=0x03d68000, GGU_GMU_BYTES=0x37000,
       GGU_GMU_FIRST=0x68000, GGU_GMU_LAST=0x9f000 };
/* RSCC (rscc window) and GPU PDC (gmu_pdc) are outside the GMU window and are
 * mapped separately for the vendor gen7_load_rsc_ucode/gen7_load_pdc_ucode
 * register sequence. */
enum { GGU_RSCC_BASE=0x03d40000, GGU_RSCC_BYTES=0x10000,
       GGU_PDC_BASE=0x0b280000, GGU_PDC_BYTES=0x10000 };
bool DivoGPU::gmuEnsureAuxWindows()
{
    if(gmuAuxMapped)return true;
    if(!rsccMemory)
        rsccMemory=IOMemoryDescriptor::withPhysicalAddress(GGU_RSCC_BASE,GGU_RSCC_BYTES,
            kIODirectionInOut);
    if(!rsccMemory)return false;
    if(!rsccMap)rsccMap=rsccMemory->map(kIOMapInhibitCache);
    if(!rsccMap)return false;
    if(!pdcMemory)
        pdcMemory=IOMemoryDescriptor::withPhysicalAddress(GGU_PDC_BASE,GGU_PDC_BYTES,
            kIODirectionInOut);
    if(!pdcMemory)return false;
    if(!pdcMap)pdcMap=pdcMemory->map(kIOMapInhibitCache);
    if(!pdcMap)return false;
    gmuAuxMapped=true;
    return true;
}
bool DivoGPU::gmuAuxWrite(unsigned which,uint32_t word,uint32_t value)
{
    if(!gmuEnsureAuxWindows() || gmuFaulted)return false;
    volatile uint32_t *base=which==0?(volatile uint32_t *)rsccMap->getVirtualAddress():
        which==1?(volatile uint32_t *)pdcMap->getVirtualAddress():NULL;
    if(!base || word>0x3fff)return false;
    base[word]=value;
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}
/* Vendor gen7_load_pdc_ucode() and gen7_load_rsc_ucode() (non-gen7.2 branch,
 * SM8650 is gen7-9): handshake the RSC sequencer with the CM3 sleep/wakeup
 * microcode and put the GPU PDC into auto-enable before HFI is brought up. */
int DivoGPU::gmuLoadPdcRsc()
{
    /* Runs inside gmu start: after reset release and before HFI_CTRL_INIT.
     * gmuActive is only set after the whole start succeeds, so gate on the
     * reset release state instead of gmuActive here. */
    if(!gmuState.reset_released || !gmuState.fw_ready || gmuFaulted || !gmuEnsureAuxWindows())return 1;
    /* gen7_load_pdc_ucode: GEN7_PDC_GPU_SEQ_START_ADDR=0x1148, ENABLE_PDC=0x1140 */
    if(!gmuAuxWrite(1,0x1148,0) || !gmuAuxWrite(1,0x1140,0x80000001u))return 2;
    /* gen7_load_rsc_ucode: RSCC registers in vendor word offsets */
    if(!gmuAuxWrite(0,0x00004,1u<<24) ||              /* GPU_RSCC_RSC_STATUS0_DRV0: disable SDE clock gating */
       !gmuAuxWrite(0,0x0000b,1) ||                   /* RSCC_PDC_SLAVE_ID_DRV0 */
       !gmuAuxWrite(0,0x0000e,0) || !gmuAuxWrite(0,0x0000d,0) || /* HIDDEN_TCS_CMD0 data/addr */
       !gmuAuxWrite(0,0x00010,0) || !gmuAuxWrite(0,0x0000f,0) ||
       !gmuAuxWrite(0,0x00012,0x80000000u) || !gmuAuxWrite(0,0x00011,0) ||
       !gmuAuxWrite(0,0x00100,0) ||                   /* RSCC_OVERRIDE_START_ADDR */
       !gmuAuxWrite(0,0x00008,0x4520) ||              /* PDC_SEQ_START_ADDR */
       !gmuAuxWrite(0,0x00009,0x4510) ||              /* PDC_MATCH_VALUE_LO */
       !gmuAuxWrite(0,0x0000a,0x4514)) return 3;      /* PDC_MATCH_VALUE_HI */
    /* RSCC_SEQ_MEM_0_DRV0 = 0x180: RSC sleep/wakeup sequencer uCode */
    static const uint32_t seq[5]={0xeaaae5a0u,0xe1a1ebabu,0xa2e0a581u,0xecac82e2u,0x0020edadu};
    for(unsigned i=0;i<5;++i)
        if(!gmuAuxWrite(0,0x00180+i,seq[i]))return 4;
    IOLog("DIVO GPU GMU: pdc_rsc_loaded=1 rscc_word4=%#x pdc_1140=%#x pdc_1148=%#x\n",
        *(volatile uint32_t *)((uintptr_t)rsccMap->getVirtualAddress()+0x10),
        *(volatile uint32_t *)((uintptr_t)pdcMap->getVirtualAddress()+0x1140*4),
        *(volatile uint32_t *)((uintptr_t)pdcMap->getVirtualAddress()+0x1148*4));
    return 0;
}

bool DivoGPU::gmuEnsureWindow()
{
    if(gmuWindowMapped)return true;
    if(!gmuMemory)
        gmuMemory=IOMemoryDescriptor::withPhysicalAddress(GGU_GMU_BASE,GGU_GMU_BYTES,
            kIODirectionInOut);
    if(!gmuMemory)return false;
    if(!gmuMap)gmuMap=gmuMemory->map(kIOMapInhibitCache);
    if(!gmuMap)return false;
    gmuWindowMapped=true;
    return true;
}
int DivoGPU::gmuReadWord(void *cookie,uint32_t reg,uint32_t *value)
{
    DivoGPU *self=(DivoGPU *)cookie;
    uint64_t offset;
    if(!self || !value)return 1;
    offset=(uint64_t)reg*4u;
    if(offset<GGU_GMU_FIRST || offset+4u>GGU_GMU_LAST)return 1;
    if(!self->gmuEnsureWindow())return 1;
    *value=*(volatile uint32_t *)((uintptr_t)self->gmuMap->getVirtualAddress()+
        (size_t)(offset-GGU_GMU_FIRST));
    return 0;
}
int DivoGPU::gmuWriteWord(void *cookie,uint32_t reg,uint32_t value)
{
    DivoGPU *self=(DivoGPU *)cookie;
    uint64_t offset;
    if(!self)return 1;
    offset=(uint64_t)reg*4u;
    if(offset<GGU_GMU_FIRST || offset+4u>GGU_GMU_LAST)return 1;
    if(!self->gmuEnsureWindow() || self->gmuFaulted)return 1;
    *(volatile uint32_t *)((uintptr_t)self->gmuMap->getVirtualAddress()+
        (size_t)(offset-GGU_GMU_FIRST))=value;
    return 0;
}
int DivoGPU::gmuBarrierFn(void *cookie)
{
    (void)cookie;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
int DivoGPU::gmuWaitFn(void *cookie,unsigned us)
{
    (void)cookie;
    if(!us || us>1000u)return 1;
    IODelay(us);
    return 0;
}
/* The state machine may only touch the GMU when the firmware preparation is
 * complete, this service owns the memory, the window is mapped and SID 5
 * translation is live. No reset or clock mutation happens here. */
int DivoGPU::gmuPreconditions(void *cookie)
{
    DivoGPU *self=(DivoGPU *)cookie;
    if(!self)return 0;
    if(self->mode<3 || self->firmwarePowerState!=GGPH_PREPARED)return 0;
    if(!self->hostPrepared || !self->firmwareVerified)return 0;
    if(!self->gmuEnsureWindow())return 0;
    if(!self->smmuActive || self->gmuFaulted)return 0;
    return 1;
}
/* The ownership proof is the plan rebuilt from the pinned pack: allocation i
 * always belongs to plan entry i, so the GMU IOVA of every non-TCM block must
 * land inside its own reservation and already contain the exact payload. */
int DivoGPU::gmuRamMatches(void *cookie,uint32_t address,const uint8_t *data,size_t bytes)
{
    DivoGPU *self=(DivoGPU *)cookie;
    struct gg_fw_block *blocks;
    struct gg_reservation *plan;
    struct gg_pack pack;
    size_t count=0,reservations=0;
    int matched=0;
    if(!self || !data || !bytes || !self->firmwareMap)return 0;
    blocks=(struct gg_fw_block *)IOMalloc(sizeof(*blocks)*GG_FW_MAX_BLOCKS);
    plan=(struct gg_reservation *)IOMalloc(sizeof(*plan)*GG_FW_MAX_BLOCKS);
    if(blocks && plan &&
       gg_pack_open((const void *)self->firmwareMap->getVirtualAddress(),GG_FIRMWARE_PACK_BYTES,&pack) &&
       gg_fw_plan(pack.asset[0].data,pack.asset[0].size,blocks,GG_FW_MAX_BLOCKS,&count)==GG_FW_OK &&
       gg_memory_plan(blocks,count,plan,GG_FW_MAX_BLOCKS,&reservations)==GG_FW_OK) {
        for(size_t i=0;i<reservations && i<GG_FW_MAX_BLOCKS;i++) {
            const struct gg_reservation *r=&plan[i];
            uint8_t *cpu;
            if(address<r->iova || bytes>r->bytes || address-r->iova>r->bytes-bytes)continue;
            if(!self->allocations[i])break;
            cpu=(uint8_t *)self->allocations[i]->getBytesNoCopy();
            if(!cpu)break;
            matched=memcmp(cpu+(address-r->iova),data,bytes)==0;
            break;
        }
    }
    if(blocks)IOFree(blocks,sizeof(*blocks)*GG_FW_MAX_BLOCKS);
    if(plan)IOFree(plan,sizeof(*plan)*GG_FW_MAX_BLOCKS);
    return matched;
}
struct ggb_config DivoGPU::gmuConfigValues()
{
    struct ggb_config c;
    c.hfi_iova=GGH_IOVA;c.vrb_iova=GGH_VRB_IOVA;
    c.log_iova=GGH_LOG_IOVA;c.log_bytes=GGH_LOG_BYTES;
    /* ADRENO_GMU_REV(ADRENO_REV(7,9,1,0)) for qcom,adreno-gpu-gen7-9-1,
     * written to GENERAL_10 before reset release as the vendor does. */
    c.chip_rev=0x07090100u;
    return c;
}
int DivoGPU::gmuConfigureFn(void *cookie)
{
    DivoGPU *self=(DivoGPU *)cookie;
    struct gg_gmu_ops ops;
    struct ggb_config config;
    if(!self)return GGM_ARGUMENT;
    /* Vendor gen7_gmu_register_config(): clear a GBIF halt possibly left by
     * the reset sequence (kgsl_regwrite(device, GEN7_GBIF_HALT, 0)). A halted
     * GBIF blocks the GMU's AXI/DDR traffic (HFI table reads) even though the
     * CM3 itself boots from TCM and reports FW ready. GEN7_GBIF_HALT is in the
     * GPU register namespace (0x3c45), not the GMU window, so it goes through
     * platformWrite. */
    self->platformWrite(0x3d0f114u,0);
    __asm__ volatile("dsb sy" ::: "memory");
    ops=self->gmuOps();config=self->gmuConfigValues();
    return ggb_configure(&ops,&self->gmuState,&config);
}
int DivoGPU::gmuHfiFn(void *cookie)
{
    DivoGPU *self=(DivoGPU *)cookie;
    struct gg_gmu_ops ops;
    struct ggb_config config;
    if(!self)return GGM_ARGUMENT;
    ops=self->gmuOps();config=self->gmuConfigValues();
    return ggb_prepare_hfi(&ops,&self->gmuState,&config);
}
/* Vendor order: PDC/RSC ucode is loaded after reset release and before HFI_CTRL_INIT.
 * (gen7_gmu_first_boot: gen7_load_pdc_ucode/gen7_load_rsc_ucode -> gen7_gmu_hfi_start) */
int DivoGPU::gmuPdcRscFn(void *cookie)
{
    DivoGPU *self=(DivoGPU *)cookie;
    int e;
    if(!self)return GGM_ARGUMENT;
    e=self->gmuLoadPdcRsc();
    IOLog("DIVO GPU GMU: pdc_rsc stage=pre-hfi result=%d\n",e);
    return e?GGM_PREREQUISITE:GGM_OK;
}
int DivoGPU::gmuHealthyFn(void *cookie)
{
    DivoGPU *self=(DivoGPU *)cookie;
    return self && self->gmuWindowMapped && !self->gmuFaulted ? 1 : 0;
}
struct gg_gmu_ops DivoGPU::gmuOps()
{
    struct gg_gmu_ops ops={this,gmuReadWord,gmuWriteWord,gmuBarrierFn,gmuWaitFn,
        gmuPreconditions,gmuRamMatches,gmuConfigureFn,gmuHfiFn,NULL,gmuHealthyFn,
        divo_gpu_log_event};
    ops.pdc_rsc=gmuPdcRscFn;
    return ops;
}
/* HFI doorbell diagnosis: read HOST2GMU_INTR_SET/CLR/RAW_INFO/EN_0/INFO_0
 * (0x1f994..0x1f99b) and GMU2HOST set/clr/info/mask, then (diagnostic only)
 * enable EN_0 bits 0..3 and ping the doorbell so a following gpu.hfi.query
 * shows whether the GMU now consumes CMDQ. */
int DivoGPU::gmuHfiDoor()
{
    uint32_t v=0xffffffffu;
    gmuReadWord(this,0x1f994,&v); IOLog("DIVO GPU HFI: door set=%#x\n",v);
    gmuReadWord(this,0x1f995,&v); IOLog("DIVO GPU HFI: door clr=%#x\n",v);
    gmuReadWord(this,0x1f996,&v); IOLog("DIVO GPU HFI: door raw=%#x\n",v);
    gmuReadWord(this,0x1f997,&v); IOLog("DIVO GPU HFI: door en0=%#x\n",v);
    gmuReadWord(this,0x1f99b,&v); IOLog("DIVO GPU HFI: door info0=%#x\n",v);
    gmuReadWord(this,0x1f992,&v); IOLog("DIVO GPU HFI: door g2h_info=%#x\n",v);
    gmuReadWord(this,0x1f993,&v); IOLog("DIVO GPU HFI: door g2h_mask=%#x\n",v);
    gmuReadWord(this,0x1f991,&v); IOLog("DIVO GPU HFI: door g2h_clr=%#x\n",v);
    gmuReadWord(this,0x1f990,&v); IOLog("DIVO GPU HFI: door g2h_set=%#x\n",v);
    gmuWriteWord(this,0x1f997,0xffffffffu);
    gmuBarrierFn(this);
    gmuReadWord(this,0x1f997,&v); IOLog("DIVO GPU HFI: door en0_after=%#x\n",v);
    gmuWriteWord(this,0x1f994,1u);
    gmuBarrierFn(this);
    gmuReadWord(this,0x1f996,&v); IOLog("DIVO GPU HFI: door raw_after=%#x\n",v);
    gmuReadWord(this,0x1f99b,&v); IOLog("DIVO GPU HFI: door info0_after=%#x\n",v);
    gmuReadWord(this,0x1f994,&v); IOLog("DIVO GPU HFI: door set_after=%#x\n",v);
    /* Periodic re-ping: leave the doorbell bit set again after the first
     * spurious clear; the GMU samples the level, not just the edge. */
    gmuWriteWord(this,0x1f994,1u);
    gmuBarrierFn(this);
    gmuReadWord(this,0x1f996,&v); IOLog("DIVO GPU HFI: door raw_after2=%#x\n",v);
    gmuReadWord(this,0x1f99b,&v); IOLog("DIVO GPU HFI: door info0_after2=%#x\n",v);
    gmuReadWord(this,0x1f994,&v); IOLog("DIVO GPU HFI: door set_after2=%#x\n",v);
    return 0;
}
void DivoGPU::gmuFwStateDump()
{
    uint32_t v;
    static const uint32_t regs[15]={0x1f8d0,0x1f8ec,0x1f8c3,0x23b0c,0x23b0d,0x23b0e,0x23b0f,0x23b10,0x23b13,0x23b15,0x23b30,0x1f9f0,0x1f8a0,0x1f880,0x1f881};
    IOLog("DIVO GPU GMU FWSTATE: gfx_clk=%#x rpmh_pwr=%#x keepalive=%#x ao_busy=%#x ao_busy2=%#x\n",
        gmuReadWord(this,regs[0],&v)?0:v,gmuReadWord(this,regs[1],&v)?0:v,gmuReadWord(this,regs[2],&v)?0:v,gmuReadWord(this,regs[3],&v)?0:v,gmuReadWord(this,regs[4],&v)?0:v);
    IOLog("DIVO GPU GMU FWSTATE: fence_ctrl=%#x fence_status=%#x rbbm_int=%#x lpac_busy=%#x lm_hshake=%#x\n",
        gmuReadWord(this,regs[7],&v)?0:v,gmuReadWord(this,regs[8],&v)?0:v,gmuReadWord(this,regs[9],&v)?0:v,gmuReadWord(this,regs[10],&v)?0:v,gmuReadWord(this,regs[11],&v)?0:v);
    IOLog("DIVO GPU GMU FWSTATE: perf_en=%#x cx_ao_lo=%#x cx_ao_hi=%#x gbif_halt=%#x gbif_ack=%#x\n",
        gmuReadWord(this,regs[12],&v)?0:v,gmuReadWord(this,regs[13],&v)?0:v,gmuReadWord(this,regs[14],&v)?0:v,platformRead(0x3c45u*4u),platformRead(0x3c46u*4u));
    volatile uint32_t *w=(volatile uint32_t *)allocations[hfiIndex]->getBytesNoCopy();
    IOLog("DIVO GPU GMU FWSTATE: q0_ring=%#x,%#x,%#x,%#x q1_ring=%#x,%#x,%#x,%#x\n",w[848],w[849],w[850],w[851],w[848+1024],w[848+1025],w[848+1026],w[848+1027]);
    IOLog("DIVO GPU GMU FWSTATE: cmdq_rw=%u/%u msgq_rw=%u/%u dbgq_rw=%u/%u\n",w[6+10],w[6+11],w[6+12+10],w[6+12+11],w[6+24+10],w[6+24+11]);
}
void DivoGPU::gmuReport()
{
    IOLog("DIVO GPU GMU: power_prepared=%u smmu_active=%u window=%u loaded=%u started=%u reset_released=%u fw_ready=%u hfi_ready=%u writes=%u phase=%s error=%d quarantine=%u load_calls=%u start_calls=%u\n",
        firmwarePowerState==GGPH_PREPARED,smmuActive,gmuWindowMapped,
        gmuState.loaded,gmuActive,gmuState.reset_released,gmuState.fw_ready,
        gmuState.hfi_ready,gmuState.writes,gg_phase_name(GGD_GMU,gmuState.phase),
        (int)gmuState.error,gmuState.quarantined,gmuLoadCalls,gmuStartCalls);
}
int DivoGPU::gmuDoorCommand()
{
    if(!manualMemoryPinned || !gmuActive || !smmuActive){
        IOLog("DIVO GPU HFI: door rejected reason=not-active pin=%u gmu=%u smmu=%u\n",
            manualMemoryPinned,gmuActive,smmuActive);
        return 1;
    }
    return gmuHfiDoor();
}
int DivoGPU::gmuCommand(unsigned action)
{
    struct gg_gmu_ops ops=gmuOps();
    if(action==0) { gmuReport(); return 0; }
    if(action==1) {
        struct gg_pack pack;struct gg_fw_block *scratch;int result;
        if(!firmwareMap || !firmwareVerified || !hostPrepared) {
            IOLog("DIVO GPU GMU: command=load rejected reason=firmware-or-memory-not-prepared\n");
            return 1;
        }
        if(firmwarePowerState!=GGPH_PREPARED || mode<3) {
            IOLog("DIVO GPU GMU: command=load rejected reason=power-not-prepared prepared=%u mode=%u\n",
                firmwarePowerState==GGPH_PREPARED,mode);
            return 1;
        }
        if(!smmuActive) {
            IOLog("DIVO GPU GMU: command=load rejected reason=smmu-inactive (SID 5 translation is a prerequisite)\n");
            return 1;
        }
        if(!gg_pack_open((const void *)firmwareMap->getVirtualAddress(),GG_FIRMWARE_PACK_BYTES,&pack)) {
            IOLog("DIVO GPU GMU: command=load rejected reason=pack-open\n");
            return 1;
        }
        scratch=(struct gg_fw_block *)IOMalloc(sizeof(*scratch)*64);
        if(!scratch) {
            IOLog("DIVO GPU GMU: command=load rejected reason=scratch-allocation\n");
            return 1;
        }
        result=divo_gpu_gmu_load(&ops,&gmuState,
            (const void *)firmwareMap->getVirtualAddress(),GG_FIRMWARE_PACK_BYTES,
            scratch,64);
        IOFree(scratch,sizeof(*scratch)*64);
        if(result)gmuFaulted=true;
        gmuLoadCalls++;
        gmuReport();
        IOLog("DIVO GPU GMU: command=load result=%d\n",result);
        return result?1:0;
    }
    if(action==2) {
        int result;
        if(!gmuState.loaded || gmuState.quarantined) {
            IOLog("DIVO GPU GMU: command=start rejected reason=not-loaded-or-quarantined loaded=%u quarantine=%u\n",
                gmuState.loaded,gmuState.quarantined);
            return 1;
        }
        result=divo_gpu_gmu_start(&ops,&gmuState);
        gmuStartCalls++;
        if(result)gmuFaulted=true;
        else gmuActive=true;
        gmuReport();
        IOLog("DIVO GPU GMU: command=start result=%d gmu_started=%u acceleration=0\n",
            result,gmuActive);
        return result?1:0;
    }
    return 1;
}
#endif
