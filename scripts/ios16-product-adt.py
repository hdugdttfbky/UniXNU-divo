"""Extract the unwrapped D22AP product ADT from the pinned iPhone IPSW.

The GUI profile needs the real iPhone10,3 (D22AP) device tree as a style/identity
source for make-ios16-adt.py --gui --product-adt. It is extracted locally from the
verified IPSW and never committed. On macOS the LZFSE DeviceTree payload is decoded
with /usr/bin/compression_tool; elsewhere the `lzfse` CLI is used.

Usage: python3 scripts/ios16-product-adt.py --ipsw <source.ipsw> --out <product.adt>
"""
import argparse
import hashlib
import json
import plistlib
import shutil
import subprocess
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _der(data, at):
    tag, length = data[at], data[at + 1]
    at += 2
    if length & 0x80:
        count = length & 0x7f
        length = int.from_bytes(data[at:at + count], 'big')
        at += count
    return tag, at, length


def im4p_payload(data):
    """The payload of an IM4P (DER: IM4P, type, version, data, ...)."""
    tag, start, length = _der(data, 0)
    if tag != 0x30:
        raise ValueError('not an IM4P')
    at, items = start, []
    while at < start + length:
        _, body, size = _der(data, at)
        items.append(data[body:body + size])
        at = body + size
    if len(items) < 4 or items[0] != b'IM4P':
        raise ValueError('not an IM4P')
    return items[3]


def decode_lzfse(packed: bytes, work: Path) -> bytes:
    src = work / 'devicetree.lzfse'
    dst = work / 'devicetree.raw'
    src.write_bytes(packed)
    if shutil.which('compression_tool'):
        subprocess.run(['compression_tool', '-decode', '-a', 'lzfse',
                        '-i', str(src), '-o', str(dst)], check=True)
    elif shutil.which('lzfse'):
        subprocess.run(['lzfse', '-decode', '-i', str(src), '-o', str(dst)], check=True)
    else:
        raise RuntimeError('need compression_tool (macOS) or lzfse CLI to decode the DeviceTree')
    return dst.read_bytes()


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--ipsw', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    spec = json.loads((ROOT / 'ios16/firmware.json').read_text())
    if a.ipsw.stat().st_size != spec['bytes']:
        raise RuntimeError('IPSW size does not match the pinned firmware')
    with a.ipsw.open('rb') as f:
        if hashlib.file_digest(f, 'sha256').hexdigest() != spec['sha256']:
            raise RuntimeError('IPSW sha256 does not match the pinned firmware')
    with zipfile.ZipFile(a.ipsw) as z:
        manifest = plistlib.loads(z.read('BuildManifest.plist'))
        if manifest['ProductBuildVersion'] != spec['build']:
            raise RuntimeError('Unexpected firmware build')
        identities = [i for i in manifest['BuildIdentities']
                      if i['Info'].get('DeviceClass') == spec['device_class']
                      and i['Info'].get('RestoreBehavior') == 'Erase']
        if len(identities) != 1:
            raise RuntimeError('Erase identity is ambiguous')
        member = identities[0]['Manifest']['DeviceTree']['Info']['Path']
        im4p = z.read(member)
    packed = im4p_payload(im4p)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    work = a.out.parent
    raw = decode_lzfse(packed, work) if packed[:4] == b'bvx2' else packed
    if b'D22AP' not in raw or b'iPhone10,3' not in raw:
        raise RuntimeError('Decoded DeviceTree is not the D22AP product ADT')
    a.out.write_bytes(raw)
    (work / 'devicetree.lzfse').unlink(missing_ok=True)
    (work / 'devicetree.raw').unlink(missing_ok=True)
    print(f'D22AP product ADT: {len(raw)} bytes -> {a.out} (member {member})')


if __name__ == '__main__':
    main()