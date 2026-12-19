#!/usr/bin/env python3
"""Build a vendor_boot.img that carries the UniXNU payload as the vendor ramdisk.

The GT6 bootloader (ABL) does not forward the boot.img ramdisk to the loaded
image: vermeer documented this on K70 ("ABL did not pass the incoming boot
ramdisk to this test image"), and it is what makes DivoInitrdDxe report
"initrd S17 0-0 Not Found" on this device.

The Android GKI layout provides the standard place for it: vendor_boot holds
the vendor ramdisk, and ABL concatenates it with the init_boot ramdisk before
handing the result to the kernel.

The vendor_boot header on this device is NOT the AOSP layout: the cmdline
starts at offset 27 rather than 48 and the trailing size/offset fields carry
vendor-specific values. Rewriting the header from scratch made ABL reject the
image with "Bad Buffer Size", so this copies the stock header byte for byte
and changes only the two fields that describe the ramdisk.

Usage:
    python3 make-vendor-boot.py --payload payload.img --template stock.img
                                --out vendor_boot.img
"""
import argparse
import struct
from pathlib import Path

VENDOR_BOOT_MAGIC = b'VNDRBOOT'
HEADER_LEN = 0x8000  # stock vendor_ramdisk_offset on this device


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--payload', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--template', type=Path, required=True)
    ap.add_argument('--total-from-template', action='store_true',
                    help='keep the stock vendor_ramdisk_total_size instead of the payload length')
    args = ap.parse_args()

    payload = args.payload.read_bytes()
    template = args.template.read_bytes()

    if template[:8] != VENDOR_BOOT_MAGIC:
        raise SystemExit('template is not a VNDRBOOT image')
    ramdisk_offset = struct.unpack_from('<I', template, 16)[0]
    stock_total = struct.unpack_from('<I', template, 20)[0]

    header = bytearray(template[:ramdisk_offset])
    struct.pack_into('<I', header, 12, len(payload))
    struct.pack_into('<I', header, 16, ramdisk_offset)
    struct.pack_into('<I', header, 20,
                     stock_total if args.total_from_template else len(payload))

    image = bytes(header) + payload
    if len(image) % 4096:
        image += bytes(-len(image) % 4096)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(image)

    print(f'{args.out}: {len(image)} bytes')
    print(f'  header copied verbatim from the template ({ramdisk_offset:#x} bytes)')
    print(f'  vendor_ramdisk_size       = {len(payload)}')
    print(f'  vendor_ramdisk_offset     = {ramdisk_offset:#x}')
    print(f'  vendor_ramdisk_total_size = {stock_total if args.total_from_template else len(payload)}')


if __name__ == '__main__':
    main()
