"""The 12 GiB HFSX RAM root needs memdev's 64-bit size arithmetic (md0 EINVAL 22).

mdev.mdSize counts 4K pages in a uint32_t; the reference driver computes the
disk length as `mdSize << 12` in 32-bit arithmetic, which wraps to 0 for any
RAM disk >= 4 GiB (12 GiB -> mdSize 0x300000). mdevstrategy() then treats every
read as past EOF and fails with EINVAL, so HFS mountroot cannot read the MDB.
"""
import subprocess
import sys
from pathlib import Path

profile = Path(sys.argv[1]).resolve()
patch = profile / '0092-divo-memdev-64bit.patch'
assert patch.is_file(), 'missing RAM-root memdev patch in profile'
text = patch.read_text()
assert text.startswith('--- a/bsd/dev/memdev.c\n+++ b/bsd/dev/memdev.c\n')
assert '#define MD_BYTES(devid) (((uint64_t)mdev[(devid)].mdSize) << 12)' in text
assert 'buf_setcount(bp, (uint32_t)(MD_BYTES(devid) - blkoff))' in text
assert '*o = (MD_BYTES(devid) + mdev[devid].mdSecsize - 1) / mdev[devid].mdSecsize;' in text
assert '*size = MD_BYTES(devid);' in text
assert not [l for l in text.splitlines() if l.startswith('+') and 'mdev[devid].mdSize << 12' in l]
subprocess.run(['git', 'apply', '--numstat', str(patch)], check=True, stdout=subprocess.DEVNULL)

usb = profile / '0093-divo-md0-usb-console.patch'
assert usb.is_file(), 'missing md0 USB-console patch in profile'
utext = usb.read_text()
assert utext.startswith('--- a/iokit/bsddev/IOKitBSDInit.cpp\n+++ b/iokit/bsddev/IOKitBSDInit.cpp\n')
assert '\n+\t\tvermeer_usb_debug_start();' in utext
assert utext.index('\n+\t\tvermeer_usb_debug_start();') < utext.index('if (strcmp(rdBootVar')
subprocess.run(['git', 'apply', '--numstat', str(usb)], check=True, stdout=subprocess.DEVNULL)

# Arithmetic check: the old 32-bit shift loses the 12 GiB disk, the new one keeps it.
program = r'''
#include <stdint.h>
#include <assert.h>
int main(void) {
    uint32_t mdSize = 0x300000;              /* 12 GiB in 4K pages */
    uint64_t old_bytes = (uint64_t)(uint32_t)(mdSize << 12);
    uint64_t new_bytes = ((uint64_t)mdSize) << 12;
    assert(old_bytes == 0);
    assert(new_bytes == 0x300000000ULL);
    assert(1024 < new_bytes);
    assert(((new_bytes + 511) / 512) == 25165824ULL);  /* DKIOCGETBLOCKCOUNT */
    return 0;
}
'''
tmp = profile / '_memdev_check.c'
tmp.write_text(program)
try:
    exe = profile / '_memdev_check'
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', str(tmp), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
finally:
    tmp.unlink(missing_ok=True)
    (profile / '_memdev_check').unlink(missing_ok=True)
print('memdev 64-bit RAM-root patch OK')
