"""Emit shared contracts and the single resource broker independently of drivers."""
import difflib
from ios16_sources import source_path, kernel_source

PATCH = '0088-divo-platform-runtime.patch'
UNITS = ('DivoPlatformResources.cpp', 'DivoPlatformQmp.cpp')


def platform_patch(out, root):
    added = ['iokit/Kernel/arm/' + name + ' optional iokitcpp\n' for name in UNITS]
    patch = ('--- a/iokit/conf/files.arm64\n+++ b/iokit/conf/files.arm64\n'
             f'@@ -15,2 +15,{2 + len(added)} @@\n'
             ' iokit/Kernel/arm/DivoAMFI.cpp                                  optional iokitcpp\n'
             + ''.join('+' + line for line in added)
             + ' iokit/Kernel/arm/SweetWatchdog.cpp                               optional iokitcpp\n')
    names = (*UNITS, 'divo_platform_resources.h', 'divo_platform_power.h',
             'divo_scm.h', 'divo_sha256.h', 'divo_platform_qmp.h')
    sources = {name: source_path(root, name).read_text() for name in names}
    sources['divo_platform_power_report.h'] = (root /
        'uefi-overlay/Platforms/OnePlus/divoPkg/Drivers/DivoInitrdDxe/GpuPowerReport.h').read_text()
    for name, data in sources.items():
        patch += ''.join(difflib.unified_diff([], kernel_source(data).splitlines(True),
                         fromfile='/dev/null', tofile='b/iokit/Kernel/arm/' + name))
    target = out / PATCH
    if target.exists() and target.read_text() != patch:
        raise ValueError('Shared platform source changed during profile generation')
    target.write_text(patch, encoding='utf-8', newline='\n')
