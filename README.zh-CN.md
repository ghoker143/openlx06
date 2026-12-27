# OpenLX06

**为小爱音箱 Pro（型号 LX06，Amlogic A113X）构建的开放固件。**

[English](README.md)

OpenLX06 是一个 Buildroot external tree，构建 U-Boot SPL、Zephyr SCP 固件、Arm Trusted Firmware、主线 U-Boot 与 Linux，以及 musl/BusyBox 用户态和面向这台音箱的服务。

OpenLX06 是面向主线 Linux 移植与设备互操作研究的社区实验项目，不作为商业产品或官方固件提供。

## 功能

- A/B 双系统升级、写后读回校验和失败自动回滚。
- 原厂身份分区只读，提供 USB/fastboot 救援工具。
- 设备云连接、语音、BLE Mesh/MiBeacon、红外、闹钟、A2DP、DLNA 和六麦克风音频链路。
- 可选的本地自动化 Agent 和经 OIDC 保护的管理界面。

## 构建

完整构建使用 x86-64 Linux，并安装 Buildroot 常规依赖、Rust 和 Python 3。架构限制来自编译 SCP 固件所用的 Zephyr SDK 预编译工具链。

```sh
git submodule update --init --depth 1
python3 tools/extract-vendor.py /path/to/mtd0-bootloader.img
python3 tools/extract-tas5805.py /path/to/stock-kernel
python3 tools/extract-wakeup.py /path/to/stock/usr/lib/libxaudio_engine.so
make -j"$(nproc)"
```

提取工具会生成 `vendor/`。再从设备备份复制 `rtl8821cs_config.bin`、`ble-oobe-public.pem` 和 `mina-server.pem` 到该目录。`vendor/` 已被 Git 忽略，不包含在源码发布中。

镜像输出到 `output/lx06/images/`。

## 升级与救援

刷写前备份全部 NAND 分区，尤其是 bootloader 和原厂 key 区。在运行 OpenLX06 的设备上升级：

```sh
ssh root@<音箱地址> 'lx06-update -r -' < output/lx06/images/lx06-update.tar
```

上电时按住**音量减**进入 fastboot 救援模式。`tools/lx06-rescue` 提供内存启动和救援命令；`tools/romboot.sh` 提供不写闪存的 BootROM USB 救援。

## 验证

```sh
make enet-source          # 下载 ENet 测试源码；完整构建后已存在
make -j2 test             # 主机测试；make test-<名称> 可单独运行
make check                # Buildroot 规范检查
reuse lint                # SPDX 与许可证检查
tools/check-release.sh    # 发布检查
```

`make legal-info` 生成 Buildroot 和下载依赖的许可证清单。

## 许可证与来源

项目原创内容采用 **AGPL-3.0-only**。上游和第三方文件沿用原许可证与声明，详见 `NOTICE`、`LICENSES/` 和 SPDX 元数据。

OpenLX06 是社区项目，与小米无隶属或背书关系。
