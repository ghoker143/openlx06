#!/usr/bin/env python3
"""Take the constants that decrypt the factory keys out of a dump of the factory bootloader.

usage: extract-vendor.py [../backup/mtd0-bootloader.img] [vendor]

vendor/storage-kdf.hex: 20 bytes key suffix, 4 bytes IV suffix, from the factory BL31. TF-A gets them as
AML_STORAGE_KDF (board/lx06/patches/arm-trusted-firmware/0001-*.patch). They are not redistributable,
so vendor/ is not in the repository. The offsets are those of BL31 v1.3 87b5e26, checked by hash.
"""
import hashlib
import os
import sys

BL31 = 0xc000 + 0x11800 + 0x290     # behind BL2, the images before it in the FIP and its header
BL31_SIZE = 0x27600 - 0x290
BL31_SHA = 'e9690d3a41fcc1769167e751a9bd8156f4dadecaf03b202423725f9fcec29f53'
KDF_KEY = slice(0x27310, 0x27324)
KDF_IV = slice(0x27338, 0x2733c)

top = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
src = sys.argv[1] if len(sys.argv) > 1 else os.path.join(top, '../backup/mtd0-bootloader.img')
out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(top, 'vendor')

with open(src, 'rb') as f:
    f.seek(BL31)
    bl31 = f.read(BL31_SIZE)
if hashlib.sha256(bl31).hexdigest() != BL31_SHA:
    sys.exit(f'{src}: not the factory bootloader this script knows')
os.makedirs(out, exist_ok=True)
path = os.path.join(out, 'storage-kdf.hex')
with open(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), 'w') as f:
    f.write((bl31[KDF_KEY] + bl31[KDF_IV]).hex() + '\n')
print(path)
