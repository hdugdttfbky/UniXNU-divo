"""Generate GT6 patches from the pinned Vermeer integration, not Redmi binaries."""
from ios16_sources import source_path
import argparse
import shutil
import subprocess
import sys
import runpy
import re
import json
import difflib
from pathlib import Path
from ios16_display import native_display_patch
from ios16_terminal import terminal_sources, debug_trust_source

def edit(path, old, new, count=1):
    text = path.read_text(errors='surrogateescape')
    if text.count(old) != count:
        raise RuntimeError(f'Source drift: {path.name}: {old!r}: {text.count(old)} != {count}')
    path.write_text(text.replace(old, new), errors='surrogateescape')

def main():
    p = argparse.ArgumentParser()
    p.add_argument('--reference', type=Path, required=True)
    p.add_argument('--work', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--gui', action='store_true', help='Include bounded display/surface/HID compatibility services')
    p.add_argument('--touch', action='store_true', help='Include opt-in GT6 TouchCom v1 hardware bring-up')
    p.add_argument('--wifi', action='store_true', help='Include WCN7850 PCIe/MHI/QMI/WMI scan, single-station open/WPA2-CCMP transport and iOS16 IO80211 service')
    p.add_argument('--gpu', action='store_true', help='Include opt-in A750 firmware/host-memory preparation and gated power observation; not acceleration')
    p.add_argument('--audio', action='store_true', help='Include ADSP/GLINK/SIPA coordinator; native platform/PCM provider still required')
    p.add_argument('--modem', action='store_true', help='Include unified modem lifecycle and shared resource broker (GUI profile)')
    p.add_argument('--debug-userland', type=Path, help='Exact signed debug daemon/shell manifest from offline staging')
    a = p.parse_args()
    if a.touch and not a.gui:p.error('--touch requires --gui')
    if a.wifi and not a.gui:p.error('--wifi requires --gui')
    if a.gpu and not a.gui:p.error('--gpu requires --gui')
    if a.audio and not a.gui:p.error('--audio requires --gui')
    if a.modem and not a.gui:p.error('--modem requires --gui')
    if a.debug_userland and not a.gui:p.error('--debug-userland requires --gui')
    debug_trust=debug_trust_source(a.debug_userland) if a.debug_userland else None
    revision = subprocess.check_output(['git', '-C', str(a.reference), 'rev-parse', 'HEAD'], text=True).strip()
    if revision != 'd68e05df683f863f054b0f9c063c54d2b1342b2a':
        raise RuntimeError('Unpinned reference checkout')
    shutil.copytree(a.reference / 'xnu', a.work)
    v = a.work / 'vermeer'
    usb, probe, block = [v / f'vermeer_{n}.c' for n in ['usb_debug','ufs_probe','ufs_block']]
    # Allocator-owned physically contiguous pages, bounded by the boot memory
    # actually passed to XNU. Never infer an owned range from the K70 addresses.
    for name in ['vermeer_ufs_dma.h','vermeer_usb_protocol.h']:
        path = v / name
        edit(path, '#include <sys/types.h>', '#include <sys/types.h>\nextern unsigned long gPhysBase, gPhysSize;')
    edit(v/'vermeer_ufs_dma.h', 'if (pa >= 0xc0000000ULL && pa <= 0xd0000000ULL - VU_DMA_SIZE) return 1;',
         'if (pa < gPhysBase || gPhysSize < VU_DMA_SIZE || pa - gPhysBase > gPhysSize - VU_DMA_SIZE) return 0;\n    if (pa <= 0x100000000ULL - VU_DMA_SIZE) return 1;')
    edit(v/'vermeer_ufs_dma.h', 'pa >= 0x8c0000000ULL && pa <= 0x940000000ULL - VU_DMA_SIZE',
         'pa <= (1ULL << 36) - VU_DMA_SIZE')
    edit(v/'vermeer_usb_protocol.h', 'pa<0x8c0000000ULL ||\n        pa>=0x940000000ULL || size>0x940000000ULL-pa',
         'pa<gPhysBase ||\n        gPhysSize<size || pa-gPhysBase>gPhysSize-size')
    for path in [usb, probe]:
        edit(path, '0x4c017e69', '0x4c017e6b')
        edit(path, '0x60000046', '0x60000047')
    edit(usb, 'i<105', 'i<107')
    edit(usb, 'cb>=70', 'cb>=71')
    edit(usb, '0xd0000', '0x100000')
    edit(usb, 'K70DBG004', 'ACE5DBG001', 4)
    edit(usb, 'Vermeer Lab', 'Divo Lab')
    edit(usb, 'Vermeer XNU Debug', 'GT6 XNU Debug')
    # SCR0 is logged, not compared to an unobserved K70 value; stream and
    # context policy remains mandatory, including VA64 for high addresses.
    edit(usb, 'read_reg(s,0)!=0x00280406 || ', '')
    edit(usb, 'return vusb_route_identity(route,cbar,sctlr)!=0;',
         'return vusb_route_identity(route,cbar,sctlr)!=0 &&\n        (((route>>16)&3)==1 || (read_reg(s,0x1800+4*cb)&1));')
    edit(probe, '0x90000', '0x100000')
    # GT6 (RMX3800, sda): measured 2026-12-20 from the device GPT
    # (device-info/gt6-gpt8k.bin + gt6-gpt-entries.bin; see work/verify-gt6-gpt.py,
    # 12/12 checks PASS). LUN0 last 4K LBA = GPT AlternateLBA; CRC32 of the
    # first 8 KiB (LBA0+LBA1) with the kernel's own CRC32 (zlib equivalent).
    edit(probe, '61842431U', '123786239U')
    edit(probe, '0x45fbee46U', '0x8737043dU')
    # Embed a C-compatible guarded context handoff; the generated source patch
    # then carries the entire implementation with correct hunk lengths.
    guard = (Path(__file__).resolve().parents[1]/'ios16/storage/divo_smmu.h').read_text()
    guard = guard.replace('#include <stdint.h>', '')
    edit(probe, 'static int identity_candidate(void)', guard + '\nstatic uint32_t gs_r(unsigned o) { return rd(SMMU+o); }\n'
         'static void gs_w(unsigned o,uint32_t v) { *(volatile uint32_t *)(SMMU+o)=v; __asm__ volatile("dsb sy" ::: "memory"); }\n'
         'static int divo_take(void) { return gs_take(gs_r,gs_w,!rd(UFS+0x60)&&!rd(UFS+0x58)&&!rd(UFS+0x78)); }\n'
         'static int divo_restore(void) { return gs_restore(gs_r,gs_w,!rd(UFS+0x60)&&!rd(UFS+0x58)&&!rd(UFS+0x78)); }\n'
         'static int identity_candidate(void)')
    text=probe.read_text(); start=text.index('    if (rd(SMMU + 0x20)',text.index('static int identity_candidate'))
    end=text.index('    /* Static buffer range',start)
    text=text[:start]+'    if (gs_plan(gs_r)) return 1;\n'+text[end:]; probe.write_text(text)
    edit(probe,'    wr(0x50, vu_lo(dma_pa));','    if (divo_take()) return ENXIO;\n    wr(0x50, vu_lo(dma_pa));')
    edit(probe,'            wr(0x50, oldlo);','            if (divo_restore()) return ENXIO;\n            wr(0x50, oldlo);')
    edit(probe,'0x80058','0xc6058')
    edit(block,'    wr(0x50, vu_lo(dma_pa));','    if (divo_take()) return ENXIO;\n    wr(0x50, vu_lo(dma_pa));')
    edit(block,'    wr(0x50, vb.oldlo);','    if (divo_restore()) { vb.failed=true; return; }\n    wr(0x50, vb.oldlo);')
    edit(v/'vermeer_media_policy.h','2570304ULL','3900140ULL')
    edit(v/'vermeer_media_policy.h','59272123ULL','119886095ULL')
    edit(block,'g.first != 2570304 || g.blocks != 59272123','g.first != 3900140 || g.blocks != 119886095')
    # Start the scheduler-based CDC worker at root selection, BEFORE UFS I/O.
    hook=v/'0021-vermeer-ios-root-hook.patch'
    edit(hook,'+766,22','+766,33')
    edit(hook,'+\t\tint error = vermeer_ufs_ios_rootdev(root);',
         '+\t\textern void vermeer_usb_debug_start(void);\n+\t\tvermeer_usb_debug_start();\n'
         '+\t\tint divo_probe = 0;\n+\t\tPE_parse_boot_argn("divo_ufs_probe", &divo_probe, sizeof(divo_probe));\n'
         '+\t\tif (divo_probe == 1) {\n+\t\t\textern int vermeer_ufs_probe(void);\n'
         '+\t\t\tint probe_error = vermeer_ufs_probe();\n'
         '+\t\t\tIOLog("DIVO: UFS read probe result %d; USB console remains active\\n", probe_error);\n'
         '+\t\t\t/* Keep the scheduler alive for CDC enumeration after a failed read. */\n'
         '+\t\t\tfor (;;) IOSleep(1000);\n+\t\t}\n'
         '+\t\tint error = vermeer_ufs_ios_rootdev(root);')
    if a.gui:
        edit(usb,'static void command_line(void)','extern int sweet_sample_request(void);\nstatic void command_line(void)')
        edit(usb,'    else if (!strcmp(u.command,"status"))',
             '    else if (!strcmp(u.command,"sample")) printf("DIVO DEBUG: sample wake requested=%d\\n",sweet_sample_request());\n'
             '    else if (!strcmp(u.command,"status"))')
        edit(usb,'help/status/ping/replay','help/status/ping/replay/sample')
        edit(usb,'commands help status ping replay;','commands help status ping replay sample;')
    terminal_sources(usb, block, edit, wifi=a.wifi, gui=a.gui, gpu=a.gpu, audio=a.audio, modem=a.modem)
    sys.argv = [str(a.reference/'tools/prepare_vermeer.py'),str(a.work/'patches'),str(a.out),'--ios-gui' if a.gui else '--ios']
    runpy.run_path(sys.argv[0], run_name='__main__')
    for path in a.out.glob('*.patch'):
        text=path.read_text(errors='surrogateescape')
        for old,new in [('0xb8000000','0xd5100000'),('1440u','1264u'),('3200u','2780u'),
                        ('5760','5056'),('3168','2748'),('arm,cortex-a510','qcom,kryo'),('VERMEER USB:','DIVO USB:'),
                        ('xiaomi,sweet','oneplus,divo'),
                        ('strlcpy(name, "sweet",','strlcpy(name, "divo",'),
                        ('strlcpy(name, "Redmi Note 10 Pro",','strlcpy(name, "realme GT6",')]:
            text=text.replace(old,new)
        if a.gui:
            # Rewrite added, removed and context lines alike so the complete
            # display patch series still applies atomically. These standalone
            # decimal constants describe the reference panel/HID coordinates.
            text=re.sub(r'\b1440\b','1264',text)
            text=re.sub(r'\b3200\b','2780',text)
            text=text.replace('1440x3200','1264x2780').replace('VERMEER FB:','DIVO FB:')
            text=text.replace('x > 1439 ? 1439','x > 1263 ? 1263').replace('y > 3199 ? 3199','y > 2779 ? 2779')
            text=text.replace('K70 framebuffer','GT6 framebuffer').replace('K70 panel','GT6 panel')
        path.write_text(text,errors='surrogateescape')
    # Shared ARM cache-attribute path, used by both Wi-Fi and display buffers.
    # GT6 RAM lives above 4 GiB: widen ppnum_t before the physical-page shift.
    cache_patch='0081-divo-pmap-high-physical-cache-sync.patch'
    shutil.copyfile(Path(__file__).resolve().parents[1]/'ios16'/cache_patch,a.out/cache_patch)
    reboot_patch='0082-divo-fastboot-reboot.patch'
    shutil.copyfile(Path(__file__).resolve().parents[1]/'ios16'/reboot_patch,a.out/reboot_patch)
    # 12 GiB RAM root on /dev/md0: memdev's 32-bit `mdSize << 12` wraps to 0 for
    # disks >= 4 GiB and every read fails with EINVAL (buf_meta_bread 22).
    ramdisk_patch='0092-divo-memdev-64bit.patch'
    shutil.copyfile(Path(__file__).resolve().parents[1]/'ios16'/ramdisk_patch,a.out/ramdisk_patch)
    # rd=md0 must start the CDC console at root selection (the vermeerufs0
    # branch and bsd_init were the only callers; md0 failures had no COM logs).
    md0usb_patch='0093-divo-md0-usb-console.patch'
    shutil.copyfile(Path(__file__).resolve().parents[1]/'ios16'/md0usb_patch,a.out/md0usb_patch)
    capture=(a.reference/'tools/capture-debug.ps1').read_text().replace('K70DBG004','ACE5DBG001')
    if a.gui:
        # PSCI SMP: multi-core A55/A76 bring-up (cpus=2..7), adapted to the
        # GT6 SweetCPU (0020-vermeer-boot-cpu-match log lines preserved).
        for smp_patch in ('0065-sweet-smp-psci.patch', '0078-sweet-smp-8-cores.patch',
                          '0079-pe-fiq-gicr-stride.patch'):
            shutil.copyfile(Path(__file__).resolve().parents[1]/'ios16'/smp_patch, a.out/smp_patch)
        # Complete GUI logging consumes the service-image sampler even when
        # the optional physical touch driver is omitted.
        shutil.copyfile(Path(__file__).resolve().parents[1]/'ios16/0070-divo-service-images.patch',
                        a.out/'0070-divo-service-images.patch')
        shutil.copyfile(Path(__file__).resolve().parents[1]/'ios16/0071-divo-on-demand-samples.patch',
                        a.out/'0071-divo-on-demand-samples.patch')
        patch = ('--- a/iokit/conf/files.arm64\n+++ b/iokit/conf/files.arm64\n'
                 '@@ -13,3 +13,4 @@\n'
                 ' iokit/Kernel/arm/SweetEntitlements.cpp                           optional iokitcpp\n'
                 ' iokit/Kernel/arm/SweetKeyStore.cpp                               optional iokitcpp\n'
                 '+iokit/Kernel/arm/DivoAMFI.cpp                                  optional iokitcpp\n'
                 ' iokit/Kernel/arm/SweetWatchdog.cpp                               optional iokitcpp\n'
                 '--- a/iokit/KernelConfigTables.cpp\n+++ b/iokit/KernelConfigTables.cpp\n'
                 '@@ -51,3 +51,8 @@\n'
                 '     "     \'IOMatchCategory\' = AppleKeyStore;"\n'
                 '     "   },"\n'
                 '+    "   {"\n'
                 '+    "     \'IOClass\'         = AppleMobileFileIntegrity;"\n'
                 '+    "     \'IOProviderClass\' = IOResources;"\n'
                 '+    "     \'IOMatchCategory\' = AppleMobileFileIntegrity;"\n'
                 '+    "   },"\n'
                 '     "   {"\n')
        for name in ('DivoAMFI.cpp', 'divo_trust_catalog.h'):
            data = (source_path(Path(__file__).resolve().parents[1], name)).read_text()
            if name=='DivoAMFI.cpp' and debug_trust:
                anchor='class AppleMobileFileIntegrity : public IOService {'
                expression='return gtc_contains(&view, hash, length) != 0;'
                if data.count(anchor)!=1 or data.count(expression)!=1:
                    raise ValueError('AMFI debug trust integration source drift')
                data=data.replace(anchor,debug_trust+'\n'+anchor).replace(expression,
                    'return divo_debug_trusted(hash, length) || gtc_contains(&view, hash, length) != 0;')
            data = data.replace('#include <stdint.h>\n', '').replace('#include <stddef.h>\n', '')
            patch += ''.join(difflib.unified_diff([], data.splitlines(True),
                              fromfile='/dev/null', tofile='b/iokit/Kernel/arm/'+name))
        (a.out/'0072-divo-read-only-trust-catalog.patch').write_text(patch)
        for name in ('0073-divo-complete-boot-log.patch','0074-divo-ios-pid-hibernate.patch'):
            shutil.copyfile(Path(__file__).resolve().parents[1]/'ios16'/name,a.out/name)
        native_display_patch(a.out, Path(__file__).resolve().parents[1])
        from ios16_display_power import display_power_patch
        display_power_patch(a.out, Path(__file__).resolve().parents[1])
        from ios16_modules import emit_input_modules
        emit_input_modules(a.out, Path(__file__).resolve().parents[1], touch=a.touch)
        from ios16_modules import emit_optional_modules
        selected = [name for name in ("wifi", "gpu", "audio", "modem") if getattr(a, name)]
        emit_optional_modules(a.out, Path(__file__).resolve().parents[1], selected)
        capture=capture.replace("[ValidateSet('help','status','ping','replay')]","[ValidateSet('help','status','ping','replay','sample')]")
    (a.out/'capture-debug.ps1').write_text(capture)
    for name in ('debug-terminal.cmd', 'debug_terminal.py', 'ios16_screen.py', 'ios16_screen_viewer.html', 'terminal-requirements.txt'):
        shutil.copyfile(Path(__file__).resolve().parents[1]/'scripts'/name, a.out/name)
    shutil.copytree(Path(__file__).resolve().parents[1]/'ios16/userland',a.out/'userland')
    shutil.copyfile(Path(__file__).resolve().parents[1]/'ios16/common/divo_debug_abi.h',a.out/'divo_debug_abi.h')
    if a.debug_userland:
        shutil.copyfile(a.debug_userland,a.out/'debug-userland.json')
    checker=(a.reference/'tools/check_ios_kernel.py').read_text().replace('K70DBG004','ACE5DBG001').replace('VERMEER USB:','DIVO USB:')
    if a.gui:
        checker=checker.replace('VERMEER FB:','DIVO FB:').replace('1440x3200','1264x2780')
        checker=checker.replace('logical canvas 1125x2436 centered in 1264x2780',
                                'native panel 1264x2780 full coverage; UIKit canvas 1125x2436')
    (a.out/'check-kernel.py').write_text(checker)
    # A Windows working copy can contain CRLF even when Git stores LF. Copied
    # profile patches/scripts must match the Linux/macOS source they apply to.
    # Preserve every other byte, including upstream non-UTF8 source comments.
    for generated in a.out.iterdir():
        if generated.suffix in ('.patch', '.sh'):
            raw=generated.read_bytes()
            if b'\r\n' in raw:generated.write_bytes(raw.replace(b'\r\n',b'\n'))
    (a.out/'profile.json').write_text(json.dumps({'device':'realme GT6 RMX3800',
        'usb_terminal_protocol':2,
        'high_physical_cache_sync_fix':True,
        'debug_userland_trust_included':bool(debug_trust),
        'usb_terminal_host':'debug-terminal.cmd',
        'usb_terminal_hardware_tested':False,
        'screen_forwarding_included':a.gui,
        'screen_forwarding_protocol':'GSC1 RGB565_LE up to 1264x2780, bounded CRC chunks, configurable max_size/max_fps' if a.gui else None,
        'screen_remote_input_included':a.gui,
        'screen_remote_input_protocol':'normalized touch, USB HID keyboard/modifiers and consumer buttons, 3-second release lease' if a.gui else None,
        'profile':'gui' if a.gui else 'base','requires_local_gui_adt':a.gui,
        'physical_touch_driver_included':a.touch,'touch_protocol':'TouchCom v1 legacy/FIFO or GPIO SPI' if a.touch else None,
        'wifi_runtime_included':a.wifi,
        'gpu_runtime_included':a.gpu,
        'gpu_terminal_included':a.gpu,
        'audio_runtime_included':a.audio,
        'audio_platform_provider_included':False,
        'modem_runtime_included':a.modem,
        'modem_runtime_abi':1 if a.modem else None,
        'modem_platform_broker_included':a.modem,
        'platform_broker_included':bool(a.wifi or a.gpu or a.audio or a.modem),
        'modem_native_provider_included':False,
        'modem_scope':'unified lifecycle, subscription/bearer/media/storage state and platform arbitration; native provider capability is explicit' if a.modem else None,
        'audio_scope':'pinned ADSP pack, boot/IPC/SIPA coordinator; native power/ICC and PCM provider missing' if a.audio else None,
        'gpu_scope':'pinned firmware, GMU host-memory preparation, optional gated read-only power/SMMU observation; no GPU submission' if a.gpu else None,
        'wifi_scope':'PCIe, MHI, QRTR/QMI, CE/HTC/WMI passive scan, IO80211 single-station open/WPA2-CCMP and TCL/REO Ethernet; hardware networking unverified' if a.wifi else None,
        'read_only_trust_catalog_query':a.gui,
        'complete_boot_logging_available':a.gui,
        'native_panel':{'width':1264,'height':2780,'stride':5056,
                        'presentation':'full-panel','touch':'full-panel normalized',
                        'uikit_canvas':[1125,2436]} if a.gui else None,
        'hardware_tested':False},indent=2)+'\n')

if __name__=='__main__': main()
