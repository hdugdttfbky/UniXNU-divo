#!/usr/bin/env python3
"""Append the UniXNU payload to the ARM64 Image inside a boot image.

Why the payload cannot ride in the boot.img ramdisk
---------------------------------------------------
The GT6 bootloader does not forward the incoming boot ramdisk to the loaded
image. vermeer recorded the same on K70 ("ABL did not pass the incoming boot
ramdisk to this test image"), which is why the payload was never present in
memory and DivoInitrdDxe always reported "initrd S17 0-0 Not Found".

Where the payload ends up
-------------------------
The boot image kernel segment is laid out as:

    gzip(ARM64 Image) | device tree blob | payload

The board config already appends the device tree to the kernel segment
(boot_image_kernel.append_dtb = true), and the bootloader loads the whole
segment at the image text_offset (FD_BASE, 0xa7100000). BootShim unpacks the
gzip stream over the front of the segment and jumps into it, so the trailing
payload bytes stay untouched and DivoInitrdDxe can find the FAT32 volume by
scanning the firmware memory window.

Usage:
    python3 embed_payload.py --firmware Mu-divo-0.img --payload payload.img
                              --out boot-with-payload.img [--flags 0xa]
"""
import argparse
import gzip
import hashlib
import io
import struct
import zlib
from pathlib import Path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--firmware', type=Path, required=True)
    ap.add_argument('--payload', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--flags', type=lambda v: int(v, 0), default=0xa,
                    help='ARM64 Image flags word (0xa = little-endian | 4 KiB pages)')
    ap.add_argument('--header-version', type=int, default=4)
    args = ap.parse_args()

    img = bytearray(args.firmware.read_bytes())
    kernel_size = struct.unpack_from('<I', img, 8)[0]
    ramdisk_size = struct.unpack_from('<I', img, 12)[0]

    dec = zlib.decompressobj(16 + zlib.MAX_WBITS)
    raw = bytearray(dec.decompress(bytes(img[4096:4096 + kernel_size])) + dec.flush())
    dtb = dec.unused_data

    if args.flags is not None:
        # BootShim.S writes the flags word at offset 24. The trailing reserved
        # word at offset 48 is set as well: the bootloader rejects an image whose
        # header does not look like the stock kernel (flags 0xa).
        old24 = struct.unpack_from('<Q', raw, 24)[0]
        old48 = struct.unpack_from('<Q', raw, 48)[0]
        struct.pack_into('<Q', raw, 24, args.flags)
        struct.pack_into('<Q', raw, 48, args.flags)
        print('ARM64 flags @24: %s -> %#x, @48: %s -> %#x'
              % (hex(old24), args.flags, hex(old48), args.flags))

    # The bootloader only moves image_size bytes of the decompressed image, so
    # the payload must live INSIDE the raw image (after the firmware, before
    # the DTB) and image_size must be widened to cover it. Appending after the
    # DTB (outside image_size) gets dropped by the bootloader.
    payload = args.payload.read_bytes()
    raw += payload
    struct.pack_into('<Q', raw, 16, len(raw))  # image_size covers firmware+payload

    buf = io.BytesIO()
    with gzip.GzipFile(fileobj=buf, mode='wb', mtime=0) as g:
        g.write(raw)
    compressed = buf.getvalue()

    new_kernel = compressed + dtb

    header = bytearray(img[:4096])
    struct.pack_into('<I', header, 8, len(new_kernel))
    # The ramdisk slot stays empty: the bootloader does not forward it anyway,
    # and leaving it empty keeps the image small.
    struct.pack_into('<I', header, 12, 0)
    struct.pack_into('<I', header, 40, args.header_version)
    sig_size = struct.unpack_from('<I', img, 1580)[0]

    result = (bytes(header) + new_kernel + bytes(-len(new_kernel) % 4096)
              + bytes(sig_size))
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(result)

    payload_load = 0xa7100000 + (len(raw) - len(payload))
    print('%s: %d bytes' % (args.out, len(result)))
    print('  raw image = %d (firmware %d + payload %d), image_size widened'
          % (len(raw), len(raw) - len(payload), len(payload)))
    print('  kernel segment = %d (gzip %d + dtb %d)'
          % (len(new_kernel), len(compressed), len(dtb)))
    print('  ramdisk segment = 0 (was %d)' % ramdisk_size)
    print('  header_version = %d' % args.header_version)
    print('  payload loads at %#x (FD_BASE + firmware_len)' % payload_load)
    print('  sha256 %s' % hashlib.sha256(result).hexdigest())


if __name__ == '__main__':
    main()
