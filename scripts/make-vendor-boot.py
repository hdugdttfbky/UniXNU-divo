#!/usr/bin/env python3
"""Build a vendor_boot.img that carries the UniXNU payload as the vendor ramdisk.

Why this exists
---------------
The GT6 bootloader (ABL) does not forward the boot.img ramdisk to the loaded
image: vermeer hit exactly this on K70 and documented that the observed initrd
length equals "aligned vendor ramdisk + stock init_boot ramdisk". A payload
placed in the boot.img ramdisk therefore never reaches memory, and
DivoInitrdDxe cannot find it (initrd S17).

The Android GKI layout gives a standard place for it: vendor_boot holds the
vendor ramdisk, and ABL concatenates it with the init_boot ramdisk before
handing the result to the kernel. The UEFI image then scans that memory for
the payload's FAT32 volume.

Usage:
    python3 make_vendor_boot.py --payload payload.img --out vendor_boot.img
                                [--template stock_vendor_boot.img]
"""

import argparse
import struct
from pathlib import Path

VENDOR_BOOT_MAGIC = b'VNDRBOOT'
VENDOR_BOOT_VERSION = 4
VENDOR_BOOT_ARGS_SIZE = 2048

# mkbootimg aligns the vendor ramdisk to 0x8000 on this device; the stock
# image uses the same offset, so keep it to avoid changing ABL's view.
DEFAULT_RAMDISK_OFFSET = 0x8000
DEFAULT_HEADER_SIZE = 0x8000


def build_header(ramdisk_size, ramdisk_offset, ramdisk_total_size,
                 cmdline=b'', dtbo=b'', dtb=b''):
    header = bytearray(DEFAULT_HEADER_SIZE)
    header[0:8] = VENDOR_BOOT_MAGIC
    struct.pack_into('<I', header, 8, VENDOR_BOOT_VERSION)
    struct.pack_into('<I', header, 12, ramdisk_size)
    struct.pack_into('<I', header, 16, ramdisk_offset)
    struct.pack_into('<I', header, 20, ramdisk_total_size)
    struct.pack_into('<I', header, 24, len(dtbo))
    struct.pack_into('<I', header, 28, ramdisk_offset + ramdisk_size)
    struct.pack_into('<I', header, 32, len(dtb))
    struct.pack_into('<I', header, 36, ramdisk_offset + ramdisk_size)
    header[48:48 + VENDOR_BOOT_ARGS_SIZE] = cmdline.ljust(VENDOR_BOOT_ARGS_SIZE, b'\x00')[:VENDOR_BOOT_ARGS_SIZE]
    return bytes(header)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--payload', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--template', type=Path,
                    help='stock vendor_boot image; its cmdline/dtbo/dtb are reused')
    ap.add_argument('--ramdisk-offset', type=int, default=DEFAULT_RAMDISK_OFFSET)
    ap.add_argument('--init-boot', type=Path,
                    help='init_boot image; its ramdisk length is added to the total')
    args = ap.parse_args()

    payload = args.payload.read_bytes()
    cmdline = b''
    dtbo = b''
    dtb = b''
    init_boot_ramdisk = 0

    if args.template is not None:
        tpl = args.template.read_bytes()
        cmdline = tpl[48:48 + VENDOR_BOOT_ARGS_SIZE].split(b'\x00')[0]
        dtbo_size = struct.unpack_from('<I', tpl, 24)[0]
        dtbo_offset = struct.unpack_from('<I', tpl, 28)[0]
        if 0 < dtbo_size < len(tpl) and dtbo_offset + dtbo_size <= len(tpl):
            dtbo = tpl[dtbo_offset:dtbo_offset + dtbo_size]
        dtb_size = struct.unpack_from('<I', tpl, 32)[0]
        dtb_offset = struct.unpack_from('<I', tpl, 36)[0]
        if 0 < dtb_size < len(tpl) and dtb_offset + dtb_size <= len(tpl):
            dtb = tpl[dtb_offset:dtb_offset + dtb_size]

    if args.init_boot is not None:
        ib = args.init_boot.read_bytes()
        ib_ramdisk_size = struct.unpack_from('<I', ib, 12)[0]
        ib_ramdisk_offset = struct.unpack_from('<I', ib, 20)[0]
        if ib_ramdisk_size and ib_ramdisk_offset + ib_ramdisk_size <= len(ib):
            init_boot_ramdisk = ib_ramdisk_size

    total = len(payload) + init_boot_ramdisk
    header = build_header(len(payload), args.ramdisk_offset, total, cmdline, dtbo, dtb)
    image = header + payload
    if len(image) % 4096:
        image += bytes(-len(image) % 4096)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(image)

    print(f'{args.out}: {len(image)} bytes')
    print(f'  vendor_ramdisk_size       = {len(payload)}')
    print(f'  vendor_ramdisk_offset     = {args.ramdisk_offset:#x}')
    print(f'  vendor_ramdisk_total_size = {total} (+{init_boot_ramdisk} init_boot)')
    print(f'  cmdline                   = {cmdline.decode("latin1")[:80]}')


if __name__ == '__main__':
    main()
