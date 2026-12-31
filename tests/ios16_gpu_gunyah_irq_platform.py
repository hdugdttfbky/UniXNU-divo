"""Exercise the actual generated GIC platform wrappers using a RAM-only shim.

The function bodies are generator._GLUE, not a second wrapper implementation.
Host verification substitutes only the AArch64 DSB instruction. Native codegen
uses that original DSB and minimal kernel-compatible declarations; this is not
a full XNU compilation, target execution or proof that a hardware lease exists.
"""
from pathlib import Path as _ModulePath
import sys as _module_sys
_module_sys.path.insert(0, str(_ModulePath(__file__).resolve().parents[1] / "scripts"))
from ios16_sources import include_flags
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from ios16_gpu_gunyah_irq_patch import _GLUE

DECLARATIONS = '''#include "divo_gpu_gunyah_irq.h"
#define ARM64_BOARD_CONFIG_SWEET 1
#define HAS_GIC_V3 1
#define FALSE 0
typedef int boolean_t;
typedef struct { uint32_t cpu_id, phys_id, cluster_id, die_id; } ml_topology_cpu_t;
typedef struct { unsigned num_cpus; ml_topology_cpu_t *boot_cpu; } ml_topology_info_t;
typedef struct { void *interrupt_handler; } cpu_data_t;
'''

NATIVE = DECLARATIONS + '''extern cpu_data_t BootCpuData;
extern cpu_data_t *getCpuDatap(void);
extern const ml_topology_info_t *ml_get_topology_info(void);
extern int ml_at_interrupt_context(void);
extern boolean_t ml_set_interrupts_enabled(boolean_t);
extern uint64_t mach_absolute_time(void);
extern void absolutetime_to_nanoseconds(uint64_t, uint64_t *);
extern uintptr_t gicd_base;
extern unsigned divo_gunyah_gic_initialized;
extern uint64_t divo_gunyah_gic_bytes;
int divo_gpu_gunyah_irq_uncontended(void)
{
    return ml_get_topology_info()->num_cpus == 1 && getCpuDatap() == &BootCpuData &&
        !ml_at_interrupt_context() && !getCpuDatap()->interrupt_handler;
}
static uint32_t gicd_read32(unsigned offset)
{return *(volatile uint32_t *)(gicd_base + offset);}
static void gicd_write32(unsigned offset, uint32_t value)
{*(volatile uint32_t *)(gicd_base + offset) = value;}
'''

HOST = DECLARATIONS + '''#include <assert.h>
#include <stdio.h>
#include <string.h>
static cpu_data_t BootCpuData, otherCpuData;
static ml_topology_cpu_t topology_boot = {0, 0, 0, 0};
static ml_topology_info_t topology = {1, &topology_boot};
static unsigned irq_enabled = 1, writes, boot_cpu = 1;
static uint32_t regs[0x2004];
static uintptr_t gicd_base = 1;
static unsigned divo_gunyah_gic_initialized = 1;
static uint64_t divo_gunyah_gic_bytes = sizeof(regs);
static unsigned spi_writes, spi_bad_writes;
static cpu_data_t *getCpuDatap(void) { return boot_cpu ? &BootCpuData : &otherCpuData; }
static const ml_topology_info_t *ml_get_topology_info(void) { return &topology; }
static int ml_at_interrupt_context(void) { return 0; }
int divo_gpu_gunyah_irq_uncontended(void)
{
    return ml_get_topology_info()->num_cpus == 1 && getCpuDatap() == &BootCpuData &&
        !ml_at_interrupt_context() && !getCpuDatap()->interrupt_handler;
}
static boolean_t ml_set_interrupts_enabled(boolean_t value)
{unsigned old = irq_enabled; irq_enabled = !!value; return old;}
static uint64_t mach_absolute_time(void) { return 0; }
static void absolutetime_to_nanoseconds(uint64_t value, uint64_t *out) { *out = value; }
static uint32_t gicd_read32(unsigned offset)
{assert(!irq_enabled && offset < sizeof(regs)); return regs[offset / 4];}
static void gicd_write32(unsigned offset, uint32_t value)
{
    /* Host model accepts the legacy clear-enable path and the SPI attach
     * writes (IGROUPR 0x80..0xff, ISENABLER 0x100..0x17f, ICENABLER
     * 0x180..0x1ff, IPRIORITYR 0x400..0x7ff, ICFGR 0xc00..0xfff,
     * IROUTER 0x6000..0x7fff). Every write is 4-byte aligned and bounded. */
    assert(!irq_enabled && offset < sizeof(regs));
    assert(!(offset & 3));
    if (offset >= 0x180 && offset < 0x200) {
        assert(value && !(value & (value - 1)));
        ++writes; regs[(offset - 0x80) / 4] &= ~value;
    } else if (offset >= 0x80 && offset < 0x180) {
        ++spi_writes; regs[offset / 4] = value;
    } else if (offset >= 0x400 && offset < 0x800) {
        ++spi_writes; regs[offset / 4] = value;
    } else if (offset >= 0xc00 && offset < 0x1000) {
        ++spi_writes; regs[offset / 4] = value;
    } else if (offset >= 0x6000 && offset < 0x8000) {
        ++spi_writes; regs[offset / 4] = value;
    } else {
        ++spi_bad_writes;
    }
}
'''

HOST_TEST = '''
static unsigned spi_calls, spi_last_ctx, spi2_calls;
static void *handler_ctx = (void *)0x1234;
static void spi_handler(void *ctx)
{ ++spi_calls; spi_last_ctx = (unsigned)(uintptr_t)ctx; }
static void spi2_handler(void *ctx)
{ (void)ctx; ++spi2_calls; }
static void fresh(void)
{
    /* Synthetic test boot only; native static state has no reset/release API. */
    memset(&divo_gunyah_irq_state, 0, sizeof(divo_gunyah_irq_state));
    memset(&divo_gunyah_spi, 0, sizeof(divo_gunyah_spi));
    divo_gunyah_spi_used = 0;
    memset(divo_gunyah_spi_routes, 0, sizeof(divo_gunyah_spi_routes));
    spi_calls = spi_last_ctx = spi2_calls = 0;
    memset(regs, 0, sizeof(regs)); regs[1] = 16;  /* TIYPER: 544 INTIDs (32..543) */
    irq_enabled = boot_cpu = 1; writes = 0; spi_writes = 0; spi_bad_writes = 0;
    BootCpuData.interrupt_handler = NULL;
    divo_gunyah_gic_initialized = 1; topology.num_cpus = 1;
}
int main(void)
{
    static const unsigned owner = 1, other = 2;
    unsigned saved = 9;
    fresh();
    assert(divo_gpu_gunyah_irq_claim(&owner, 17, 44, 77) == 1);
    assert(irq_enabled && writes == 2);
    /* A new pending RX event remains queued; ownership does not ACK it. */
    regs[(0x200 + 4 * (77 / 32)) / 4] |= 1u << (77 % 32);
    assert(divo_gpu_gunyah_irq_owns(&owner, 17, 44, 77) == 1 && irq_enabled);
    assert(regs[(0x200 + 4 * (77 / 32)) / 4] & (1u << (77 % 32)));
    assert(!divo_gpu_gunyah_irq_guard_begin(&other, 17, 44, 77, &saved));
    assert(saved == 9 && irq_enabled && !divo_gunyah_irq_state.quarantined);
    assert(divo_gpu_gunyah_irq_guard_begin(&owner, 17, 44, 77, &saved) == 1);
    assert(!irq_enabled && saved == 1);
    assert(divo_gpu_gunyah_irq_owns(&owner, 17, 44, 77) == 1 && !irq_enabled);
    assert(divo_gpu_gunyah_irq_guard_end(&owner, 17, 44, 77, saved) == 1 && irq_enabled);
    /* Restoring IRQs before guard_end permanently invalidates the lease. */
    assert(divo_gpu_gunyah_irq_guard_begin(&owner, 17, 44, 77, &saved) == 1);
    irq_enabled = 1;
    assert(divo_gpu_gunyah_irq_guard_end(&owner, 17, 44, 77, saved) == 0);
    assert(irq_enabled && divo_gunyah_irq_state.quarantined);
    assert(!divo_gpu_gunyah_irq_claim(&owner, 17, 44, 77));

    fresh(); BootCpuData.interrupt_handler = (void *)1;
    assert(!divo_gpu_gunyah_irq_claim(&owner, 17, 44, 77) && irq_enabled && !writes);
    fresh(); topology.num_cpus = 2;
    assert(!divo_gpu_gunyah_irq_claim(&owner, 17, 44, 77) && irq_enabled && !writes);
    fresh(); boot_cpu = 0;
    assert(!divo_gpu_gunyah_irq_claim(&owner, 17, 44, 77) && irq_enabled && !writes);

    fresh(); assert(divo_gpu_gunyah_irq_claim(&owner, 17, 44, 77));
    divo_gpu_gunyah_irq_handler_registered();
    assert(irq_enabled && divo_gunyah_irq_state.quarantined);
    fresh(); assert(divo_gpu_gunyah_irq_claim(&owner, 17, 44, 77));
    divo_gpu_gunyah_irq_controller_changed();
    assert(irq_enabled && !divo_gunyah_gic_initialized && divo_gunyah_irq_state.quarantined);
    fresh(); assert(divo_gpu_gunyah_irq_claim(&owner, 17, 44, 77));
    divo_gpu_gunyah_irq_invalidate(&other, 17);
    assert(!divo_gunyah_irq_state.quarantined && irq_enabled);
    divo_gpu_gunyah_irq_invalidate(&owner, 17);
    assert(divo_gunyah_irq_state.quarantined && irq_enabled);

    fresh(); assert(divo_gpu_gunyah_irq_claim(&owner, 17, 44, 77));
    irq_enabled = 0;
    assert(!divo_gpu_gunyah_irq_dispatch(78) && !divo_gunyah_irq_state.quarantined);
    assert(divo_gpu_gunyah_irq_dispatch(77) == 1 && !irq_enabled);
    assert(divo_gunyah_irq_state.quarantined);

    /* --- SPI attach (armcpu_spi_attach equivalent) --- */
    fresh();
    assert(divo_gpu_gunyah_irq_attach(332, 0, spi_handler, handler_ctx) == 0);
    assert(divo_gunyah_spi_used == 1 && divo_gunyah_spi[0].intid == 332);
    assert(!!divo_gunyah_spi[0].handler && divo_gunyah_spi[0].context == handler_ctx);
    assert(spi_bad_writes == 0);
    /* Attach is one-shot per INTID and refuses duplicates. */
    assert(divo_gpu_gunyah_irq_attach(332, 0, spi_handler, handler_ctx) == -2);
    /* Out-of-range and TIYPER-limited INTIDs refuse without touching GICD. */
    unsigned before = spi_writes;
    assert(divo_gpu_gunyah_irq_attach(31, 0, spi_handler, handler_ctx) == -1);
    assert(divo_gpu_gunyah_irq_attach(1020, 0, spi_handler, handler_ctx) == -1);
    /* TIYPER announces 512 SPIs (32..543), so 707 is above the bound. */
    assert(divo_gpu_gunyah_irq_attach(707, 0, spi_handler, handler_ctx) == -4);
    assert(spi_writes == before);
    /* mask() must refuse an INTID with no registered SPI route. */
    assert(divo_gpu_gunyah_irq_mask(333, 1) == -2);
    assert(spi_writes == before);
    /* Dispatch calls the handler and increments count; unrelated INTIDs fall through. */
    irq_enabled = 0;
    assert(divo_gpu_gunyah_irq_dispatch(332) == 1 && spi_calls == 1 && spi_last_ctx == 0x1234);
    assert(divo_gpu_gunyah_irq_spi_count(332) == 1);
    assert(!divo_gpu_gunyah_irq_dispatch(333));
    assert(spi_calls == 1);
    /* A second INTID within the TIYPER bound can be attached independently. */
    assert(divo_gpu_gunyah_irq_attach(543, 1, spi2_handler, NULL) == 0);
    assert(divo_gpu_gunyah_irq_dispatch(543) == 1 && spi2_calls == 1 && spi_calls == 1);
    /* GICD readback is modelled by gicd_write32: group1, enable, priority
     * 0xa0 and boot affinity (MPIDR 0 -> 0) all match the configure call. */
    assert(regs[(0x80 + 4 * (332 / 32)) / 4] & (1u << (332 % 32)));
    assert(regs[(0x100 + 4 * (332 / 32)) / 4] & (1u << (332 % 32)));
    assert(((regs[(0x400 + 332) / 4] >> ((332 % 4) * 8)) & 0xffu) == 0xa0u);
    /* Mask/unmask writes ICENABLER then ISENABLER; the host model keeps an
     * ISENABLER shadow: clear-enable clears the bit, set-enable sets it. */
    assert(divo_gpu_gunyah_irq_mask(332, 1) == 0);
    assert(!(regs[(0x100 + 4 * (332 / 32)) / 4] & (1u << (332 % 32))));
    assert(divo_gpu_gunyah_irq_mask(332, 0) == 0);
    assert(regs[(0x100 + 4 * (332 / 32)) / 4] & (1u << (332 % 32)));
    /* Sharing a level-triggered line adds a second handler; dispatching runs
     * both, while an edge-triggered line rejects sharing. */
    assert(divo_gpu_gunyah_irq_share(332, spi2_handler, NULL) == 0);
    assert(divo_gunyah_spi_used == 3);
    assert(divo_gpu_gunyah_irq_dispatch(332) == 1 && spi_calls == 2 && spi2_calls == 2);
    assert(divo_gpu_gunyah_irq_spi_count(332) == 2);
    assert(divo_gpu_gunyah_irq_share(543, spi2_handler, NULL) == -2);
    /* controller_changed revokes all SPI routes/slots and refuses mask(). */
    divo_gpu_gunyah_irq_controller_changed();
    assert(divo_gunyah_spi_used == 0 && divo_gunyah_spi_routes[9] == 0);
    assert(divo_gpu_gunyah_irq_mask(332, 1) == -1);
    assert(divo_gpu_gunyah_irq_spi_count(332) == 0);
    assert(spi_bad_writes == 0);

    puts("Native Gunyah IRQ glue RAM shim: guarded GIC access, IRQ-state restoration, handler/CPU refusal, SPI attach/dispatch and retained loss passed");
    return 0;
}
'''


def run() -> None:
    barrier = '__asm__ volatile("dsb sy" ::: "memory");'
    assert _GLUE.count(barrier) == 1, 'Review changed native barrier before updating the host shim'
    # Every GIC write in the RAM model rejects pending/active/EOI operations.
    assert 'ICC_IAR' not in _GLUE and 'ICC_EOIR' not in _GLUE
    host_glue = _GLUE.replace(barrier, '__asm__ volatile("" ::: "memory");')
    with tempfile.TemporaryDirectory(prefix='divo-gunyah-irq-platform-') as directory:
        work = Path(directory)
        host = work / 'irq-host.c'
        native = work / 'irq-native.c'
        executable = work / 'irq-host'
        assembly = work / 'irq-native.s'
        host.write_text(HOST + host_glue + HOST_TEST, encoding='utf-8')
        native.write_text(NATIVE + _GLUE, encoding='utf-8')
        common = ['-std=c11', '-Wall', '-Wextra', '-Werror', *include_flags(ROOT)]
        subprocess.run([os.environ.get('CC', 'cc'), *common,
            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g',
            str(host), '-o', str(executable)], check=True)
        subprocess.run([str(executable)], check=True)
        subprocess.run(['clang', '--target=arm64-apple-darwin22', '-ffreestanding',
            *common, '-O2', '-S', str(native), '-o', str(assembly)], check=True)
        text = assembly.read_text(encoding='utf-8')
        assert re.search(r'\bdsb\s+sy\b', text), 'Native GIC barrier missing'
        assert re.search(r'\bstr\s+w\d+,', text), 'Native 32-bit register writes missing'
        for name in ('claim', 'owns', 'invalidate', 'guard_begin', 'guard_end',
                     'dispatch', 'handler_registered', 'controller_changed'):
            assert re.search(r'^_divo_gpu_gunyah_irq_' + name + r':', text, re.M)
        print('Native Gunyah IRQ glue emits all eight Darwin/AArch64 exports, 32-bit MMIO and DSB; minimal declarations, no hardware execution')


if __name__ == '__main__':
    run()
