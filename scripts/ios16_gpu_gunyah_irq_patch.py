"""Generate the actual single-CPU GIC polling reservation hooks.

Input must be the three real XNU sources AFTER the pinned Sweet platform
patches. Every anchor is checked; missing or duplicate anchors fail closed.
The GPU service patch must also install divo_gpu_gunyah_irq.h at
iokit/Kernel/arm/divo_gpu_gunyah_irq.h. This module does not modify sources.
"""
from __future__ import annotations

import argparse
import difflib
from pathlib import Path
import subprocess
import tempfile


PATHS = ('pexpert/arm/pe_fiq.c', 'osfmk/arm64/sleh.c',
         'osfmk/arm64/machine_routines.c')
# Static 0085 provenance: Apple XNU 1b191cb58250d0705d8a51287127505aa4bc0789,
# with 0004, 0008 and 0017 from the generated divo GPU platform profile.
# The profile is derived from reference-vermeer d68e05df683f863f054b0f9c063c54d2b1342b2a.
XNU_COMMIT = '1b191cb58250d0705d8a51287127505aa4bc0789'
REFERENCE_COMMIT = 'd68e05df683f863f054b0f9c063c54d2b1342b2a'


def _replace(text: str, old: str, new: str, name: str) -> str:
    if text.count(old) != 1:
        raise ValueError(f'Gunyah GIC source drift in {name}: expected one anchor, got {text.count(old)}')
    return text.replace(old, new)


_GLUE = r'''

#if defined(ARM64_BOARD_CONFIG_SWEET) && HAS_GIC_V3
/* Source baseline: XNU 1b191cb58250d0705d8a51287127505aa4bc0789,
 * post-Sweet 0004/0008/0017 from reference-vermeer
 * d68e05df683f863f054b0f9c063c54d2b1342b2a, prepared for divo.
 */
/* Actual platform owner for the current single-CPU divo profile. Static
 * storage, reservations and quarantined state remain pinned until reboot.
 * Existing generic interrupt handlers prevent claiming. Later handler
 * registration revokes this lease before publishing the new handler.
 */
static struct ggirq_state divo_gunyah_irq_state;
static uint32_t divo_gunyah_gic_read(void *cookie, unsigned offset)
{ (void)cookie; return gicd_read32(offset); }
static void divo_gunyah_gic_write(void *cookie, unsigned offset, uint32_t value)
{ (void)cookie; gicd_write32(offset, value); }
static void divo_gunyah_gic_barrier(void *cookie)
{ (void)cookie; __asm__ volatile("dsb sy" ::: "memory"); }
static uint64_t divo_gunyah_gic_now(void *cookie)
{
	uint64_t ns;
	(void)cookie; absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}
static int divo_gunyah_gic_uncontended(void *cookie)
{
	(void)cookie;
	return divo_gunyah_gic_initialized && gicd_base &&
	    divo_gunyah_gic_bytes >= GGIRQ_REG_BYTES &&
	    divo_gpu_gunyah_irq_uncontended();
}
static struct ggirq_io divo_gunyah_gic_io(void)
{
	struct ggirq_io io = { NULL, (size_t)divo_gunyah_gic_bytes,
	    divo_gunyah_gic_read, divo_gunyah_gic_write,
	    divo_gunyah_gic_barrier, divo_gunyah_gic_now,
	    divo_gunyah_gic_uncontended };
	return io;
}
int divo_gpu_gunyah_irq_claim(const void *owner, uint64_t epoch, uint32_t tx, uint32_t rx)
{
	boolean_t previous = ml_set_interrupts_enabled(FALSE);
	struct ggirq_io io = divo_gunyah_gic_io();
	int valid = ggirq_claim(&io, &divo_gunyah_irq_state, owner, epoch, tx, rx) == GGIRQ_OK;
	(void)ml_set_interrupts_enabled(previous);
	return valid;
}
int divo_gpu_gunyah_irq_owns(const void *owner, uint64_t epoch, uint32_t tx, uint32_t rx)
{
	boolean_t previous = ml_set_interrupts_enabled(FALSE);
	struct ggirq_io io = divo_gunyah_gic_io();
	int valid = ggirq_owns(&io, &divo_gunyah_irq_state, owner, epoch, tx, rx);
	(void)ml_set_interrupts_enabled(previous);
	return valid;
}
void divo_gpu_gunyah_irq_invalidate(const void *owner, uint64_t epoch)
{
	boolean_t previous = ml_set_interrupts_enabled(FALSE);
	struct ggirq_io io = divo_gunyah_gic_io();
	if (owner && divo_gunyah_irq_state.owner == owner && divo_gunyah_irq_state.epoch == epoch)
		ggirq_invalidate(&io, &divo_gunyah_irq_state);
	(void)ml_set_interrupts_enabled(previous);
}
int divo_gpu_gunyah_irq_guard_begin(const void *owner, uint64_t epoch,
    uint32_t tx, uint32_t rx, unsigned *saved)
{
	if (!saved) return 0;
	boolean_t previous = ml_set_interrupts_enabled(FALSE);
	struct ggirq_io io = divo_gunyah_gic_io();
	if (!ggirq_owns(&io, &divo_gunyah_irq_state, owner, epoch, tx, rx)) {
		(void)ml_set_interrupts_enabled(previous); return 0;
	}
	*saved = !!previous;
	return 1; /* Keep interrupts disabled across one non-sleeping actual HVC. */
}
int divo_gpu_gunyah_irq_guard_end(const void *owner, uint64_t epoch,
    uint32_t tx, uint32_t rx, unsigned saved)
{
	boolean_t unexpected = ml_set_interrupts_enabled(FALSE);
	struct ggirq_io io = divo_gunyah_gic_io();
	int valid = !unexpected && saved <= 1 &&
	    ggirq_owns(&io, &divo_gunyah_irq_state, owner, epoch, tx, rx);
	if (!valid && divo_gunyah_irq_state.owner == owner)
		ggirq_invalidate(&io, &divo_gunyah_irq_state);
	(void)ml_set_interrupts_enabled(saved == 1);
	return valid;
}
/* ---- SPI handler table (equivalent of ArmCpu armcpu_spi_attach) --------- *
 * Each slot owns one GICv3 SPI: group 1 NS, priority 0xa0, level or edge
 * trigger per the caller, routed to the boot CPU. The handler runs in
 * sleh_irq before the end-of-interrupt write and must quiesce its own source. This
 * table is consulted before the legacy GICD polling lease so reserved polling
 * INTIDs keep their old behaviour. */
static struct ggirq_spi divo_gunyah_spi[GGIRQ_SPI_SLOTS];
static uint32_t divo_gunyah_spi_used;
/* Bitmask of INTIDs that have a registered native SPI handler, indexed by
 * (intid - 32). Bounds the table to 1024 SPIs (32..1019) and lets mask()
 * refuse to touch an unattached line in IRQ context without a linear scan. */
static uint32_t divo_gunyah_spi_routes[32];

static uint64_t divo_gunyah_boot_affinity(void)
{
	/* boot_cpu->phys_id is MPIDR[15:0] (softwarized aff1:aff0, DT "reg"). */
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t phys = (topology && topology->boot_cpu) ? topology->boot_cpu->phys_id : 0;
	return (uint64_t)((phys & 0xffu) | ((phys & 0xff00u) << 8));
}

static int divo_gunyah_spi_configure(uint32_t intid, int edge,
    void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router)
{
	if (!divo_gunyah_gic_initialized || !gicd_base || !handler ||
	    intid < 32 || intid >= 1020) return -1;
	boolean_t previous = ml_set_interrupts_enabled(FALSE);
	uint32_t supported = 32u * ((gicd_read32(0x4u) & 31u) + 1u);
	if (intid >= supported) {
		(void)ml_set_interrupts_enabled(previous); return -4;
	}
	for (uint32_t i = 0; i < divo_gunyah_spi_used; i++)
		if (divo_gunyah_spi[i].intid == intid) {
			(void)ml_set_interrupts_enabled(previous); return -2;
		}
	if (divo_gunyah_spi_used >= GGIRQ_SPI_SLOTS) {
		(void)ml_set_interrupts_enabled(previous); return -3;
	}
	uint32_t slot = divo_gunyah_spi_used;
	uint32_t word = (intid / 32u) * 4u, bit = 1u << (intid % 32u);
	/* Disable, wait for any pending RWP, configure, route to boot CPU. */
	gicd_write32(0x180u + word, bit);
	for (int spin = 0; spin < 100000; spin++)
		if (!(gicd_read32(0x0u) & 0x80000000u)) break;
	gicd_write32(0x80u + word, gicd_read32(0x80u + word) | bit);
	uint32_t pw = 0x400u + (intid & ~3u), sh = (intid & 3u) * 8u;
	uint32_t pv = gicd_read32(pw);
	pv = (pv & ~(0xffu << sh)) | (0xa0u << sh);
	gicd_write32(pw, pv);
	uint32_t cfg = 0xc00u + (intid / 16u) * 4u;
	uint32_t shift = (intid % 16u) * 2u + 1u;
	uint32_t v = gicd_read32(cfg);
	v = (v & ~(1u << shift)) | ((edge ? 1u : 0u) << shift);
	gicd_write32(cfg, v);
	uint64_t aff = divo_gunyah_boot_affinity();
	gicd_write32(0x6000u + 8u * intid, (uint32_t)aff);
	gicd_write32(0x6004u + 8u * intid, (uint32_t)(aff >> 32));
	divo_gunyah_gic_barrier(NULL);
	/* Publish the slot before enabling the line: an immediate IRQ can never
	 * hit an empty table. All GICD reads/writes stay with IRQs disabled. */
	divo_gunyah_spi[slot].intid = intid;
	divo_gunyah_spi[slot].handler = handler;
	divo_gunyah_spi[slot].context = context;
	divo_gunyah_spi[slot].enabled = 1;
	divo_gunyah_spi[slot].count = 0;
	__asm__ volatile("" ::: "memory");
	divo_gunyah_spi_routes[(intid - 32u) / 32u] |= bit;
	__asm__ volatile("" ::: "memory");
	divo_gunyah_spi_used = slot + 1;
	uint32_t rb = ((gicd_read32(0x80u + word) & bit) ? 1u : 0u) |
	    ((gicd_read32(0x100u + word) & bit) ? 2u : 0u) |
	    (((gicd_read32(cfg) >> shift) & 1u) << 2) |
	    ((gicd_read32(pw) >> sh) & 0xffu) << 8;	uint64_t rt = ((uint64_t)gicd_read32(0x6000u + 8u * intid)) |
	    ((uint64_t)gicd_read32(0x6004u + 8u * intid) << 32);
	gicd_write32(0x100u + word, bit);
	uint32_t en = gicd_read32(0x100u + word) & bit;
	divo_gunyah_gic_barrier(NULL);
	(void)ml_set_interrupts_enabled(previous);
	if (readback) *readback = rb | (en ? 2u : 0u);
	if (router) *router = rt;
	return (rb & 1u) && en && ((rb >> 8) == 0xa0u) && rt == aff ? 0 : -5;
}

int divo_gpu_gunyah_irq_attach(uint32_t intid, int edge, void (*handler)(void *), void *context)
{
	return divo_gunyah_spi_configure(intid, edge, handler, context, NULL, NULL);
}

int divo_gpu_gunyah_irq_share(uint32_t intid, void (*handler)(void *), void *context)
{
	if (!divo_gunyah_gic_initialized || !gicd_base || !handler ||
	    intid < 32 || intid >= 1020) return -1;
	boolean_t previous = ml_set_interrupts_enabled(FALSE);
	int rc = 0;
	for (uint32_t i = 0; i < divo_gunyah_spi_used; i++) {
		if (divo_gunyah_spi[i].intid == intid) {
			uint32_t cfg = 0xc00u + (intid / 16u) * 4u;
			/* 2 << ((intid % 16) * 2) is the edge-config bit pair. */
			if (gicd_read32(cfg) & (2u << ((intid % 16u) * 2u))) rc = -2; /* edge line */
			else if (divo_gunyah_spi_used >= GGIRQ_SPI_SLOTS) rc = -3;
			else {
				divo_gunyah_spi[divo_gunyah_spi_used].intid = intid;
				divo_gunyah_spi[divo_gunyah_spi_used].handler = handler;
				divo_gunyah_spi[divo_gunyah_spi_used].context = context;
				divo_gunyah_spi[divo_gunyah_spi_used].enabled = 1;
				divo_gunyah_spi[divo_gunyah_spi_used].count = 0;
				__asm__ volatile("" ::: "memory");
				divo_gunyah_spi_used++;
			}
			(void)ml_set_interrupts_enabled(previous);
			return rc;
		}
	}
	(void)ml_set_interrupts_enabled(previous);
	return divo_gunyah_spi_configure(intid, 0, handler, context, NULL, NULL);
}

int divo_gpu_gunyah_irq_mask(uint32_t intid, int masked)
{
	if (!divo_gunyah_gic_initialized || !gicd_base || intid < 32 || intid >= 1020) return -1;
	if (!(divo_gunyah_spi_routes[(intid - 32u) / 32u] & (1u << (intid % 32u)))) return -2;
	uint32_t word = (intid / 32u) * 4u, bit = 1u << (intid % 32u);
	boolean_t previous = ml_set_interrupts_enabled(FALSE);
	gicd_write32((masked ? 0x180u : 0x100u) + word, bit);
	divo_gunyah_gic_barrier(NULL);
	(void)ml_set_interrupts_enabled(previous);
	return 0;
}

uint64_t divo_gpu_gunyah_irq_spi_count(uint32_t intid)
{
	if (intid < 32 || intid >= 1020) return 0;
	if (!(divo_gunyah_spi_routes[(intid - 32u) / 32u] & (1u << (intid % 32u)))) return 0;
	for (uint32_t i = 0; i < divo_gunyah_spi_used; i++)
		if (divo_gunyah_spi[i].intid == intid) return divo_gunyah_spi[i].count;
	return 0;
}

int divo_gpu_gunyah_irq_dispatch(uint32_t intid)
{
	int handled = 0;
	if (intid >= 32 && intid < 1020 &&
	    (divo_gunyah_spi_routes[(intid - 32u) / 32u] & (1u << (intid % 32u)))) {
		for (uint32_t i = 0; i < divo_gunyah_spi_used; i++) {
			if (divo_gunyah_spi[i].intid == intid && divo_gunyah_spi[i].handler) {
				divo_gunyah_spi[i].count = divo_gunyah_spi[i].count + 1;
				divo_gunyah_spi[i].handler(divo_gunyah_spi[i].context);
				handled = 1;
			}
		}
		if (handled) return 1;
	}
	{
		struct ggirq_io io = divo_gunyah_gic_io();
		return ggirq_dispatch(&io, &divo_gunyah_irq_state, intid);
	}
}
void divo_gpu_gunyah_irq_handler_registered(void)
{
	boolean_t previous = ml_set_interrupts_enabled(FALSE);
	struct ggirq_io io = divo_gunyah_gic_io();
	ggirq_invalidate(&io, &divo_gunyah_irq_state);
	(void)ml_set_interrupts_enabled(previous);
}
void divo_gpu_gunyah_irq_controller_changed(void)
{
	boolean_t previous = ml_set_interrupts_enabled(FALSE);
	divo_gunyah_gic_initialized = 0;
	for (uint32_t i = 0; i < 32; i++) divo_gunyah_spi_routes[i] = 0;
	for (uint32_t i = 0; i < GGIRQ_SPI_SLOTS; i++) {
		divo_gunyah_spi[i].intid = 0;
		divo_gunyah_spi[i].enabled = 0;
		divo_gunyah_spi[i].handler = NULL;
		divo_gunyah_spi[i].context = NULL;
		divo_gunyah_spi[i].count = 0;
	}
	divo_gunyah_spi_used = 0;
	divo_gpu_gunyah_irq_handler_registered();
	(void)ml_set_interrupts_enabled(previous);
}
#endif
'''


def gunyah_irq_sources(source_texts: dict[str, str]) -> dict[str, str]:
    """Return changed source text; refuse an unpatched/different platform."""
    for name in PATHS:
        if name not in source_texts:
            raise ValueError(f'Missing actual XNU source: {name}')
        if 'divo_gpu_gunyah_irq_' in source_texts[name]:
            raise ValueError(f'Gunyah GIC hook already present: {name}')
    changed = {name: source_texts[name] for name in PATHS}
    name = PATHS[0]
    text = changed[name]
    anchor = '#include <pexpert/arm64/board_config.h>\n'
    text = _replace(text, anchor, anchor + '''#if defined(ARM64_BOARD_CONFIG_SWEET) && HAS_GIC_V3
/* pe_fiq.c compiles without osfmk/arm exported headers; the topology,
 * cpu_data and interrupt-state residency check lives in machine_routines.c. */
#include "../../iokit/Kernel/arm/divo_gpu_gunyah_irq.h"
extern int divo_gpu_gunyah_irq_uncontended(void);
static unsigned divo_gunyah_gic_initialized;
static uint64_t divo_gunyah_gic_bytes;
#endif
''', name)
    anchor = 'pe_init_fiq()\n{\n\tint error;'
    text = _replace(text, anchor, '''pe_init_fiq()
{
#if defined(ARM64_BOARD_CONFIG_SWEET) && HAS_GIC_V3
	divo_gpu_gunyah_irq_controller_changed();
#endif
	int error;''', name)
    anchor = '\t\tuint64_t const gicd_size_prop = ((uint64_t const *) prop)[1];'
    text = _replace(text, anchor, anchor + '''
#if defined(ARM64_BOARD_CONFIG_SWEET) && HAS_GIC_V3
		divo_gunyah_gic_bytes = gicd_size_prop;
#endif''', name)
    anchor = '\t__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);\n\t__builtin_arm_isb(ISB_SY);'
    text = _replace(text, anchor, anchor + '\n\tdivo_gunyah_gic_initialized = 1;', name)
    changed[name] = text + _GLUE

    name = PATHS[1]
    anchor = '#include <pexpert/arm64/board_config.h>\n'
    changed[name] = _replace(changed[name], anchor, anchor + '''#if defined(ARM64_BOARD_CONFIG_SWEET) && HAS_GIC_V3
#include "../../iokit/Kernel/arm/divo_gpu_gunyah_irq.h"
#endif
''', name)
    # This is the Sweet Group1 branch; leave its EOI in place and never run
    # a second consumer if a reserved IRQ escaped the mask.
    anchor = '\t\tif (cdp->interrupt_handler) {'
    changed[name] = _replace(changed[name], anchor,
        '\t\tif (!divo_gpu_gunyah_irq_dispatch(intid) && cdp->interrupt_handler) {', name)

    name = PATHS[2]
    anchor = '#include <arm/cpu_data_internal.h>\n'
    changed[name] = _replace(changed[name], anchor, anchor + '''#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_SWEET) && HAS_GIC_V3
#include "../../iokit/Kernel/arm/divo_gpu_gunyah_irq.h"
int divo_gpu_gunyah_irq_uncontended(void)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	return topology && topology->num_cpus == 1 &&
	    getCpuDatap() == &BootCpuData &&
	    !ml_at_interrupt_context() && !getCpuDatap()->interrupt_handler;
}
#endif
''', name)
    anchor = '\tcurrent_state = ml_set_interrupts_enabled(FALSE);\n\tcpu_data_ptr = getCpuDatap();'
    changed[name] = _replace(changed[name], anchor, anchor + '''
#if defined(ARM64_BOARD_CONFIG_SWEET) && HAS_GIC_V3
	/* Revoke a polling lease before publishing any new generic controller
	 * handler. Preserve the existing registration semantics for other IRQs. */
	divo_gpu_gunyah_irq_handler_registered();
#endif''', name)
    return changed


def gunyah_irq_patch(source_texts: dict[str, str]) -> str:
    changed = gunyah_irq_sources(source_texts)
    return ''.join(''.join(difflib.unified_diff(source_texts[name].splitlines(True),
        changed[name].splitlines(True), fromfile='a/' + name, tofile='b/' + name))
        for name in PATHS)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True,
                        help='Actual XNU tree with the Sweet patches already applied')
    parser.add_argument('--out', type=Path)
    parser.add_argument('--check-static', type=Path,
                        help='Require exact generator/static patch equality and git apply --check')
    args = parser.parse_args()
    if not args.out and not args.check_static:
        parser.error('Specify --out or --check-static')
    source_texts = {name: (args.source / name).read_text(encoding='utf-8') for name in PATHS}
    patch = gunyah_irq_patch(source_texts)
    if args.check_static:
        if args.check_static.read_text(encoding='utf-8') != patch:
            raise ValueError('Static Gunyah GIC patch differs from the actual-source generator')
        # read_text uses universal newlines. Check that same actual source in
        # a disposable LF tree, so Windows CRLF/global autocrlf settings cannot
        # change patch semantics or modify the caller's files/configuration.
        with tempfile.TemporaryDirectory(prefix='divo-gunyah-irq-patch-') as directory:
            work = Path(directory)
            for name in PATHS:
                target = work / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(source_texts[name], encoding='utf-8', newline='\n')
            checked = work / 'irq.patch'
            checked.write_text(patch, encoding='utf-8', newline='\n')
            subprocess.run(['git', '-c', 'core.autocrlf=false', 'apply', '--check', str(checked)],
                           cwd=work, check=True)
        print('Gunyah GIC static patch matches the actual-source generator and LF git apply --check')
    if args.out:
        args.out.write_text(patch, encoding='utf-8', newline='\n')


if __name__ == '__main__':
    main()
