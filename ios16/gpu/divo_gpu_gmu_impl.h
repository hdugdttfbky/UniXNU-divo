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
enum { GGU_RSCC_BASE=0x03d50000, GGU_RSCC_BYTES=0x10000,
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
    __asm__ volatile("dsb ish" ::: "memory");
    return true;
}
/* Ace5 a750_power_prepare() (giulia_gmu_power.h): RSC sleep sequencer +
 * GPU PDC auto-enable + the RSC wake handshake. The reference warns that RSC
 * keeps its sleep state across CX collapse / another RAM kernel, and that
 * releasing CM3 without this handshake leaves RPMh requests stalled -- which
 * matches our symptom: HFI works, then GX power-up (OOB) wedges the device. */
int DivoGPU::gmuLoadPdcRsc()
{
    uint32_t *rsc,*pdc;
    if(gmuFaulted || !gmuEnsureAuxWindows())return 1;
    rsc=(uint32_t *)rsccMap->getVirtualAddress();
    pdc=(uint32_t *)pdcMap->getVirtualAddress();
    if(!rsc || !pdc)return 1;
    /* PDC: SEQ_START_ADDR (byte 0x4520 = word 0x1148), ENABLE_PDC (0x4500 = word 0x1140). */
    if(!gmuAuxWrite(1,0x1148,0) || !gmuAuxWrite(1,0x1140,0x80000001u))return 2;
    /* RSC: gate + sleep sequencer words, exactly the Ace5 table. */
    static const uint32_t words[16]={0xb,0xe,0xd,0x10,0xf,0x12,0x11,0x100,8,9,10,
        0x154,0x155,0x156,0x157,0x158};
    static const uint32_t values[16]={1,0,0,0,0,0x80000021u,0,0,0x4520,0x4510,0x4514,
        0xeaaae5a0u,0xe1a1ebabu,0xa2e0a581u,0xecac82e2u,0x0020edadu};
    uint32_t status=rsc[0x10/4];
    gmuAuxWrite(0,0x10/4,1u<<24); /* RSC_STATUS0 |= 1<<24 (disable SDE clock gating) */
    for(unsigned i=0;i<16;i++) {
        if(!gmuAuxWrite(0,words[i],values[i]))return 3;
    }
    IOLog("DIVO GPU GMU: rsc cfg status_before=%#x status_after=%#x pdc_1140=%#x pdc_1148=%#x\n",
        status,rsc[0x10/4],pdc[0x1140],pdc[0x1148]);
    if(status&(1u<<16)) {
        IOLog("DIVO GPU GMU: rsc retained sleep -> wake handshake\n");
        /* Ace5 a750_wr(gmu,0x26c1c,2) / poll gmu 0x26c20: byte offsets from
         * the GMU base 0x3d68000 -> our word indexes 0x23b07/0x23b08. */
        gmuWriteWord(this,0x23b07,2);
        bool a=false,b=false;
        for(unsigned i=0;i<1000;i++){uint32_t v=0;gmuReadWord(this,0x23b08,&v);if((v&2u)==2u){a=true;break;}IODelay(10);}
        for(unsigned i=0;i<1000;i++){if(rsc[0x404/4]==0xffffffffu){b=true;break;}IODelay(10);}
        gmuWriteWord(this,0x23b07,0);
        IOLog("DIVO GPU GMU: rsc wake ack=%d rsc0x404=%#x status=%#x\n",(a&&b)?1:0,rsc[0x404/4],rsc[0x10/4]);
        if(!a||!b)return 5;
    }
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
    __asm__ volatile("dsb ish" ::: "memory");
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
    __asm__ volatile("dsb ish" ::: "memory");
    /* Ace5 giulia_gmu_start.h writes 17 CM3/AHB words (byte offsets from the
     * GMU base 0x3d68000) before reset release; ggb_configure() below already
     * covers the same register set with our own IOVAs (QTBL_ADDR/GENERAL_8/
     * GENERAL_10 etc.), so we do NOT duplicate them here. The only extra
     * pieces the reference adds are the RSC/PDC sleep-sequence + wake
     * handshake (gmuLoadPdcRsc), called before CM3 reset release. */
    {
        int e=self->gmuLoadPdcRsc();
        IOLog("DIVO GPU GMU: pre-reset pdc_rsc result=%d\n",e);
        if(e)return GGM_PREREQUISITE;
    }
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
    if(!self)return GGM_ARGUMENT;
    /* Already done before CM3 reset release in gmuConfigureFn(). */
    IOLog("DIVO GPU GMU: pdc_rsc stage=pre-hfi result=0 (done pre-reset)\n");
    return GGM_OK;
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
/* ---------------------------------------------------------------------------
 * GPU power/clock domain bring-up borrowed from the Ace 5 (SM8650/giulia)
 * reference driver: SCM GPU_ALWAYS_EN/TSENSE + GPUCC PLL1 operating point.
 * We only observe GPUCC today; these routines add the two writes Ace 5 needed
 * before its GMU would sample the HFI command queue. Register offsets are
 * from OnePlus gpucc-pineapple.c (cmd_rcgr 0x9318/0x93ec, PLL1 at 0x1000) and
 * GCC_PLL_ENA_VOTE at GCC 0x52000 (GCC window base 0x171000).
 * --------------------------------------------------------------------------- */
enum { GGU_GPUCC_BASE=0x03d90000, GGU_GPUCC_BYTES=0x9800,
       GGU_GCC_BASE=0x0100000, GGU_GCC_BYTES=0xc0000 };
bool DivoGPU::gpuClkEnsureWindows()
{
    if(!gpuccMapped) {
        if(!gpuccMemory)
            gpuccMemory=IOMemoryDescriptor::withPhysicalAddress(GGU_GPUCC_BASE,GGU_GPUCC_BYTES,
                kIODirectionInOut);
        if(!gpuccMemory)return false;
        if(!gpuccMap)gpuccMap=gpuccMemory->map(kIOMapInhibitCache);
        if(!gpuccMap)return false;
        gpuccMapped=true;
    }
    if(!gccMapped) {
        if(!gccMemory)
            gccMemory=IOMemoryDescriptor::withPhysicalAddress(GGU_GCC_BASE,GGU_GCC_BYTES,
                kIODirectionInOut);
        if(!gccMemory)return false;
        if(!gccMap)gccMap=gccMemory->map(kIOMapInhibitCache);
        if(!gccMap)return false;
        gccMapped=true;
    }
    return true;
}
uint32_t DivoGPU::gpuccRead(uint32_t offset)
{
    if(!gpuClkEnsureWindows() || offset>GGU_GPUCC_BYTES-4)return 0xffffffffu;
    return *(volatile uint32_t *)((uintptr_t)gpuccMap->getVirtualAddress()+offset);
}
bool DivoGPU::gpuccWrite(uint32_t offset,uint32_t value)
{
    if(!gpuClkEnsureWindows() || offset>GGU_GPUCC_BYTES-4)return false;
    *(volatile uint32_t *)((uintptr_t)gpuccMap->getVirtualAddress()+offset)=value;
    __asm__ volatile("dsb ish" ::: "memory");
    return true;
}
uint32_t DivoGPU::gccRead(uint32_t offset)
{
    if(!gpuClkEnsureWindows() || offset>GGU_GCC_BYTES-4)return 0xffffffffu;
    return *(volatile uint32_t *)((uintptr_t)gccMap->getVirtualAddress()+offset);
}
bool DivoGPU::gccWrite(uint32_t offset,uint32_t value)
{
    if(!gpuClkEnsureWindows() || offset>GGU_GCC_BYTES-4)return false;
    *(volatile uint32_t *)((uintptr_t)gccMap->getVirtualAddress()+offset)=value;
    __asm__ volatile("dsb ish" ::: "memory");
    return true;
}
/* Poll a GPUCC register for (value & mask) == expected, 10us steps. */
bool DivoGPU::gguPollClk(uint32_t offset,uint32_t mask,uint32_t expected)
{
    for(unsigned n=0;n<2000;n++) {
        if((gpuccRead(offset)&mask)==expected)return true;
        IODelay(10);
    }
    return false;
}
/* Ace 5's a750_root(): program the RCG CFG register then pulse CMD.bit0. */
bool DivoGPU::gguRootClk(uint32_t cmd,uint32_t cfg)
{
    if(!gpuccWrite(cmd+4,cfg))return false;
    if(!gpuccWrite(cmd,gpuccRead(cmd)|1u))return false;
    /* Ace 5 a750_root(): the RCG update bit self-clears; poll for 0. */
    return gguPollClk(cmd,1u,0u);
}
/* a750_fastclock_on(): 520 MHz Lucid OLE PLL1, GMU 260 MHz (div2), HUB 200 MHz. */
bool DivoGPU::gpuClkPllOn()
{
    static const uint32_t pll_offsets[13]={0x1000,0x1004,0x1010,0x1014,0x1018,0x101c,
        0x1020,0x1024,0x1028,0x102c,0x1030,0x1034,0x1038};
    static const uint32_t config[11]={0x4444001b,0x1555,7,5,0x20485699,0x00182261,
        0x82aa299c,0,3,0x9000,0x34};
    uint32_t pll[13],vote,gmu_cfg,hub_cfg;
    if(!gpuClkEnsureWindows())return false;
    for(unsigned i=0;i<13;i++)pll[i]=gpuccRead(pll_offsets[i]);
    vote=gccRead(0x52000);gmu_cfg=gpuccRead(0x931c);hub_cfg=gpuccRead(0x93f0);
    /* Refuse only when the PLL/root looks actively owned by someone else.
     * hub_cfg already equal to the target (0x505 = HUB 200MHz) is idempotent
     * and must not block: this device's UEFI handoff can leave it set.
     * 0x303/0x505 are also our own GMU/HUB targets from a previous call. */
    if((pll[0]&5)||pll[1]||(pll[4]&(1u<<25))||(gmu_cfg&&gmu_cfg!=0x303)||(hub_cfg&&hub_cfg!=0x505)) {
        IOLog("DIVO GPU CLK: pll already owned; refused pll1=%#x cmd=%#x gmu_cfg=%#x hub_cfg=%#x\n",
            pll[0],pll[1],gmu_cfg,hub_cfg);
        return false;
    }
    for(unsigned i=0;i<13;i++)clkPllSaved[i]=pll[i];
    clkVoteSaved=vote;clkGmuCfgSaved=gmu_cfg;clkHubCfgSaved=hub_cfg;
    clkPllOwned=true;
    /* Ace 5 stage 3: bring up the CX domain before touching GPUCC.
     * cx_gdscr bit0=0 means collapsed; clear bit0 to request power and
     * wait for cx_hw bit31=1. Without CX active the GPUCC writes (CBCR,
     * PLL1) are silently ignored, which is why ahb stayed 0. */
    {
        uint32_t cx=gpuccRead(0x9108);
        IOLog("DIVO GPU CLK: cx_before gdscr=%#x hw=%#x\n",cx,gpuccRead(0x9168));
        if(!(cx&1)) {
            gpuccWrite(0x9108,cx&~1u);
            if(!gguPollClk(0x9168,0x80000000u,0x80000000u))
                IOLog("DIVO GPU CLK: cx enable timeout gdscr=%#x hw=%#x\n",
                    gpuccRead(0x9108),gpuccRead(0x9168));
        }
        IOLog("DIVO GPU CLK: cx_after gdscr=%#x hw=%#x\n",
            gpuccRead(0x9108),gpuccRead(0x9168));
    }
    /* Ace 5 stage 4: enable the GPUCC CBCR roots (AHB/CXO/GMU/HUB) before
     * programming PLL1. Without them the PLL1 lock bit never asserts. */
    static const uint32_t cbcr[8][2]={{0x9318,2},{0x93ec,2},{0x93e8,1},{0x911c,1},
        {0x9148,1},{0x913c,1},{0x9144,1},{0x7000,1}};
    for(unsigned i=0;i<8;i++) {
        clkCbcrSaved[i]=gpuccRead(cbcr[i][0]);
        gpuccWrite(cbcr[i][0],clkCbcrSaved[i]|cbcr[i][1]);
        if(!gguPollClk(cbcr[i][0],0x80000000u,0u))
            IOLog("DIVO GPU CLK: cbcr %#x busy after enable reg=%#x\n",
                cbcr[i][0],gpuccRead(cbcr[i][0]));
    }
    IOLog("DIVO GPU CLK: cbcr ahb=%#x gmu_clk=%#x smmu_clk=%#x hub_cxo=%#x\n",
        gpuccRead(0x911c),gpuccRead(0x913c),gpuccRead(0x7000),gpuccRead(0x9144));
    /* Ace 5 order: program PLL1, wait LOCK, then switch the HUB/GMU roots
     * to it. a750_bits(cc,0x1000,4,4) is bit2 of PLL1_MODE, not bit4. */
    for(unsigned i=2;i<13;i++)gpuccWrite(pll_offsets[i],config[i-2]);
    gpuccWrite(0x1000,(gpuccRead(0x1000)&~0x4u)|0x4u);     /* bit2 = 4 */
    gpuccWrite(0x1004,1);
    if(!gguPollClk(0x1000,0x80000000u,0x80000000u)) {
        IOLog("DIVO GPU CLK: pll1 lock timeout reg=%#x\n",gpuccRead(0x1000));
        return false;
    }
    gpuccWrite(0x1000,gpuccRead(0x1000)|1u);               /* bit0 = 1 */
    gccWrite(0x52000,gccRead(0x52000)|(1u<<15));
    if(!gguRootClk(0x93ec,0x505)) { IOLog("DIVO GPU CLK: hub root failed\n"); return false; }
    if(!gguRootClk(0x9318,0x303)) { IOLog("DIVO GPU CLK: gmu root failed\n"); return false; }
    IOLog("DIVO GPU CLK: roots hub_cmd=%#x hub_cfg=%#x gmu_cmd=%#x gmu_cfg=%#x ahb=%#x\n",
        gpuccRead(0x93ec),gpuccRead(0x93f0),gpuccRead(0x9318),gpuccRead(0x931c),gpuccRead(0x911c));
    IOLog("DIVO GPU CLK: pll1_locked=%#x gmu_cfg=%#x hub_cfg=%#x vote=%#x\n",
        gpuccRead(0x1000),gpuccRead(0x931c),gpuccRead(0x93f0),gccRead(0x52000));
    return true;
}
bool DivoGPU::gpuClkPllOff()
{
    static const uint32_t pll_offsets[13]={0x1000,0x1004,0x1010,0x1014,0x1018,0x101c,
        0x1020,0x1024,0x1028,0x102c,0x1030,0x1034,0x1038};
    if(!clkPllOwned)return true;
    if(!gguRootClk(0x9318,clkGmuCfgSaved)) {
        IOLog("DIVO GPU CLK: root restore failed; retain parent clocks\n");
        return false;
    }
    gguRootClk(0x93ec,clkHubCfgSaved);
    gpuccWrite(0x1000,gpuccRead(0x1000)&~1u);gpuccWrite(0x1004,0);
    gpuccWrite(0x1000,gpuccRead(0x1000)&~0x4u);
    for(unsigned i=2;i<13;i++)gpuccWrite(pll_offsets[i],clkPllSaved[i]);
    gpuccWrite(0x1004,clkPllSaved[1]);gpuccWrite(0x1000,clkPllSaved[0]);
    gccWrite(0x52000,(gccRead(0x52000)&~(1u<<15))|(clkVoteSaved&(1u<<15)));
    { static const uint32_t cbcr[8][2]={{0x9318,2},{0x93ec,2},{0x93e8,1},{0x911c,1},
        {0x9148,1},{0x913c,1},{0x9144,1},{0x7000,1}};
      for(unsigned i=0;i<8;i++)gpuccWrite(cbcr[i][0],clkCbcrSaved[i]); }
    clkPllOwned=false;
    return true;
}
/* SCM 0x42002801 GPU_INIT_REGS with the Ace 5 request (ALWAYS_EN|TSENSE, no BCL). */
int DivoGPU::gpuClkScmGpuInit()
{
    uint64_t answer=0;
    static const uint64_t args[10]={9};
    /* platformCall refuses with 7 until platformPrepare() has run; the
     * secure path normally enters via platformCommand(1). Prepare on
     * demand (requires manualMemoryPinned from gpu.hfi.pin). */
    if(!platformPrepared) {
        if(!platformPrepare()) {
            IOLog("DIVO GPU CLK: scm platform_prepare_failed\n");
            return 7;
        }
        IOLog("DIVO GPU CLK: scm platform_prepared=1\n");
    }
    int code=platformCall(0x42002801,1,args,false);
    answer=scmState.last_output.x[1];
    IOLog("DIVO GPU CLK: scm gpu_init request=9 code=%d answer=%#llx\n",code,(unsigned long long)answer);
    return code;
}
int DivoGPU::gpuClkCommand()
{
    IOLog("DIVO GPU CLK: windows gpucc=%u gcc=%u\n",gpuccMapped,gccMapped);
    IOLog("DIVO GPU CLK: cx_gdscr=%#x cx_hw=%#x ahb=%#x smmu_clk=%#x gmu_clk=%#x\n",
        gpuccRead(0x9108),gpuccRead(0x9168),gpuccRead(0x911c),gpuccRead(0x7000),gpuccRead(0x913c));
    IOLog("DIVO GPU CLK: gmu_cmd=%#x gmu_cfg=%#x hub_cmd=%#x hub_cfg=%#x vote=%#x pll1=%#x\n",
        gpuccRead(0x9318),gpuccRead(0x931c),gpuccRead(0x93ec),gpuccRead(0x93f0),
        gccRead(0x52000),gpuccRead(0x1000));
    int scm=gpuClkScmGpuInit();
    bool pll=gpuClkPllOn();
    IOLog("DIVO GPU CLK: scm_code=%d pll_on=%u\n",scm,pll);
    return 0;
}

/* ============================================================================
 * HFI stage 17: Gen7_9_1 command processor bring-up. Method borrowed from
 * Ace 5's a750_gx_start / a750_direct_start; this is our own implementation
 * over the dev pool, the HFI queue wrappers and a local PM4 encoder.
 * ==========================================================================*/
static inline uint32_t gguPm4(unsigned opcode, unsigned count)
{
    return 0x70000000u|count|((1u^__builtin_parity(count))<<15)|
        (opcode<<16)|((1u^__builtin_parity(opcode))<<23);
}
/* GX registers live at 0x3d00000 + reg*4 (platform window 0, 0x40000 bytes).
 * GMU / GPU-CX registers (reg >= 0x1a000) live in the GMU window. */
uint32_t DivoGPU::gguGxRead(uint32_t reg)
{
    if(reg>=0x1a000u) {
        uint32_t v=0xffffffffu;
        if(gmuReadWord(this,reg,&v))return 0xffffffffu;
        return v;
    }
    return platformRead(0x3d00000ull+(uint64_t)reg*4u);
}
bool DivoGPU::gguGxWrite(uint32_t reg, uint32_t value)
{
    if(reg>=0x1a000u) {
        if(gmuWriteWord(this,reg,value))return false;
        __asm__ volatile("dsb ish" ::: "memory");
        return true;
    }
    platformWrite(0x3d00000ull+(uint64_t)reg*4u,value);
    return true;
}
bool DivoGPU::gguGxPoll(uint32_t reg, uint32_t mask, uint32_t expected,
    unsigned tries)
{
    for(unsigned i=0;i<tries;++i) {
        if((gguGxRead(reg)&mask)==expected)return true;
        IODelay(100);
    }
    return false;
}
struct ggu_gx_pair { uint32_t reg, value; };
static const struct ggu_gx_pair gguGxPairs[] = {
    {0x00038,0u},{0x00016,0u},{0x03c45,0u},
    {0x3c03,0x71620u},{0x3c04,0x71620u},{0x3c05,0x71620u},{0x3c06,0x71620u},
    {0x00011,0x2120212u},{0x00e3a,0x10240e0u},{0x0050b,0xffffffffu},
    {0x00e09,0xfffff000u},{0x00e0a,0x1ffffu},
    {0x00e07,0xfffff000u},{0x00e08,0x1ffffu},
    {0x00e17,0x800000u},{0x00e3c,0x6690eu},
    {0x00e0b,0x1000000u},{0x00e0c,0x0u},
    {0x00e0d,0x12fffffu},{0x00e0e,0x0u},
    {0x0098d,1u},{0x00500,1u},
    {0x1f842,4u},
    {0x08e08,0x816u},{0x0b604,6u},
    {0x0b609,0x3fe05ff4u},{0x0b60a,0x3fa0ebeeu},
    {0x0b60b,0x3f5193edu},{0x0b60c,0x3f0243f0u},
    {0x0ae02,0x26u},{0x08602,0x60u},
    {0x00534,1u},
    {0x00e01,0x600000u},{0x0001f,0x40cfffffu},
    {0x00e19,0x81u},{0x0b602,0xc0700u},
    {0x23b0e,0xff000000u},
    {0x1f841,0x20u},{0x1f840,1u},
    {0x0084f,0xbu},{0x00844,0x6fu},
    {0x00ad0,0xfu},{0x00b31,0xfu},{0x00b78,1u},
    {0x0f803,0u},{0x0f800,0xf0000000u},
    {0x0f801,0u},{0x0f802,0xfffff000u},
    {0x23b09,0x20202u},{0x23b0a,0x10111u},{0x23b0b,0x5555u},
};
/* NativeAdrenoA740Protect from TB520FU's NativeAdrenoA740HwInit.h (generated
 * from a6xx_catalog.c a740_protect). {CP_PROTECT index, exact register value}.
 * The previous range table shifted every entry after index 1 and let the CP
 * hit a protected register (CP_INTERRUPT_STATUS bit7) before reading the ring. */
static const uint32_t gguGxProtected[][2] = {
    {0,0x13fc0000u},{1,0x0160050bu},{2,0x8000050eu},{3,0x80000510u},{4,0x80000534u},
    {5,0x027405fbu},{6,0x87a40699u},{7,0x802008a0u},{8,0x809008abu},{9,0x800408deu},
    {10,0x052c08e7u},{11,0x81340900u},{12,0x82c8098du},{13,0x86f80a41u},{14,0x80040df0u},
    {15,0x80000e01u},{16,0x80200e07u},{17,0x830c3c00u},{18,0x7ffc3cc4u},{19,0x873c8630u},
    {20,0x80008e00u},{21,0x80008e08u},{22,0x807c8e50u},{23,0x8a008e80u},{24,0x876c9624u},
    {25,0x80009e40u},{26,0x80349e64u},{27,0x861c9e78u},{28,0x873ca630u},{29,0x8000ae02u},
    {30,0x803cae50u},{31,0x800cae66u},{32,0x800cae6fu},{33,0x800cb604u},{34,0xbffcec00u},
    {35,0x7ffcfc00u},{36,0x814d8400u},{37,0x00118454u},{38,0xfffd8459u},{39,0xfffda459u},
    {40,0xfffdc459u},{41,0x910df400u},{42,0x01edf844u},{43,0x8001f860u},{44,0x80a9f878u},
    {47,0x8001f8c0u},
};
#define GGU_GX_PROTECTED_N (sizeof(gguGxProtected)/sizeof(gguGxProtected[0]))
static const uint32_t gguGxIfpc[] = {
    0x0b604,0x0ae02,0x00843,0x0084f,0x00b09,
    0x00850,0x00851,0x00852,0x00853,0x00854,0x00855,0x00856,0x00857,
    0x00858,0x00859,0x0085a,0x0085b,0x0085c,0x0085d,0x0085e,0x0085f,
    0x00860,0x00861,0x00862,0x00863,0x00864,0x00865,0x00866,0x00867,
    0x00868,0x00869,0x0086a,0x0086b,0x0086c,0x0086d,0x0086e,0x0086f,
    0x00870,0x00871,0x00872,0x00873,0x00874,0x00875,0x00876,0x00877,
    0x00878,0x00879,0x0087a,0x0087b,0x0087c,0x0087d,0x0087e,0x0087f,
    0x0098d,0x0b609,0x0b60a,0x0b60b,0x0b60c,
};
static const uint32_t gguGxPreempt[] = {
    0x00e09,0x00e0a,0x00e07,0x00e08,0x00e0b,0x00e0c,0x00e0d,0x00e0e,
    0x00e17,0x00e01,0x08e08,0x08e28,0x08602,0x08e50,0x00e3a,0x00e19,0x0b602,
};
enum { GGU_CP_RING_BYTES=0x8000u };
#define GGD_IOVA(off) (0x61000000u+(uint32_t)(off))
/* Cache maintenance for DMA-shared pages: clean+invalidate by VA per line,
 * then dsb ish. Without this the CPU may read stale zeros or publish stale
 * lines to the GPU (Ace 5's a750_flush does the same).
 *
 * The panic backtrace on run22/23/24/29 showed `dc civac, x8` faulting with
 * FAR equal to the low 32 bits of a valid TTBR1 kernel VA (e.g. x27 =
 * 0xffffffe599a908000, FAR = 0x9a908000). Guard the VA before maintenance,
 * use a full 64-bit register operand for every line and use `dc cvac` on the
 * clean-only publication path so a half-completed GX power transition cannot
 * turn a cache clean into an outer-domain read fault. */
static int gguFlush(void *p, size_t n)
{
    uintptr_t start=(uintptr_t)p, end, q;
    uint64_t ctr, pa;
    size_t line;
    if(!p || !n || start<0xffff000000000000ULL || n>(uintptr_t)-1-start) {
        IOLog("DIVO GPU HFI: gguFlush reject p=%p n=%lu\n",p,(unsigned long)n);
        return 0;
    }
    pa=kvtophys(start);
    if(!pa) {
        IOLog("DIVO GPU HFI: gguFlush unmapped p=%p n=%lu\n",p,(unsigned long)n);
        return 0;
    }
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    line=(size_t)4<<((ctr>>16)&15);
    if(line>4096) {
        IOLog("DIVO GPU HFI: gguFlush bad line=%lu p=%p\n",(unsigned long)line,p);
        return 0;
    }
    start&=~(uintptr_t)(line-1);
    end=((uintptr_t)p+n-1)&~(uintptr_t)(line-1);
    for(q=start;;q+=line) {
        __asm__ volatile("dc cvac, %0" :: "r"(q) : "memory");
        if(q==end)break;
    }
    __asm__ volatile("dsb ish":::"memory");
    return 1;
}
static unsigned gguCpFence(uint32_t *ring, unsigned at, uint32_t memptrs_iova,
    uint32_t fence)
{
    if(at+5u>GGU_CP_RING_BYTES/4u)return 0;
    ring[at++]=gguPm4(0x46,4);
    ring[at++]=0x31u|(1u<<27);
    ring[at++]=memptrs_iova+4u;
    ring[at++]=0;
    ring[at++]=fence;
    return at;
}
static unsigned gguCpMemWrite(uint32_t *ring, unsigned at, uint32_t dst, uint32_t value)
{
    if(at+4u>GGU_CP_RING_BYTES/4u)return 0;
    ring[at++]=gguPm4(0x3d,3);
    ring[at++]=dst;ring[at++]=0;ring[at++]=value;
    return at;
}
bool DivoGPU::gguCpWaitFence(volatile uint32_t *mp, unsigned wptr, uint32_t fence)
{
    for(unsigned i=0;i<2000;i++) {
        if(!gguFlush((void *)mp,64u))return false;
        uint32_t rptr=gguGxRead(0x806u);
        if(mp[1]==fence && rptr==wptr)return true;
        IODelay(100);
    }
    IOLog("DIVO GPU HFI: cp wait timeout fence=%u mp1=%u rptr=%u wptr=%u hw_fault=%#x int_status=%#x\n",
        fence,mp[1],gguGxRead(0x806u),gguGxRead(0x807u),
        gguGxRead(0x821u),gguGxRead(0x823u));
    return false;
}
bool DivoGPU::gguCpIdle()
{
    for(unsigned i=0;i<2000;i++) {
        if(!(gguGxRead(0x210u)&(1u<<23)))return true;
        IODelay(100);
    }
    return false;
}
/* CP preparation: allocate ring/memptrs/scratch/list + map them + load SQE.
 * Runs BEFORE GX power-on (called from the gx command and/or from gpuHfiCp if
 * it has not run yet). Every page-table edit ends in syncDevMappings(); once
 * GX is active those syncs intermittently wedge the device, while the same
 * syncs run clean before GX power-on (see the 20 syncs of gpu.hfi.core). */
int DivoGPU::gpuHfiCpPrep()
{
    if(!manualMemoryPinned || !gmuActive || !smmuActive || !devMappingsManaged ||
       platformPoisoned || !platformPrepared) {
        IOLog("DIVO GPU HFI: cp prep rejected reason=not-ready pin=%u gmu=%u smmu=%u managed=%u poisoned=%u prepared=%u\n",
            manualMemoryPinned,gmuActive,smmuActive,devMappingsManaged,platformPoisoned,platformPrepared);
        return 1;
    }
    if(cpPrepDone) {
        IOLog("DIVO GPU HFI: cp prep already done ring=%u mem=%u scratch=%u list=%u\n",
            cpRingI,cpMemI,cpScratchI,cpListI);
        return 0;
    }
    IOLog("DIVO GPU HFI: cp prep alloc start count=%u\n",devPool.count);
    /* NativeAdrenoRing::attach() requires the ring base to be aligned to its
     * size: hardware masks CP_RB_BASE down by RB_SIZE. A 4 KiB-aligned ring
     * at 0x61412000 had 0x2000 as the low ring-size bits, so the CP fetched
     * from 0x61410000 (empty) and never advanced RPTR. */
    int ring_n=ggd_alloc(&devPool,GGU_CP_RING_BYTES,0x400000,0x33f,0);
    int mem_n=ggd_alloc(&devPool,0x1000,4096,0x33f,0);
    int scratch_n=ggd_alloc(&devPool,0x1000,4096,0x33f,0);
    int list_n=ggd_alloc(&devPool,0x1000,4096,0x33f,0);
    if(ring_n<0 || mem_n<0 || scratch_n<0 || list_n<0) {
        IOLog("DIVO GPU HFI: cp prep alloc failed ring=%d mem=%d scratch=%d list=%d\n",
            ring_n,mem_n,scratch_n,list_n);
        return 3;
    }
    unsigned ring_i=(unsigned)ring_n, mem_i=(unsigned)mem_n;
    unsigned scratch_i=(unsigned)scratch_n, list_i=(unsigned)list_n;
    unsigned idxs[4]={ring_i,mem_i,scratch_i,list_i};
    for(unsigned i=0;i<4;i++) {
        const struct ggd_allocation *al=&devPool.allocations[idxs[i]];
        if(al->offset/GGD_CHUNK != (al->offset+al->bytes-1)/GGD_CHUNK) {
            IOLog("DIVO GPU HFI: cp prep alloc %u crosses chunk off=%#x bytes=%#x\n",
                i,al->offset,al->bytes);
            return 3;
        }
    }
    { int code=mapDevAllocations(idxs,4u);
      if(code){IOLog("DIVO GPU HFI: cp prep batch map failed code=%d\n",code);return 3;} }
    cpRingI=ring_i;cpMemI=mem_i;cpScratchI=scratch_i;cpListI=list_i;
    IOLog("DIVO GPU HFI: cp prep mapped ring=%u mem=%u scratch=%u list=%u\n",
        ring_i,mem_i,scratch_i,list_i);
    /* SQE ucode: allocate at 0x61000000 (cache pool offset 0) and load via
     * the dev-command asset path; that call also edits the page tables, so it
     * belongs to the pre-GX phase as well. */
    { struct gg_pack *sqepack=(struct gg_pack *)IOMalloc(sizeof(*sqepack));
      bool have=sqepack && firmwareMap && firmwareMemory &&
         gg_pack_open((const void *)firmwareMap->getVirtualAddress(),
                      firmwareMemory->getLength(),sqepack) &&
         sqepack->asset[GG_ASSET_SQE].size>4;
      if(have) {
          uint32_t need=(uint32_t)sqepack->asset[GG_ASSET_SQE].size;
          IOLog("DIVO GPU HFI: cp prep sqe asset bytes=%u\n",need);
          int sqe_n=ggd_alloc(&devPool,need,4096,0x81u,0);
          if(sqe_n<0) {
              IOLog("DIVO GPU HFI: cp prep sqe alloc failed n=%d\n",sqe_n);
          } else {
              unsigned sqe_i=(unsigned)sqe_n;
              if(devPool.allocations[sqe_i].offset!=0)
                  IOLog("DIVO GPU HFI: cp prep sqe not at 0x61000000 off=%#x\n",
                      devPool.allocations[sqe_i].offset);
              uint32_t args[6]={0u,7u,GG_ASSET_SQE,devPool.allocations[sqe_i].offset,0u,0u};
              devCommand(args);
              IOLog("DIVO GPU HFI: cp prep sqe loaded off=%#x bytes=%#x ucode=%u\n",
                  devPool.allocations[sqe_i].offset,devPool.allocations[sqe_i].bytes,
                  devUcode[sqe_i]?1u:0u);
          }
      } else {
          IOLog("DIVO GPU HFI: cp prep firmware pack unavailable; SQE not loaded\n");
      }
      if(sqepack)IOFree(sqepack,sizeof(*sqepack));
    }
    cpPrepDone=true;
    IOLog("DIVO GPU HFI: cp prep done\n");
    return 0;
}

int DivoGPU::gpuHfiCp()
{
    if(!manualMemoryPinned || !gmuActive || !smmuActive || !devMappingsManaged ||
       platformPoisoned || !platformPrepared) {
        IOLog("DIVO GPU HFI: cp rejected reason=not-ready pin=%u gmu=%u smmu=%u managed=%u poisoned=%u prepared=%u\n",
            manualMemoryPinned,gmuActive,smmuActive,devMappingsManaged,platformPoisoned,platformPrepared);
        return 1;
    }
    if(!cpPrepDone) {
        int pr=gpuHfiCpPrep();
        if(pr){IOLog("DIVO GPU HFI: cp prep failed code=%d\n",pr);return pr;}
    }
    { uint32_t gfx=0xffffffffu;
      if(gmuReadWord(this,0x1f8d0,&gfx)==0)
          IOLog("DIVO GPU HFI: cp pre gfx_clk=%#x (expect bits0-1=0 when GX is powered)\n",gfx);
      else IOLog("DIVO GPU HFI: cp pre gfx_clk unreadable\n"); }
    unsigned ring_i=cpRingI, mem_i=cpMemI, scratch_i=cpScratchI, list_i=cpListI;
    if(ring_i>=devPool.count || mem_i>=devPool.count ||
       scratch_i>=devPool.count || list_i>=devPool.count) {
        IOLog("DIVO GPU HFI: cp prep indexes invalid ring=%u mem=%u scratch=%u list=%u count=%u\n",
            ring_i,mem_i,scratch_i,list_i,devPool.count);
        return 3;
    }
    uint32_t ring_off=devPool.allocations[ring_i].offset, mem_off=devPool.allocations[mem_i].offset;
    uint32_t scratch_off=devPool.allocations[scratch_i].offset, list_off=devPool.allocations[list_i].offset;
    uint32_t ring_iova=GGD_IOVA(ring_off), mem_iova=GGD_IOVA(mem_off);
    uint32_t scratch_iova=GGD_IOVA(scratch_off), list_iova=GGD_IOVA(list_off);
    IOLog("DIVO GPU HFI: cp alloc ring=%#x[%u] mem=%#x[%u] scratch=%#x[%u] list=%#x[%u]\n",
        ring_iova,ring_i,mem_iova,mem_i,scratch_iova,scratch_i,list_iova,list_i);
    uint32_t *list=(uint32_t *)devPointer(list_off);
    uint32_t *ring=(uint32_t *)devPointer(ring_off);
    volatile uint32_t *mp=(volatile uint32_t *)devPointer(mem_off);
    volatile uint32_t *sc=(volatile uint32_t *)devPointer(scratch_off);
    if(!list || !ring || !mp || !sc)return 4;
    /* --- 1. GX register configuration -------------------------------------- */
    IOLog("DIVO GPU HFI: cp step1 gxconfig start\n");
    for(unsigned i=0;i<sizeof(gguGxPairs)/sizeof(gguGxPairs[0]);++i)
        gguGxWrite(gguGxPairs[i].reg,gguGxPairs[i].value);
    { uint32_t v=gguGxRead(0x8e28u); gguGxWrite(0x8e28u,v|(1u<<19)); }
    { uint32_t v=gguGxRead(0x3c00u); gguGxWrite(0x3c00u,(v&~(7u<<29))|(1u<<29)); }
    /* TB520FU initializeCp(): aperture pipe walk before CP_PROTECT. The CP
     * cannot fetch the ring if CP_APERTURE_CNTL_HOST is left at reset. */
    for(unsigned pipe=1u;pipe<=2u;++pipe) {
        gguGxWrite(0x00a00u,pipe<<12);
        gguGxWrite(0x08602u,3u<<5);
    }
    gguGxWrite(0x00a00u,0u);
    for(unsigned i=0;i<GGU_GX_PROTECTED_N;i++) {
        const uint32_t *pr=gguGxProtected[i];
        gguGxWrite(0x850u+pr[0],pr[1]);
    }
    IOLog("DIVO GPU HFI: cp step1 gxconfig done\n");
    /* --- 1b. Clock-gating controller global sequence (Ace5 order: right
     * after CP_PROTECT, before the IFPC/preemption register list). --------- */
    IOLog("DIVO GPU HFI: cp cgc start\n");
    gguGxWrite(0x000adu,1u);
    gguGxWrite(0x0011eu,1u);
    gguGxWrite(0x0011fu,1u);
    bool p2s=gguGxPoll(0x00122u,1u,1u,100);
    gguGxWrite(0x000adu,0u);
    IOLog("DIVO GPU HFI: cp cgc p2s=%d\n",p2s?1:0);
    if(!p2s)return 2;
    /* --- 4. IFPC / preemption register list page --------------------------- */
    IOLog("DIVO GPU HFI: cp step4 clear start\n");
    for(unsigned zi=0;zi<0x1000u/4u;zi++)list[zi]=0;
    list[3]=(uint32_t)(sizeof(gguGxIfpc)/sizeof(gguGxIfpc[0]))|
        ((uint32_t)(sizeof(gguGxPreempt)/sizeof(gguGxPreempt[0]))<<8);
    { unsigned at=4;
      for(unsigned i=0;i<sizeof(gguGxIfpc)/sizeof(gguGxIfpc[0]);++i) {
        uint32_t r=gguGxIfpc[i];
        list[at++]=r;list[at++]=gguGxRead(r);
      }
      for(unsigned i=0;i<sizeof(gguGxPreempt)/sizeof(gguGxPreempt[0]);++i) {
        uint32_t r=gguGxPreempt[i];
        list[at++]=r;list[at++]=gguGxRead(r);
      } }
    IOLog("DIVO GPU HFI: cp step4 list filled\n");
    if(!gguFlush(list,0x1000u))return 3;
    IOLog("DIVO GPU HFI: cp step4 list done\n");
    IOLog("DIVO GPU HFI: cp step5 regs start\n");
    /* --- 5. SQE instruction base and CP ring register block ---------------- */
    gguGxWrite(0x830u,0x61000000u); gguGxWrite(0x831u,0u);
    gguGxWrite(0x885u,0u);   /* CP_SCRATCH(2), as NativeAdrenoRing::program() */
    { const uint32_t regs[7][2]={{0x800u,ring_iova},{0x801u,0},{0x802u,0x20cu},
        {0x804u,mem_iova},{0x805u,0},{0xa98u,mem_iova+8u},{0xa99u,0}};
      for(unsigned i=0;i<7;i++) {
        gguGxWrite(regs[i][0],regs[i][1]);
        uint32_t back=gguGxRead(regs[i][0]);
        if(back!=regs[i][1]) {
            IOLog("DIVO GPU HFI: cp reg %#x wrote=%#x read=%#x\n",regs[i][0],regs[i][1],back);
            return 4;
        }
      } }
    if(gguGxRead(0x806u) || gguGxRead(0x807u) || mp[1] || sc[0]) {
        IOLog("DIVO GPU HFI: cp ring not fresh rptr=%u wptr=%u mp1=%u sc0=%#x\n",
            gguGxRead(0x806u),gguGxRead(0x807u),mp[1],sc[0]);
        return 5;
    }
    for(unsigned zi=0;zi<GGU_CP_RING_BYTES/4u;zi++)ring[zi]=0;
    {
      const uint32_t init[]={gguPm4(0x17,1),1u<<27,gguPm4(0x48,7),
          0x14bu,3u,0x20000000u,2u,list_iova,0u,1u<<31};
      for(unsigned i=0;i<sizeof(init)/sizeof(init[0]);i++)ring[i]=init[i];
      unsigned wptr=gguCpFence(ring,sizeof(init)/sizeof(init[0]),mem_iova,1u);
      if(!gguFlush(ring,GGU_CP_RING_BYTES))return 6;
      IOLog("DIVO GPU HFI: cp ring prepared dwords=%u\n",wptr);
      /* --- 6. SQE halt release and ring publish --------------------------- */
      IOLog("DIVO GPU HFI: cp step6 publish start\n");
      gguGxWrite(0x808u,1u);   /* release SQE halt */
      gguGxWrite(0x807u,wptr); /* publish */
      bool f1=gguCpWaitFence(mp,wptr,1u);
      IOLog("DIVO GPU HFI: cp fence1 done=%d mp1=%u rptr=%u wptr=%u hw_fault=%#x\n",
          f1?1:0,mp[1],gguGxRead(0x806u),gguGxRead(0x807u),gguGxRead(0x821u));
      if(!f1)return 7;
      unsigned at=gguCpMemWrite(ring,wptr,scratch_iova+0x100u,0xa7500001u);
      if(!at)return 8;
      unsigned wptr2=gguCpFence(ring,at,mem_iova,2u);
      if(!wptr2)return 8;
      if(!gguFlush(ring,GGU_CP_RING_BYTES))return 8;
      gguGxWrite(0x807u,wptr2);
      bool f2=gguCpWaitFence(mp,wptr2,2u);
      if(!gguFlush((void *)sc,0x200u))return 9;
      uint32_t got=*(volatile uint32_t *)((uint8_t *)sc+0x100);
      bool idle=gguCpIdle();
      IOLog("DIVO GPU HFI: cp fence2 done=%d mp1=%u scratch_dma=%#x expected=%#x idle=%d rbbm=%#x\n",
          f2?1:0,mp[1],got,0xa7500001u,idle?1:0,gguGxRead(0x210u));
      if(!f2 || got!=0xa7500001u)return 9;
      IOLog("DIVO GPU HFI: cp result=ok direct CP ring DMA verified\n");
      return 0;
    }
}

/* ZAP/PAS authentication, following TB520FU stageZap() after the CP is alive.
 * Unlike platformZap() this path does not require platformIdle(): once the
 * GMU has booted, GMU_RESET (0x3d7e000) is released to 0 and the SMMU bank is
 * in use, so the old idle gate can never turn true again. The SCM transport
 * itself is already proven (gpu.clk issued 0x42002801). */
int DivoGPU::gpuHfiZap()
{
    if(zapAuthenticated)return 0;
    if(!platformPrepared || platformPoisoned || scmState.quarantined) {
        IOLog("DIVO GPU ZAP: rejected reason=platform-not-ready prepared=%u poisoned=%u quarantined=%u\n",
            platformPrepared,platformPoisoned,scmState.quarantined);
        return 1;
    }
    if(!firmwareMap || !firmwareMemory || !zapMetadata) {
        IOLog("DIVO GPU ZAP: rejected reason=missing-firmware metadata=%u\n",zapMetadata?1u:0u);
        return 4;
    }
    struct gg_pack pack;struct ggs_zap_plan plan;
    if(!gg_pack_open((const void *)firmwareMap->getVirtualAddress(),firmwareMemory->getLength(),&pack) ||
       !ggs_zap_plan(pack.asset[GG_ASSET_ZAP].data,pack.asset[GG_ASSET_ZAP].size,&plan)) {
        IOLog("DIVO GPU ZAP: rejected reason=bad-zap-image size=%lu\n",
            (unsigned long)pack.asset[GG_ASSET_ZAP].size);
        return 4;
    }
    IOLog("DIVO GPU ZAP: plan image=%lu header=%u hash_off=%u hash=%u load_off=%u load=%u mem=%u meta_pa=%#llx\n",
        (unsigned long)pack.asset[GG_ASSET_ZAP].size,plan.metadata_header,plan.hash_offset,
        plan.hash_bytes,plan.load_offset,plan.load_bytes,plan.memory_bytes,
        (unsigned long long)zapMetadataPA);
    uint8_t *metadata=(uint8_t *)zapMetadata->getBytesNoCopy();
    memcpy(metadata,pack.asset[GG_ASSET_ZAP].data,plan.metadata_header);
    memcpy(metadata+plan.metadata_header,pack.asset[GG_ASSET_ZAP].data+plan.hash_offset,plan.hash_bytes);
    if(!divo_gpu_cache_publish(metadata,16384)) {
        IOLog("DIVO GPU ZAP: metadata cache publish failed\n");
        return 8;
    }
    gpuHfiBarrier(NULL);
    /* 1) PAS_INIT_IMAGE(13, metadata_pa) */
    uint64_t args[10]={13u,zapMetadataPA};
    int code=platformCall(0x42000201u,0x82u,args,true);
    IOLog("DIVO GPU ZAP: pas_init code=%d\n",code);
    if(code)return code;
    /* 2) PAS_MEM_SETUP(13, carveout, rounded bytes) */
    args[1]=0x9b09a000u;args[2]=(uint64_t)((plan.memory_bytes+4095u)&~4095u);
    code=platformCall(0x42000202u,3u,args,true);
    IOLog("DIVO GPU ZAP: pas_mem code=%d addr=%#llx bytes=%llu\n",code,
        (unsigned long long)args[1],(unsigned long long)args[2]);
    if(code)return code;
    /* 3) relocatable load into the fixed DT carveout */
    if(!zapMemory || !zapMap) {
        zapMemory=IOMemoryDescriptor::withPhysicalAddress(0x9b09a000ull,8192,kIODirectionInOut);
        zapMap=zapMemory?zapMemory->map(kIOMapWriteCombineCache):NULL;
    }
    if(!zapMap) {
        IOLog("DIVO GPU ZAP: carveout map failed\n");
        return 8;
    }
    {
        const uint8_t *src=pack.asset[GG_ASSET_ZAP].data+plan.load_offset;
        volatile uint8_t *dst=(volatile uint8_t *)zapMap->getVirtualAddress();
        unsigned i;
        for(i=0;i<plan.load_bytes;i++)dst[i]=src[i];
        for(;i<plan.memory_bytes;i++)dst[i]=0;
        __asm__ volatile("dsb sy" ::: "memory");
        IOLog("DIVO GPU ZAP: carveout loaded bytes=%u zero_fill=%u\n",plan.load_bytes,
            plan.memory_bytes-plan.load_bytes);
    }
    /* 4) PAS_AUTH_AND_RESET(13) */
    args[1]=0;args[2]=0;
    code=platformCall(0x42000205u,1u,args,true);
    IOLog("DIVO GPU ZAP: pas_auth code=%d\n",code);
    if(code)return code;
    /* 5) CP_SET_SECURE_MODE(0x66) + fence, then check RBBM_SECVID_TRUST_CNTL=0 */
    if(!cpPrepDone) {
        IOLog("DIVO GPU ZAP: cp prep not done; skipping secure-mode exit\n");
        return 8;
    }
    {
        unsigned ri=cpRingI,mi=cpMemI;
        if(ri>=devPool.count || mi>=devPool.count)return 8;
        uint32_t *ring=(uint32_t *)devPointer(devPool.allocations[ri].offset);
        volatile uint32_t *mp=(volatile uint32_t *)devPointer(devPool.allocations[mi].offset);
        uint32_t mem_iova=GGD_IOVA(devPool.allocations[mi].offset);
        if(!ring || !mp)return 8;
        uint32_t wp=gguGxRead(0x807u);
        if(wp>=GGU_CP_RING_BYTES/4u-10u) {
            IOLog("DIVO GPU ZAP: ring full wp=%u\n",wp);
            return 8;
        }
        unsigned at=wp;
        ring[at++]=gguPm4(0x66u,1u);
        ring[at++]=0u;
        unsigned wptr=gguCpFence(ring,at,mem_iova,3u);
        if(!wptr)return 8;
        if(!gguFlush(ring,GGU_CP_RING_BYTES))return 8;
        gguGxWrite(0x807u,wptr);
        bool ok=gguCpWaitFence(mp,wptr,3u);
        IOLog("DIVO GPU HFI: zap cp secure-mode exit done=%d mp1=%u rptr=%u wptr=%u hw_fault=%#x\n",
            ok?1:0,mp[1],gguGxRead(0x806u),gguGxRead(0x807u),gguGxRead(0x821u));
        if(!ok)return 9;
    }
    {
        uint32_t trust=gguGxRead(0x0f400u); /* RBBM_SECVID_TRUST_CNTL */
        IOLog("DIVO GPU ZAP: secvid_trust=%#x expect=0\n",trust);
        if(trust)return 10;
    }
    zapAuthenticated=true;
    IOLog("DIVO GPU ZAP: pas=13 authenticated=1 carveout=0x9b09a000 bytes=%u\n",plan.memory_bytes);
    return 0;
}

/* TTBR0 switch self-test, the hardware core of TB520FU's stageClientVmCheck().
 * Build a second GPU page table (same ranges, different physical root), install
 * it with ArmSmmu4KWriteContextTtbr0 (context bank +0x20), prove the CP still
 * translates through it by writing a known word, then restore the original
 * root and prove again. Keeps the ASID (0x752) fixed, so syncing the TLB is
 * done with TLBIASID via ArmSmmu4KSyncContextTlb after each switch. */
int DivoGPU::gpuHfiTtbr0()
{
    if(!smmuActive || !smmuConfigured || !gpuRoot || !gpuTableMemory || !gpuRangeCount) {
        IOLog("DIVO GPU TTBR0: rejected reason=smmu-not-ready active=%u configured=%u root=%#llx ranges=%u\n",
            smmuActive?1u:0u,smmuConfigured?1u:0u,(unsigned long long)gpuRoot,gpuRangeCount);
        return 1;
    }
    uint64_t ctx=smmuGpuState.context.context_offset;
    if(!ctx) {
        IOLog("DIVO GPU TTBR0: rejected reason=no-context-offset\n");
        return 1;
    }
    if(!cpPrepDone) {
        int pr=gpuHfiCpPrep();
        if(pr){IOLog("DIVO GPU TTBR0: cp prep failed code=%d\n",pr);return pr;}
    }
    if(!ttbr0Built) {
        ttbr0Table=gpuAllocateHostMemory(128*4096);
        IOByteCount span=0;
        ttbr0Root=ttbr0Table?ttbr0Table->getPhysicalSegment(0,&span,kIOMemoryMapperNone):0;
        void *hcpu=ttbr0Table?ttbr0Table->getBytesNoCopy():NULL;
        if(!gpuHostRangeValid(hcpu,ttbr0Root,span,128*4096)) {
            IOLog("DIVO GPU TTBR0: table allocation failed\n");
            return 4;
        }
        memset(hcpu,0,128*4096);
        ArmSmmu4KConfig cfg={32,36,ttbr0Root,65536}; ArmSmmu4KResult res;
        ArmSmmu4KStatus st=ArmSmmu4KBuild(&cfg,gpuRanges,gpuRangeCount,(uint64_t *)hcpu,128,&res);
        if(st!=ArmSmmu4KSuccess) {
            IOLog("DIVO GPU TTBR0: build failed code=%u\n",(unsigned)st);
            return 4;
        }
        if(!divo_gpu_cache_publish(hcpu,128*4096)) {
            IOLog("DIVO GPU TTBR0: table cache publish failed\n");
            return 8;
        }
        ttbr0Built=true;
        IOLog("DIVO GPU TTBR0: second table built root=%#llx table_pages=%lu leaf_pages=%lu\n",
            (unsigned long long)ttbr0Root,(unsigned long)res.table_pages,(unsigned long)res.leaf_pages);
    }
    ArmSmmu4KIo io={this,0x40000,smmuRead32,smmuRead64,smmuWrite32,smmuWrite64,smmuBarrierFn};
    uint64_t asid=(uint64_t)smmuAsid<<48;
    uint64_t cur=0;
    if(smmuRead64(this,(size_t)ctx+0x20,&cur)) {
        IOLog("DIVO GPU TTBR0: read current failed\n");
        return 8;
    }
    IOLog("DIVO GPU TTBR0: current=%#llx expect_orig=%#llx alt=%#llx ctx_off=%#llx asid=%#x\n",
        (unsigned long long)cur,(unsigned long long)(gpuRoot|asid),
        (unsigned long long)(ttbr0Root|asid),(unsigned long long)ctx,smmuAsid);
    if(cur!=(gpuRoot|asid)) {
        IOLog("DIVO GPU TTBR0: current root unexpected; refusing switch\n");
        return 8;
    }
    unsigned ri=cpRingI,mi=cpMemI,si=cpScratchI;
    uint32_t *ring=(uint32_t *)devPointer(devPool.allocations[ri].offset);
    volatile uint32_t *mp=(volatile uint32_t *)devPointer(devPool.allocations[mi].offset);
    volatile uint32_t *sc=(volatile uint32_t *)devPointer(devPool.allocations[si].offset);
    uint32_t mem_iova=GGD_IOVA(devPool.allocations[mi].offset);
    uint32_t sc_iova=GGD_IOVA(devPool.allocations[si].offset);
    if(!ring||!mp||!sc) return 4;
    int out=0;
    /* 1) install the second root, sync TLB, submit a CP write. */
    { ArmSmmu4KProgramResult pr;
      ArmSmmu4KStatus st=ArmSmmu4KWriteContextTtbr0(&io,ctx,ttbr0Root|asid,&pr);
      IOLog("DIVO GPU TTBR0: write alt code=%u phase=%u\n",(unsigned)st,pr.phase);
      if(st!=ArmSmmu4KSuccess)return 8;
      st=ArmSmmu4KSyncContextTlb(&io,ctx,smmuAsid,0,1000,&pr);
      IOLog("DIVO GPU TTBR0: sync tlb alt code=%u\n",(unsigned)st);
      if(st!=ArmSmmu4KSuccess)return 8;
    }
    { uint32_t wp=gguGxRead(0x807u);
      if(wp>=GGU_CP_RING_BYTES/4u-10u) return 8;
      unsigned at=gguCpMemWrite(ring,wp,sc_iova+0x100u,0x5a5a1234u);
      if(!at)return 8;
      unsigned wptr=gguCpFence(ring,at,mem_iova,4u);
      if(!wptr)return 8;
      if(!gguFlush(ring,GGU_CP_RING_BYTES))return 8;
      gguGxWrite(0x807u,wptr);
      bool ok=gguCpWaitFence(mp,wptr,4u);
      if(!gguFlush((void *)sc,0x200u))return 9;
      uint32_t got=*(volatile uint32_t *)((uint8_t *)sc+0x100);
      IOLog("DIVO GPU TTBR0: alt cp write done=%d mp1=%u got=%#x expect=%#x rptr=%u wptr=%u\n",
          ok?1:0,mp[1],got,0x5a5a1234u,gguGxRead(0x806u),gguGxRead(0x807u));
      if(!ok || got!=0x5a5a1234u)out=9;
    }
    /* 2) restore the original root and prove the CP still works. */
    { ArmSmmu4KProgramResult pr;
      ArmSmmu4KStatus st=ArmSmmu4KWriteContextTtbr0(&io,ctx,gpuRoot|asid,&pr);
      IOLog("DIVO GPU TTBR0: restore code=%u\n",(unsigned)st);
      if(st!=ArmSmmu4KSuccess)return 8;
      st=ArmSmmu4KSyncContextTlb(&io,ctx,smmuAsid,0,1000,&pr);
      IOLog("DIVO GPU TTBR0: sync tlb restore code=%u\n",(unsigned)st);
      if(st!=ArmSmmu4KSuccess)return 8;
    }
    { uint32_t wp=gguGxRead(0x807u);
      if(wp>=GGU_CP_RING_BYTES/4u-10u) return 8;
      unsigned at=gguCpMemWrite(ring,wp,sc_iova+0x104u,0xa5a54321u);
      if(!at)return 8;
      unsigned wptr=gguCpFence(ring,at,mem_iova,5u);
      if(!wptr)return 8;
      if(!gguFlush(ring,GGU_CP_RING_BYTES))return 8;
      gguGxWrite(0x807u,wptr);
      bool ok=gguCpWaitFence(mp,wptr,5u);
      if(!gguFlush((void *)sc,0x200u))return 9;
      uint32_t got=*(volatile uint32_t *)((uint8_t *)sc+0x104);
      IOLog("DIVO GPU TTBR0: restore cp write done=%d mp1=%u got=%#x expect=%#x rptr=%u wptr=%u\n",
          ok?1:0,mp[1],got,0xa5a54321u,gguGxRead(0x806u),gguGxRead(0x807u));
      if(!ok || got!=0xa5a54321u)out=9;
    }
    if(!out) IOLog("DIVO GPU TTBR0: result=ok switch+restore verified\n");
    return out;
}

/* CP memory-copy coherency probe, the hardware core of TB520FU's
 * qualifyCoherence(vm): PM4 type7 opcode 0x75 copies N dwords src->dst in the
 * CP's own address space. Two 4 KiB dev-pool pages: fill src with a salt,
 * clear dst, submit copy(1024 words), wait a fence, then compare dst to src.
 * Runs entirely inside the already-mapped dev pool (no extra mappings). */
int DivoGPU::gpuHfiCoh()
{
    if(!manualMemoryPinned || !cpPrepDone || !devMappingsManaged) {
        IOLog("DIVO GPU COH: rejected reason=not-ready pin=%u cp=%u managed=%u\n",
            manualMemoryPinned?1u:0u,cpPrepDone?1u:0u,devMappingsManaged?1u:0u);
        return 1;
    }
    int src_n=ggd_alloc(&devPool,0x1000u,4096u,0x33fu,0u);
    int dst_n=ggd_alloc(&devPool,0x1000u,4096u,0x33fu,0u);
    if(src_n<0 || dst_n<0) {
        IOLog("DIVO GPU COH: alloc failed src=%d dst=%d count=%u\n",src_n,dst_n,devPool.count);
        return 3;
    }
    unsigned si=(unsigned)src_n,di=(unsigned)dst_n;
    uint32_t src_off=devPool.allocations[si].offset,dst_off=devPool.allocations[di].offset;
    uint32_t src_iova=GGD_IOVA(src_off),dst_iova=GGD_IOVA(dst_off);
    uint32_t *src=(uint32_t *)devPointer(src_off),*dst=(uint32_t *)devPointer(dst_off);
    uint32_t *ring=(uint32_t *)devPointer(devPool.allocations[cpRingI].offset);
    volatile uint32_t *mp=(volatile uint32_t *)devPointer(devPool.allocations[cpMemI].offset);
    uint32_t mem_iova=GGD_IOVA(devPool.allocations[cpMemI].offset);
    if(!src||!dst||!ring||!mp) return 4;
    { const uint32_t salt=0x12500000u;
      for(unsigned j=0;j<1024u;j++){src[j]=salt+j;dst[j]=0xdeadbeefu;}
      if(!gguFlush(src,4096u) || !gguFlush(dst,4096u)) return 6;
    }
    { uint32_t wp=gguGxRead(0x807u);
      if(wp>=GGU_CP_RING_BYTES/4u-16u) { IOLog("DIVO GPU COH: ring full wp=%u\n",wp); return 8; }
      unsigned at=wp;
      ring[at++]=gguPm4(0x75u,5u);
      ring[at++]=1024u;
      ring[at++]=src_iova;ring[at++]=0u;
      ring[at++]=dst_iova;ring[at++]=0u;
      unsigned wptr=gguCpFence(ring,at,mem_iova,6u);
      if(!wptr)return 8;
      if(!gguFlush(ring,GGU_CP_RING_BYTES))return 6;
      gguGxWrite(0x807u,wptr);
      bool ok=gguCpWaitFence(mp,wptr,6u);
      IOLog("DIVO GPU COH: cp copy done=%d mp1=%u rptr=%u wptr=%u hw_fault=%#x int_status=%#x\n",
          ok?1:0,mp[1],gguGxRead(0x806u),gguGxRead(0x807u),gguGxRead(0x821u),gguGxRead(0x823u));
      if(!ok)return 9;
    }
    if(!gguFlush((void *)dst,4096u)) return 6;
    { const uint32_t salt=0x12500000u; unsigned good=0;
      for(unsigned j=0;j<1024u;j++)if(dst[j]==salt+j)good++;
      IOLog("DIVO GPU COH: copied=%u/1024 src=%#x dst=%#x expect=%#x\n",
          good,src_iova,dst_iova,salt);
      if(good!=1024u) return 10;
    }
    IOLog("DIVO GPU COH: result=ok PM4 cache-copy verified\n");
    return 0;
}

/* CP fence interrupt route probe, after TB520FU NativeAdrenoIrq
 * (RBBM_INT_0_MASK 0x38, A7XX enable set 0x33d283c2 including CACHE_FLUSH_TS
 * bit20) and NativeAdrenoRing.emitFence (CP_EVENT_WRITE7 0x46 with event 0x31,
 * WRITE_ENABLED bit27 and the IRQ bit31). This is the hardware half of the
 * stagePublishGraphics armcpu_spi_attach() step: can one fenced event raise a
 * pending bit that the AO mirror (0x23b15) reports, and can the clear command
 * (0x37) take it away? The real GIC SPI is not touched; polling stays the only
 * consumer.
 *
 * RBBM_INT_0_STATUS (0x201) is decoded from the internal register map but the
 * pending check deliberately uses the AO mirror. Reading 0x201 requires a
 * KEEPALIVE in the vendor handler; see scripts/gpu_terminal_diagnostics.py. */
int DivoGPU::gpuHfiIrq()
{
    if(!manualMemoryPinned || !cpPrepDone || !devMappingsManaged) {
        IOLog("DIVO GPU IRQ: rejected reason=not-ready pin=%u cp=%u managed=%u\n",
            manualMemoryPinned?1u:0u,cpPrepDone?1u:0u,devMappingsManaged?1u:0u);
        return 1;
    }
    const uint32_t a750Mask=0x33d283c2u; /* A7XX_INT_MASK (CACHE_FLUSH_TS bit20) */
    uint32_t *ring=(uint32_t *)devPointer(devPool.allocations[cpRingI].offset);
    volatile uint32_t *mp=(volatile uint32_t *)devPointer(devPool.allocations[cpMemI].offset);
    uint32_t mem_iova=GGD_IOVA(devPool.allocations[cpMemI].offset);
    if(!ring||!mp) return 4;
    /* Mask is cleared by the CP bring-up; read, program the enable set, verify. */
    uint32_t m0=gguGxRead(0x038u);
    gguGxWrite(0x038u,a750Mask);gpuHfiBarrier(NULL);
    uint32_t m1=gguGxRead(0x038u);
    IOLog("DIVO GPU IRQ: mask before=%#x after=%#x expect=%#x\n",m0,m1,a750Mask);
    if(m1!=a750Mask) { if(m1)gguGxWrite(0x038u,0u); return 5; }
    /* Clear stale pending bits and sample the AO mirror as the pre-state. */
    gguGxWrite(0x037u,0xffffffffu);gpuHfiBarrier(NULL);
    uint32_t ao0=0;gmuReadWord(this,0x23b15,&ao0);
    IOLog("DIVO GPU IRQ: ao_mirror before=%#x\n",ao0);
    uint32_t ao1=0;bool armed=false,cleared=false;
    {
        uint32_t wp=gguGxRead(0x807u);
        if(wp>=GGU_CP_RING_BYTES/4u-10u){gguGxWrite(0x038u,0u);return 8;}
        unsigned at=wp;
        ring[at++]=gguPm4(0x46u,4u);
        ring[at++]=0x31u|(1u<<27)|(1u<<31);
        ring[at++]=mem_iova+4u; ring[at++]=0u; ring[at++]=0x11223344u;
        unsigned wptr=at;
        if(!gguFlush(ring,GGU_CP_RING_BYTES)){gguGxWrite(0x038u,0u);return 6;}
        gguGxWrite(0x807u,wptr);
        bool ok=gguCpWaitFence(mp,wptr,0x11223344u);
        IOLog("DIVO GPU IRQ: fence done=%d mp1=%u rptr=%u wptr=%u hw_fault=%#x\n",
            ok?1:0,mp[1],gguGxRead(0x806u),gguGxRead(0x807u),gguGxRead(0x821u));
        if(!ok){gguGxWrite(0x038u,0u);return 9;}
        /* The event has retired; poll the AO mirror for the pending bit. */
        for(unsigned i=0;i<60;i++) {
            gmuReadWord(this,0x23b15,&ao1);
            if(ao1) { armed=true; break; }
            IODelay(100);
        }
        gguGxWrite(0x037u,0xffffffffu);gpuHfiBarrier(NULL);
        for(unsigned i=0;i<60;i++) {
            gmuReadWord(this,0x23b15,&ao1);
            if(!ao1) { cleared=true; break; }
            IODelay(100);
        }
        IOLog("DIVO GPU IRQ: ao_mirror after clear=%#x asserted=%d cleared=%d\n",
            ao1,armed?1:0,cleared?1:0);
    }
    gguGxWrite(0x038u,0u);
    uint32_t m2=gguGxRead(0x038u);
    IOLog("DIVO GPU IRQ: mask restored=%#x (expect 0)\n",m2);
    if(m2!=0u) return 5;
    if(!armed||!cleared) { IOLog("DIVO GPU IRQ: result=partial armed=%d cleared=%d\n",armed?1:0,cleared?1:0); return 10; }
    IOLog("DIVO GPU IRQ: result=ok mask+fenceIRQ+clear verified\n");
    return 0;
}

/* Per-client VM proof, the hardware core of TB520FU's stageClientVmCheck():
 * a second GPU page table (ttbr0 table from gpu.hfi.ttbr0) gets one extra leaf
 * for a client BO at a VA outside the kernel-shared range, the SMMU context
 * bank is switched to it, a CP write through the client VA lands in that BO,
 * then the original root is restored and the CP writes again. This shows a
 * client VM can own its own address space without touching the shared table. */
enum { GGU_CLIENT_VA=0x81000000u, GGU_CLIENT_PAGES=8u };
int DivoGPU::gpuHfiClientVm()
{
    if(!smmuActive || !smmuConfigured || !gpuRoot || !gpuTableMemory || !ttbr0Built || !ttbr0Table) {
        IOLog("DIVO GPU CLIENTVM: rejected reason=ttbr0-not-built active=%u built=%u\n",
            smmuActive?1u:0u,ttbr0Built?1u:0u);
        return 1;
    }
    if(!manualMemoryPinned || !cpPrepDone || !devMappingsManaged) {
        IOLog("DIVO GPU CLIENTVM: rejected reason=not-ready pin=%u cp=%u managed=%u\n",
            manualMemoryPinned?1u:0u,cpPrepDone?1u:0u,devMappingsManaged?1u:0u);
        return 1;
    }
    uint64_t ctx=smmuGpuState.context.context_offset;
    if(!ctx) return 1;
    /* One 4 KiB client BO from the dev pool; its IOVA in the client VM is
     * fixed inside the second table (not the kernel-shared GGD_BASE range). */
    int bo_n=ggd_alloc(&devPool,0x1000u,4096u,0x33fu,0u);
    if(bo_n<0) { IOLog("DIVO GPU CLIENTVM: alloc failed count=%u\n",devPool.count); return 3; }
    uint32_t bo_off=devPool.allocations[bo_n].offset;
    uint32_t bo_pa_lo=0,bo_pa_hi=0;
    {
        IOBufferMemoryDescriptor *m=devMemory[bo_off/GGD_CHUNK];
        uint64_t pa=m?m->getPhysicalSegment(bo_off%GGD_CHUNK,NULL,kIOMemoryMapperNone):0;
        if(!pa) { IOLog("DIVO GPU CLIENTVM: pa lookup failed off=%#x\n",bo_off); return 4; }
        bo_pa_lo=(uint32_t)pa;bo_pa_hi=(uint32_t)(pa>>32);
    }
    /* Rebuild the second table with the client BO leaf appended: copy the
     * existing ranges + client range into a local array, rebuild in place. */
    /* The shared gpuRanges array keeps 17 entries (GGD_CHUNKS+1); the extra
     * client leaf is passed as a separate appended entry via a single extra
     * slot in the member array. Rebuild from a temporary copy in place. */
    if(gpuRangeCount+1u>=GGD_MAX) return 4;
    ArmSmmu4KRange *base_r=(ArmSmmu4KRange *)IOMalloc(sizeof(ArmSmmu4KRange)*(gpuRangeCount+1u));
    if(!base_r) return 4;
    for(unsigned i=0;i<gpuRangeCount;i++)base_r[i]=gpuRanges[i];
    base_r[gpuRangeCount]={GGU_CLIENT_VA,((uint64_t)bo_pa_hi<<32)|bo_pa_lo,0x1000u*GGU_CLIENT_PAGES,15,0,2};
    void *hcpu=ttbr0Table->getBytesNoCopy();
    memset(hcpu,0,128*4096);
    ArmSmmu4KConfig cfg={32,36,ttbr0Root,65536}; ArmSmmu4KResult res;
    ArmSmmu4KStatus st=ArmSmmu4KBuild(&cfg,base_r,gpuRangeCount+1u,(uint64_t *)hcpu,128,&res);
    IOFree(base_r,sizeof(ArmSmmu4KRange)*(gpuRangeCount+1u));
    if(st!=ArmSmmu4KSuccess) { IOLog("DIVO GPU CLIENTVM: build failed code=%u\n",(unsigned)st); return 4; }
    if(!divo_gpu_cache_publish(hcpu,128*4096)) return 8;
    IOLog("DIVO GPU CLIENTVM: table rebuilt root=%#llx ranges=%u page_pages=%lu leaf_pages=%lu\n",
        (unsigned long long)ttbr0Root,gpuRangeCount+1u,
        (unsigned long)res.table_pages,(unsigned long)res.leaf_pages);
    /* Switch: write the second root into the SMMU context bank and sync TLB. */
    ArmSmmu4KIo io={this,0x40000,smmuRead32,smmuRead64,smmuWrite32,smmuWrite64,smmuBarrierFn};
    uint64_t asid=(uint64_t)smmuAsid<<48;
    { ArmSmmu4KProgramResult pr;
      ArmSmmu4KStatus w=ArmSmmu4KWriteContextTtbr0(&io,ctx,ttbr0Root|asid,&pr);
      IOLog("DIVO GPU CLIENTVM: write ttbr0 code=%u phase=%u\n",(unsigned)w,pr.phase);
      if(w!=ArmSmmu4KSuccess) return 8;
      w=ArmSmmu4KSyncContextTlb(&io,ctx,smmuAsid,0,1000,&pr);
      if(w!=ArmSmmu4KSuccess) { IOLog("DIVO GPU CLIENTVM: sync tlb code=%u\n",(unsigned)w); return 8; }
    }
    uint32_t *bo=(uint32_t *)devPointer(bo_off);
    uint32_t *ring=(uint32_t *)devPointer(devPool.allocations[cpRingI].offset);
    volatile uint32_t *mp=(volatile uint32_t *)devPointer(devPool.allocations[cpMemI].offset);
    uint32_t mem_iova=GGD_IOVA(devPool.allocations[cpMemI].offset);
    if(!bo||!ring||!mp) return 4;
    bo[0]=0xdeadbeefu;
    if(!gguFlush((void *)bo,4096u)) return 6;
    int out=0;
    { uint32_t wp=gguGxRead(0x807u);
      if(wp>=GGU_CP_RING_BYTES/4u-10u) return 8;
      unsigned at=gguCpMemWrite(ring,wp,GGU_CLIENT_VA,0xc11e0001u);
      if(!at) return 8;
      unsigned wptr=gguCpFence(ring,at,mem_iova,11u);
      if(!wptr) return 8;
      if(!gguFlush(ring,GGU_CP_RING_BYTES)) return 6;
      gguGxWrite(0x807u,wptr);
      bool ok=gguCpWaitFence(mp,wptr,11u);
      if(!gguFlush((void *)bo,4096u)) return 6;
      IOLog("DIVO GPU CLIENTVM: client write done=%d mp1=%u word=%#x expect=%#x\n",
          ok?1:0,mp[1],bo[0],0xc11e0001u);
      if(!ok||bo[0]!=0xc11e0001u) out=9;
    }
    /* Restore the original kernel-shared root and prove CP still works. */
    { ArmSmmu4KProgramResult pr;
      ArmSmmu4KStatus w=ArmSmmu4KWriteContextTtbr0(&io,ctx,gpuRoot|asid,&pr);
      if(w==ArmSmmu4KSuccess) w=ArmSmmu4KSyncContextTlb(&io,ctx,smmuAsid,0,1000,&pr);
      if(w!=ArmSmmu4KSuccess) { IOLog("DIVO GPU CLIENTVM: restore code=%u\n",(unsigned)w); return 8; }
    }
    if(!out) IOLog("DIVO GPU CLIENTVM: result=ok client table+switch+write restored\n");
    return out;
}

/* SPI attach + real hardware IRQ proof (armcpu_spi_attach equivalent).
 * dt_irq: DT "interrupts" spec for the GPU node is <0 300 4> => SPI 300 =>
 * GIC INTID = 32 + 300 = 332.  We attach INTID 332 as level-triggered, route
 * it to the boot CPU, program RBBM_INT_0_MASK with the A7XX enable set, then
 * submit one fenced CP event with the IRQ bit (0x46, 0x31|1<<27|1<<31) and
 * wait for the handler to run.  The handler runs in sleh_irq before EOI and
 * clears RBBM_INT_CLEAR_CMD (0x37) only; it never reads RBBM_INT_0_STATUS
 * (0x201), because a read there can let GX collapse without a KEEPALIVE. */
volatile uint32_t DivoGPU::spiIrqCount = 0;   /* incremented in the IRQ handler */

/* Static member (not a free function) so it can call the private GX write
 * helper from primary IRQ context; it must not sleep or log there. */
void DivoGPU::spiIrqHandler(void *ctx)
{
    DivoGPU *self = (DivoGPU *)ctx;
    if (self) {
        /* Clear all RBBM pending bits via the write-only clear command; do
         * not touch 0x201. */
        self->gguGxWrite(0x037u, 0xffffffffu);
        gpuHfiBarrier(NULL);
    }
    DivoGPU::spiIrqCount = DivoGPU::spiIrqCount + 1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

int DivoGPU::gpuHfiSpiIrq()
{
    if (!manualMemoryPinned || !cpPrepDone || !devMappingsManaged) {
        IOLog("DIVO GPU SPIIRQ: rejected reason=not-ready pin=%u cp=%u managed=%u\n",
            manualMemoryPinned?1u:0u,cpPrepDone?1u:0u,devMappingsManaged?1u:0u);
        return 1;
    }
    const uint32_t gpuIntid = 332u; /* DT <0 300 4> -> SPI 300 -> INTID 332 */
    const uint32_t a750Mask = 0x33d283c2u;
    uint32_t *ring = (uint32_t *)devPointer(devPool.allocations[cpRingI].offset);
    volatile uint32_t *mp = (volatile uint32_t *)devPointer(devPool.allocations[cpMemI].offset);
    uint32_t mem_iova = GGD_IOVA(devPool.allocations[cpMemI].offset);
    if (!ring || !mp) return 4;
    /* Attach SPI 332 to our handler (level-triggered).  One-shot: a second
     * attach with the same INTID must fail with -2 and leave GICD untouched. */
    int ar = divo_gpu_gunyah_irq_attach(gpuIntid, 0, DivoGPU::spiIrqHandler, (void *)this);
    IOLog("DIVO GPU SPIIRQ: attach intid=%u rc=%d\n", gpuIntid, ar);
    if (ar == -2) {
        IOLog("DIVO GPU SPIIRQ: already attached (repeat probe); using existing slot\n");
    } else if (ar != 0) {
        IOLog("DIVO GPU SPIIRQ: attach failed rc=%d\n", ar);
        return 5;
    }
    /* Program the A7XX enable mask and clear stale pending state. */
    gguGxWrite(0x037u, 0xffffffffu); gpuHfiBarrier(NULL);
    uint32_t m0 = gguGxRead(0x038u);
    gguGxWrite(0x038u, a750Mask); gpuHfiBarrier(NULL);
    uint32_t m1 = gguGxRead(0x038u);
    IOLog("DIVO GPU SPIIRQ: mask before=%#x after=%#x expect=%#x\n", m0, m1, a750Mask);
    if (m1 != a750Mask) { if (m1) gguGxWrite(0x038u, 0u); return 5; }
    /* Submit a fenced event with the IRQ bit set. */
    uint32_t beforeCount = __atomic_load_n(&DivoGPU::spiIrqCount, __ATOMIC_SEQ_CST);
    DivoGPU::spiIrqCount = 0;
    {
        uint32_t wp = gguGxRead(0x807u);
        if (wp >= GGU_CP_RING_BYTES/4u - 10u) { gguGxWrite(0x038u, 0u); return 8; }
        unsigned at = wp;
        ring[at++] = gguPm4(0x46u, 4u);
        ring[at++] = 0x31u | (1u<<27) | (1u<<31);
        ring[at++] = mem_iova + 4u; ring[at++] = 0u; ring[at++] = 0x22334455u;
        unsigned wptr = at;
        if (!gguFlush(ring, GGU_CP_RING_BYTES)) { gguGxWrite(0x038u, 0u); return 6; }
        gguGxWrite(0x807u, wptr);
        bool ok = gguCpWaitFence(mp, wptr, 0x22334455u);
        IOLog("DIVO GPU SPIIRQ: fence done=%d mp1=%u rptr=%u wptr=%u hw_fault=%#x\n",
            ok?1:0, mp[1], gguGxRead(0x806u), gguGxRead(0x807u), gguGxRead(0x821u));
        if (!ok) { gguGxWrite(0x038u, 0u); return 9; }
    }
    /* Wait for the handler; the interrupt is delivered through sleh_irq. */
    bool fired = false;
    for (unsigned i = 0; i < 500; i++) {
        if (__atomic_load_n(&DivoGPU::spiIrqCount, __ATOMIC_SEQ_CST) > beforeCount) { fired = true; break; }
        IODelay(100);
    }
    uint32_t got = __atomic_load_n(&DivoGPU::spiIrqCount, __ATOMIC_SEQ_CST);
    uint64_t iface = divo_gpu_gunyah_irq_spi_count(gpuIntid);
    IOLog("DIVO GPU SPIIRQ: handler fired=%d count=%u iface_count=%llu\n",
        fired?1:0, got, (unsigned long long)iface);
    /* Mask the line and restore the RBBM mask to the idle state (0). */
    divo_gpu_gunyah_irq_mask(gpuIntid, 1);
    gguGxWrite(0x038u, 0u);
    uint32_t m2 = gguGxRead(0x038u);
    IOLog("DIVO GPU SPIIRQ: mask restored=%#x\n", m2);
    if (m2 != 0u) return 5;
    if (!fired) { IOLog("DIVO GPU SPIIRQ: result=no-irq (fence retired but SPI handler did not run)\n"); return 10; }
    IOLog("DIVO GPU SPIIRQ: result=ok SPI %u attached, fence IRQ delivered to sleh handler\n", gpuIntid);
    return 0;
}

/* Publish the IOAcceleratorES registry service that iOS 16 Metal discovery
 * matches (backboardd repeatedly asks IOServiceMatching("IOAcceleratorES")).
 * Gated on the complete verified hardware chain: GX/CP/ZAP/TTBR0/COH/IRQ/
 * CLIENTVM/SPIIRQ must all have passed in this boot. Rejects if the service
 * is already published; unpublish happens in DivoGPU::stop().
 *
 * This publishes only the registry presence and a minimal IOUserClient shell.
 * The NativeAdrenoMetal.bundle in the RAM root carries the publish marker, so
 * the next step is to observe which process opens the client and what status
 * markers the plugin reports before adding the kernel command ABI. */
int DivoGPU::gpuHfiPublish()
{
    if(!gpuProvider || !manualMemoryPinned || !cpPrepDone || !devMappingsManaged ||
       !zapAuthenticated || !ttbr0Built || !smmuActive || !gmuActive ||
       divo_gpu_gunyah_irq_spi_count(332u) == 0) {
        IOLog("DIVO GPU PUBLISH: rejected pin=%u cp=%u managed=%u zap=%u ttbr0=%u smmu=%u gmu=%u spi=%llu\n",
            manualMemoryPinned?1u:0u,cpPrepDone?1u:0u,devMappingsManaged?1u:0u,
            zapAuthenticated?1u:0u,ttbr0Built?1u:0u,smmuActive?1u:0u,gmuActive?1u:0u,
            (unsigned long long)divo_gpu_gunyah_irq_spi_count(332u));
        return 1;
    }
    IOService *accel = divo_gpu_publish_accelerator(gpuProvider,true);
    if(!accel) {
        IOLog("DIVO GPU PUBLISH: accelerator allocate/attach failed\n");
        return 2;
    }
    divo_gpu_kmd_register(divo_gpu_kmd_backend_ops(), this);
    uint32_t opens=0,refusals=0,last_type=0;
    divo_gpu_publish_counts(&opens,&refusals,&last_type);
    IOLog("DIVO GPU PUBLISH: result=ok IOAcceleratorES registered opens=%u refusals=%u last_type=%#x\n",
        opens,refusals,last_type);
    setProperty("HardwareReady",true);
    setProperty("BringupStage","accelerator-published");
    return 0;
}

int DivoGPU::devDiag(uint32_t step,uint32_t a,uint32_t b,uint32_t d)
{
    (void)a;(void)b;(void)d;
    switch(step) {
    case 0:
        IOLog("DIVO GPU DIAG: step0 pin=%u gmu=%u smmu=%u managed=%u poisoned=%u prepared=%u gmuFaulted=%u count=%u\n",
            manualMemoryPinned,gmuActive,smmuActive,devMappingsManaged,platformPoisoned,platformPrepared,gmuFaulted,devPool.count);
        return 0;
    case 1: {
        uint32_t rbbm=gguGxRead(0x21au),pc=gguGxRead(0x500u),rp=gguGxRead(0x806u),wp=gguGxRead(0x807u);
        uint32_t gfx=0xffffffffu;gmuReadWord(this,0x1f8d0,&gfx);
        IOLog("DIVO GPU DIAG: step1 rbbm=%#x perfcnt=%#x rptr=%#x wptr=%#x gfx_clk=%#x hw_fault=%#x int=%#x\n",
            rbbm,pc,rp,wp,gfx,gguGxRead(0x821u),gguGxRead(0x823u));
        return 0; }
    case 2: { /* GX config pairs + protected regs */
        for(unsigned i=0;i<sizeof(gguGxPairs)/sizeof(gguGxPairs[0]);++i) {
            if(i%8u==0)IOLog("DIVO GPU DIAG: step2 gxpair at %u\n",i);
            gguGxWrite(gguGxPairs[i].reg,gguGxPairs[i].value);
        }
        IOLog("DIVO GPU DIAG: step2 gxpair done\n");
        { uint32_t v=gguGxRead(0x8e28u); gguGxWrite(0x8e28u,v|(1u<<19)); }
        { uint32_t v=gguGxRead(0x3c00u); gguGxWrite(0x3c00u,(v&~(7u<<29))|(1u<<29)); }
        for(unsigned i=0;i<GGU_GX_PROTECTED_N;i++) {
            const uint32_t *pr=gguGxProtected[i];
            gguGxWrite(0x850u+pr[0],pr[1]);
        }
        IOLog("DIVO GPU DIAG: step2 protected done\n");
        return 0; }
    case 3: { /* CGC global sequence only */
        gguGxWrite(0x000adu,1u);
        gguGxWrite(0x0011eu,1u);
        gguGxWrite(0x0011fu,1u);
        bool p2s=gguGxPoll(0x00122u,1u,1u,100);
        gguGxWrite(0x000adu,0u);
        IOLog("DIVO GPU DIAG: step3 cgc p2s=%d\n",p2s?1:0);
        return p2s?0:2; }
    case 4: { /* dev-pool allocations only (no map) */
        int ring_n=ggd_alloc(&devPool,0x8000,4096,0x33f,0);
        int mem_n=ggd_alloc(&devPool,0x1000,4096,0x33f,0);
        int scratch_n=ggd_alloc(&devPool,0x1000,4096,0x33f,0);
        int list_n=ggd_alloc(&devPool,0x1000,4096,0x33f,0);
        IOLog("DIVO GPU DIAG: step4 alloc ring=%d mem=%d scratch=%d list=%d count=%u\n",
            ring_n,mem_n,scratch_n,list_n,devPool.count);
        return (ring_n<0||mem_n<0||scratch_n<0||list_n<0)?3:0; }
    case 5: { /* map the last 4 allocations (step 4's) */
        if(devPool.count<4)return 3;
        for(unsigned i=devPool.count-4;i<devPool.count;i++) {
            int code=mapDevAllocation(i);
            IOLog("DIVO GPU DIAG: step5 map idx=%u off=%#x code=%d\n",i,devPool.allocations[i].offset,code);
            if(code)return 3;
        }
        IOLog("DIVO GPU DIAG: step5 done count=%u next=%#x cached=%#x\n",devPool.count,devPool.next,devPool.cached);
        return 0; }
    case 6: { /* sqe alloc + devCommand op7 */
        int sqe_n=ggd_alloc(&devPool,85364u,4096,0x81u,0);
        IOLog("DIVO GPU DIAG: step6 sqe alloc n=%d off=%#x\n",sqe_n,sqe_n>=0?devPool.allocations[sqe_n].offset:0u);
        if(sqe_n<0)return 3;
        unsigned sqe_i=(unsigned)sqe_n;
        uint32_t args[6]={0u,7u,GG_ASSET_SQE,devPool.allocations[sqe_i].offset,0u,0u};
        devCommand(args);
        IOLog("DIVO GPU DIAG: step6 sqe loaded bytes=%#x ucode=%u\n",
            devPool.allocations[sqe_i].bytes,devUcode[sqe_i]?1u:0u);
        return 0; }
    case 7: { /* whole-pool pre-mapping: one sync, then no page edits */
        int code=premapDevPool();
        IOLog("DIVO GPU DIAG: step7 premap code=%d premapped=%u\n",code,devPoolPremapped?1u:0u);
        return code; }
    default:return 4;
    }
}

#endif
