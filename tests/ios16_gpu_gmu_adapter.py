"""Syntax-check the GMU adapter against a minimal IOKit surface.

The class in this translation unit mirrors the members DivoGPU.cpp declares;
the function bodies and the register sequence are the real installed sources.
No IOKit call, MMIO access or kernel link is performed.
"""
from pathlib import Path as _ModulePath
import sys as _module_sys
_module_sys.path.insert(0, str(_ModulePath(__file__).resolve().parents[1] / "scripts"))
from ios16_sources import include_flags
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

STUB = r'''
#include <stdint.h>
#include <stddef.h>
#include <string.h>
typedef uint64_t IOByteCount;
typedef uint32_t IOOptionBits;
enum { kIODirectionInOut = 3, kIODirectionIn = 1,
       kIOMapInhibitCache = 0x100, kIOMapReadOnly = 0x200,
       kIOMapWriteCombineCache = 0x500, kIOMemoryMapperNone = 0x800 };
struct IOMemoryMap { void *getVirtualAddress(); };
struct IOBufferMemoryDescriptor {
    void *getBytesNoCopy();
    uint64_t getPhysicalSegment(unsigned, IOByteCount *, unsigned);
};
struct IOMemoryDescriptor {
    static IOMemoryDescriptor *withPhysicalAddress(uint64_t, uint64_t, uint32_t);
    IOMemoryMap *map(IOOptionBits);
    IOByteCount getLength();
};
IOBufferMemoryDescriptor *gpuAllocateHostMemory(size_t, bool = true);
bool gpuHostRangeValid(void *, uint64_t, uint64_t, size_t);
void IODelay(unsigned);
void *IOMalloc(size_t);
void IOFree(void *, size_t);
void IOLog(const char *, ...);
void gpuHfiBarrier(void *);
extern "C" uint64_t kvtophys(uintptr_t va);
extern "C" int divo_gpu_cache_publish(const void *, size_t);
struct IOService {};
extern "C" void divo_gpu_publish_counts(uint32_t *, uint32_t *, uint32_t *);
extern "C" IOService *divo_gpu_publish_accelerator(IOService *, bool);
#include "divo_gpu_platform.h"
#include "divo_gpu_dev.h"
#include "divo_gpu_pack.h"
#include "divo_gpu_memory.h"
#include "divo_gpu_gmu_boot.h"
#include "divo_gpu_hfi.h"
#include "divo_platform_power.h"
#include "divo_gpu_control.h"
#include "divo_gpu_terminal.h"
#include "divo_gpu_gunyah_irq.h"
struct DivoGPU {
    unsigned mode, reservationCount, firmwarePowerState;
    bool hostPrepared, firmwareVerified, smmuActive, gmuFaulted, manualMemoryPinned;
    bool gmuWindowMapped, gmuActive;
    bool devMappingsManaged, platformPoisoned;
    uint8_t *devPointer(uint32_t);
    struct ggd_pool devPool;
    IOBufferMemoryDescriptor *devMemory[GGD_CHUNKS];
    int mapDevAllocation(unsigned, bool clearOnly=false);
    int mapDevAllocations(const unsigned *, unsigned);
    int premapDevPool();
    bool devPoolPremapped;
    struct gpp_report firmwarePower;
    struct gg_gmu_state gmuState;
    struct gg_gmu_state dummyState;


    IOMemoryDescriptor *gmuMemory;
    IOMemoryMap *gmuMap;
    IOMemoryDescriptor *rsccMemory, *pdcMemory;
    IOMemoryMap *rsccMap, *pdcMap;
    bool gmuAuxMapped;
    IOMemoryMap *firmwareMap;
    IOMemoryDescriptor *firmwareMemory;
    IOBufferMemoryDescriptor *allocations[GG_FW_MAX_BLOCKS];
    unsigned gmuLoadCalls, gmuStartCalls, smmuAsid, smmuBank, smmuSlot;
    bool gmuEnsureWindow();
    bool gmuEnsureAuxWindows();
    bool gmuAuxWrite(unsigned, uint32_t, uint32_t);
    int gmuLoadPdcRsc();
    void platformWrite(uint64_t, uint32_t);
    uint32_t platformRead(uint64_t){return 0;}
    static const unsigned hfiIndex=0;
    void gmuFwStateDump();
    struct ggb_config gmuConfigValues();
    struct gg_gmu_ops gmuOps();
    int gmuCommand(unsigned);
    void gmuReport();
    static int gmuReadWord(void *, uint32_t, uint32_t *);
    static int gmuWriteWord(void *, uint32_t, uint32_t);
    static int gmuBarrierFn(void *);
    static int gmuWaitFn(void *, unsigned);
    static int gmuPreconditions(void *);
    static int gmuRamMatches(void *, uint32_t, const uint8_t *, size_t);
    static int gmuConfigureFn(void *);
    static int gmuHfiFn(void *);
    static int gmuPdcRscFn(void *);
    static int gmuHealthyFn(void *);
    int gmuHfiDoor();
    int gmuDoorCommand();
    IOMemoryDescriptor *gpuccMemory, *gccMemory;
    IOMemoryMap *gpuccMap, *gccMap;
    bool gpuccMapped, gccMapped, clkPllOwned;
    uint32_t clkPllSaved[13], clkVoteSaved, clkGmuCfgSaved, clkHubCfgSaved;
    uint32_t clkCbcrSaved[8];
    bool gpuccWrite(uint32_t, uint32_t);
    uint32_t gpuccRead(uint32_t);
    bool gccWrite(uint32_t, uint32_t);
    uint32_t gccRead(uint32_t);
    bool gpuClkPllOn();
    bool gpuClkPllOff();
    bool gpuClkEnsureWindows();
    bool gguPollClk(uint32_t, uint32_t, uint32_t);
    bool gguRootClk(uint32_t, uint32_t);
    int gpuClkScmGpuInit();
    int gpuClkCommand();
    int gpuHfiCp();
    int gpuHfiCpPrep();
    bool cpPrepDone;
    unsigned cpRingI, cpMemI, cpScratchI, cpListI;
    void devCommand(const uint32_t *);
    bool devUcode[128];
    uint32_t gguGxRead(uint32_t);
    bool gguGxWrite(uint32_t, uint32_t);
    bool gguGxPoll(uint32_t, uint32_t, uint32_t, unsigned);
    bool gguCpWaitFence(volatile uint32_t *, unsigned, uint32_t);
    bool gguCpIdle();
    int devDiag(uint32_t,uint32_t,uint32_t,uint32_t);
    struct ggs_regs lastScmOutput;
    struct ggs_state scmState;
    bool platformPrepared;
    bool platformPrepare();
    int platformCall(uint32_t, uint32_t, const uint64_t *, bool);
    int gpuHfiZap();
    bool zapAuthenticated;
    IOBufferMemoryDescriptor *zapMetadata;
    uint64_t zapMetadataPA;
    IOMemoryDescriptor *zapMemory;
    IOMemoryMap *zapMap;
    int gpuHfiTtbr0();
    int gpuHfiCoh();
    int gpuHfiIrq();
    int gpuHfiClientVm();
    int gpuHfiSpiIrq();
    int gpuHfiPublish();
    IOService *gpuProvider;
    void setProperty(const char *, bool);
    void setProperty(const char *, unsigned long long, int);
    static volatile uint32_t spiIrqCount;
    static void spiIrqHandler(void *ctx);
    IOBufferMemoryDescriptor *ttbr0Table;
    uint64_t ttbr0Root;
    bool ttbr0Built;
    ArmSmmu4KRange gpuRanges[GGD_CHUNKS+1];
    unsigned gpuRangeCount;
    uint64_t gpuRoot;
    struct gg_smmu_state smmuGpuState;
    bool smmuConfigured;
    IOBufferMemoryDescriptor *gpuTableMemory;
    static int smmuRead32(void *,size_t,uint32_t *);
    static int smmuRead64(void *,size_t,uint64_t *);
    static int smmuWrite32(void *,size_t,uint32_t);
    static int smmuWrite64(void *,size_t,uint64_t);
    static int smmuBarrierFn(void *);
};
#include "divo_gpu_gmu_impl.h"
int main() { return 0; }
'''


def run() -> None:
    with tempfile.TemporaryDirectory(prefix='divo-gpu-gmu-adapter-') as directory:
        source = Path(directory) / 'adapter.cpp'
        source.write_text(STUB, encoding='utf-8')
        subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-fsyntax-only', *include_flags(ROOT),
                        '-I', str(ROOT / 'ios16/vendor/ArmSmmu4K'),
                        str(source)], check=True)
        print('GPU GMU adapter: class wiring, vendor register sequence and ops '
              'callbacks compile against a minimal IOKit surface; nothing executed')


if __name__ == '__main__':
    run()
