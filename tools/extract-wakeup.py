#!/usr/bin/env python3
"""Extract the stock "小爱同学" wake-word models from the stock libxaudio_engine.so into vendor/wakeup/,
and pack the stock DNN VAD weights (<rootfs>/usr/share/xiaomi/dnn_vad_model, next to the library) into
vendor/dnnvad/vad.bin.

The stock engine (Xiaomi "Rice") runs two models in cascade:
  vendor/wakeup/kws-l1.bin   kws_s12a_1.1.7_0_level1  (symbol mdata_wakeup_mobile,       0x9c26d bytes)
  vendor/wakeup/kws-l2.bin   kws_s12a_1.1.7_0_level2  (symbol mdata_wakeup_mobile_clone, 0x199d6d bytes)
Each is a self-describing container (conf / Kaldi TransitionModel / OpenFst graph / Soil TDNN / priors) that
lx06-wakeword loads directly. The DNN VAD is 4 dense layers stored as raw float32
files; vad.bin is their concatenation W1 b1 W2 b2 W3 b3 W4 b4 (1799x64 ... 64x1, row = output).
Not redistributable, so vendor/ is not committed. Checked by sha256.

usage: tools/extract-wakeup.py <stock rootfs>/usr/lib/libxaudio_engine.so [vendor]
"""
import hashlib, os, struct, sys

LIB_SHA = 'ae3f7ca5502f74eb88d2001253cb0c3cd4fdb9d6e860c902b44964f0aa2dc65c'   # xaudio_lx06_1.2.4
MODELS = (  # name, data offset, offset of the uint32 length, sha256
    ('kws-l1.bin', 0x0c47e8, 0x2fa7cc, 'afeec50b870cf76f567f1d299129f175b3116745b883eb0d9bce00c1f7030342'),
    ('kws-l2.bin', 0x160a58, 0x2fa7c8, '67d5fb16db8ed8f1665468b39cb5e4e4a7323dafcac9f6919ac78e666f34864a'),
)

VAD_FILES = (  # in vad.bin order, sha256
    ('model_dense_1_0_transpose.txt', 'b8afac68a0ba0e4231093bfa72f2bd468c4f586eb34fe7fd11906f414a51ca78'),
    ('model_dense_1_1_transpose.txt', 'a589b389c517596f4cf3bc1c49edce7728f992389867718934d263d1a20ffd23'),
    ('model_dense_2_0_transpose.txt', '27f8c3da0ee50831430dc4b1da89b0c5542797b1dc9799d0f6b4234a44a4aa0c'),
    ('model_dense_2_1_transpose.txt', '93979b216cd4b562654dde2a37a2ed4164418c7619e43c2fd127989c1929b5c4'),
    ('model_dense_3_0_transpose.txt', '6dffaa748aacc5d34be99c0473abb32c56e2798ef6503fe8687a72dd7499fa3b'),
    ('model_dense_3_1_transpose.txt', '4809d6422aed17a502bb78a497639e2b2280c486cec690bffd078fdf756a2700'),
    ('model_dense_4_0_transpose.txt', '2f8394162372b9d79dd66f02bf01f8746a409985226e1013cc70bcd4dcb283ca'),
    ('model_dense_4_1_transpose.txt', 'bbf36e14f7dc86f8e4eb477eaf3f45546c1469e9e089fdf4ab6972245a4c9381'),
)

here = os.path.dirname(os.path.abspath(__file__))
if len(sys.argv) < 2:
    sys.exit(__doc__)
lib = open(sys.argv[1], 'rb').read()
if hashlib.sha256(lib).hexdigest() != LIB_SHA:
    sys.exit(f'{sys.argv[1]}: unexpected sha256 (not the known stock libxaudio_engine.so)')
vendor = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, '../vendor')
out = os.path.join(vendor, 'wakeup')
os.makedirs(out, exist_ok=True)
for name, off, len_off, sha in MODELS:
    n, = struct.unpack_from('<I', lib, len_off)
    blob = lib[off:off + n]
    if hashlib.sha256(blob).hexdigest() != sha:
        sys.exit(f'{name}: unexpected sha256')
    open(os.path.join(out, name), 'wb').write(blob)
    print(f'{out}/{name}: {n} bytes')

vad_dir = os.path.join(os.path.dirname(os.path.abspath(sys.argv[1])), '../share/xiaomi/dnn_vad_model')
vad = b''
for name, sha in VAD_FILES:
    blob = open(os.path.join(vad_dir, name), 'rb').read()
    if hashlib.sha256(blob).hexdigest() != sha:
        sys.exit(f'{name}: unexpected sha256')
    vad += blob
os.makedirs(os.path.join(vendor, 'dnnvad'), exist_ok=True)
open(os.path.join(vendor, 'dnnvad', 'vad.bin'), 'wb').write(vad)
print(f'{vendor}/dnnvad/vad.bin: {len(vad)} bytes')
