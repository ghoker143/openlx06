# OpenLX06

**Open firmware for the XiaoAi Speaker Pro (model LX06, Amlogic A113X).**

[简体中文](README.zh-CN.md)

OpenLX06 is a Buildroot external tree. It builds U-Boot SPL, Zephyr SCP firmware, Arm Trusted Firmware, mainline U-Boot and Linux, and a musl/BusyBox userspace with services written for the speaker.

OpenLX06 is a community research project for mainline Linux bring-up and device interoperability. It is not a commercial product or an official firmware release.

## Features

- A/B updates with read-back verification and automatic rollback.
- Read-only factory identity partitions and USB/fastboot recovery tools.
- Device-cloud connectivity, voice, BLE Mesh/MiBeacon, infrared, alarms, A2DP, DLNA, and a six-microphone audio pipeline.
- Optional on-device automation agent and an OIDC-protected administration interface.

## Build

Build on x86-64 Linux with Buildroot's host dependencies, Rust, and Python 3. The architecture requirement comes from the prebuilt Zephyr SDK used to compile the SCP firmware.

```sh
git submodule update --init --depth 1
python3 tools/extract-vendor.py /path/to/mtd0-bootloader.img
python3 tools/extract-tas5805.py /path/to/stock-kernel
python3 tools/extract-wakeup.py /path/to/stock/usr/lib/libxaudio_engine.so
make -j"$(nproc)"
```

The extraction tools write to `vendor/`. Copy `rtl8821cs_config.bin`, `ble-oobe-public.pem`, and `mina-server.pem` from a device backup to the same directory. `vendor/` is ignored by Git and is not included in the source distribution.

Images are written to `output/lx06/images/`.

## Update and recovery

Back up all NAND partitions before flashing, especially the bootloader and factory key area. To update a speaker running OpenLX06:

```sh
ssh root@<speaker> 'lx06-update -r -' < output/lx06/images/lx06-update.tar
```

Hold **volume down** while powering on to enter fastboot rescue mode. `tools/lx06-rescue` provides RAM boot and recovery commands; `tools/romboot.sh` provides BootROM USB recovery without writing flash.

## Verify

```sh
make enet-source          # download the ENet test fixture; already present after a full build
make -j2 test             # host test suites; make test-<name> runs one suite
make check                # Buildroot style checks
reuse lint                # SPDX and license checks
tools/check-release.sh    # release checks
```

`make legal-info` generates the license manifest for Buildroot and downloaded dependencies.

## License and attribution

Project-original content is licensed under **AGPL-3.0-only**. Upstream and third-party files retain their original licenses and notices; see `NOTICE`, `LICENSES/`, and the SPDX metadata.

OpenLX06 is a community project and is not affiliated with or endorsed by Xiaomi.
