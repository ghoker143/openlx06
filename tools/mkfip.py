#!/usr/bin/env python3
"""Build the firmware package (FIP) that BL2 (package/lx06-spl) loads.

usage: mkfip.py --bl30 lx06-scp.bin --bl31 bl31.bin --bl33 u-boot.bin OUT

The format is Amlogic's for AXG. The first 16 KiB hold a TF-A table of contents at 0x10 (name
0xaa640001, serial 0x12345678, then 40-byte entries: UUID, offset, size, flags) and end with
sha256(fip[0x10:0x3fe0]). Every image has a header of 0x290 bytes in front:

  0x010  "@AML", u32 1
  0x020  u64 payload size, u64 header size
  0x030  sha256(payload)
  0x270  sha256(header[0x10:0x270])
"""
import argparse
import hashlib
import struct

TOC_SIZE = 0x4000
HDR_SIZE = 0x290
ALIGN = 0x200
UUID = {
    'bl30': '9766fd3d89bee849ae5d78a140608213',
    'bl31': '47d4086d4cfe98469b952950cbbd5a00',
    'bl33': 'd6d0eea7fcead54b97829934f234b6e4',
}
# BL2 hands BL31 fixed ranges: BL30 in the first, BL301, which our SCP firmware does not need, in the second
BL30_SIZE, BL301_SIZE = 0xa000, 0x3400


def sha256(data):
    return hashlib.sha256(data).digest()


def wrap(payload):
    payload += bytes(-(HDR_SIZE + len(payload)) % ALIGN)
    h = bytearray(HDR_SIZE)
    h[0x10:0x18] = b'@AML' + struct.pack('<I', 1)
    h[0x20:0x30] = struct.pack('<QQ', len(payload), HDR_SIZE)
    h[0x30:0x50] = sha256(payload)
    h[0x270:] = sha256(h[0x10:0x270])
    return bytes(h) + payload


def build(images):
    toc, body = bytearray(struct.pack('<16xIIQ', 0xaa640001, 0x12345678, 0)), b''
    for name, payload in images.items():
        image = wrap(payload)
        toc += bytes.fromhex(UUID[name]) + struct.pack('<QQQ', TOC_SIZE + len(body), len(image), 0)
        body += image
    toc = toc.ljust(TOC_SIZE - 32, b'\0')
    return bytes(toc) + sha256(toc[0x10:]) + body


def main():
    ap = argparse.ArgumentParser()
    for name in UUID:
        ap.add_argument('--' + name, required=True)
    ap.add_argument('out')
    args = ap.parse_args()
    images = {}
    for name in UUID:
        with open(getattr(args, name), 'rb') as f:
            images[name] = f.read()
    if len(images['bl30']) > BL30_SIZE:
        ap.error(f'BL30 has {len(images["bl30"])} bytes, at most {BL30_SIZE}')
    images['bl30'] = images['bl30'].ljust(BL30_SIZE + BL301_SIZE, b'\0')
    with open(args.out, 'wb') as f:
        f.write(build(images))


if __name__ == '__main__':
    main()
