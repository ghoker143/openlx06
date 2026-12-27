#!/usr/bin/env python3
"""tools/mkfip.py: read a package back the way BL2 does (package/lx06-spl, spl-fip.c)."""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile

MKFIP = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../../tools/mkfip.py')


def sha(data):
    return hashlib.sha256(data).digest()


def load(fip):
    assert struct.unpack_from('<II', fip, 0x10) == (0xaa640001, 0x12345678)
    assert sha(fip[0x10:0x3fe0]) == fip[0x3fe0:0x4000]
    images, entry = {}, 0x20
    while any(fip[entry:entry + 4]):
        uuid = struct.unpack_from('<I', fip, entry)[0]
        offset, size = struct.unpack_from('<QQ', fip, entry + 16)
        image = fip[offset:offset + size]
        payload_size, header_size = struct.unpack_from('<QQ', image, 0x20)
        payload = image[header_size:header_size + payload_size]
        assert offset % 512 == 0 and len(image) == size and image[0x10:0x14] == b'@AML' and header_size == 0x290
        assert sha(image[0x10:0x270]) == image[0x270:0x290] and sha(payload) == image[0x30:0x50]
        images[uuid] = payload
        entry += 40
    return images


with tempfile.TemporaryDirectory() as tmp:
    def run(bl30_size):
        for name, size in (('bl30', bl30_size), ('bl31', 33000), ('bl33', 600001)):
            with open(f'{tmp}/{name}', 'wb') as f:
                f.write(name.encode() * (size // 4) + b'x' * (size % 4))
        args = [x for n in ('bl30', 'bl31', 'bl33') for x in ('--' + n, f'{tmp}/{n}')]
        return subprocess.run([sys.executable, '-I', MKFIP, *args, f'{tmp}/fip'], stderr=subprocess.DEVNULL).returncode

    assert run(0xa000) == 0
    with open(f'{tmp}/fip', 'rb') as f:
        got = load(f.read())
    for uuid, name in ((0x3dfd6697, 'bl30'), (0x6d08d447, 'bl31'), (0xa7eed0d6, 'bl33')):
        with open(f'{tmp}/{name}', 'rb') as f:
            want = f.read()
        assert got[uuid][:len(want)] == want and not any(got[uuid][len(want):]), name
    assert len(got) == 3 and len(got[0x3dfd6697]) >= 0xd400
    assert run(0xa001) != 0
print('mkfip: contents, checksums and the size limit passed')
