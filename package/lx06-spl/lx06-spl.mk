################################################################################
#
# lx06-spl
#
################################################################################

# U-Boot SPL as BL2: upstream plus the AXG SPL, which is not merged yet, plus our patches.
# A tree of its own: BL33 stays the release in boot/uboot, with the same board files.

LX06_SPL_VERSION = 56cd5c3bee8fe29fd97147f053196ebdc141c973
LX06_SPL_SITE = $(call github,jbrun3t,u-boot,$(LX06_SPL_VERSION))
LX06_SPL_LICENSE = GPL-2.0+
LX06_SPL_LICENSE_FILES = Licenses/gpl-2.0.txt
LX06_SPL_INSTALL_TARGET = NO
LX06_SPL_INSTALL_IMAGES = YES
LX06_SPL_DEPENDENCIES = host-pkgconf host-bison host-flex host-dtc host-openssl host-gnutls host-util-linux \
	host-python3 host-python-setuptools host-python-pylibfdt
LX06_SPL_FRAGMENT = $(@D)/board/amlogic/s400/spl-lx06.config

LX06_SPL_MAKE = $(TARGET_MAKE_ENV) \
	PKG_CONFIG="$(PKG_CONFIG_HOST_BINARY)" PKG_CONFIG_SYSROOT_DIR="/" \
	PKG_CONFIG_ALLOW_SYSTEM_CFLAGS=1 PKG_CONFIG_ALLOW_SYSTEM_LIBS=1 \
	PKG_CONFIG_LIBDIR="$(HOST_DIR)/lib/pkgconfig:$(HOST_DIR)/share/pkgconfig" \
	$(BR2_MAKE) -C $(@D) CROSS_COMPILE="$(TARGET_CROSS)" ARCH=arm DTC=$(HOST_DIR)/bin/dtc \
	HOSTCC="$(HOSTCC) $(subst -I/,-isystem /,$(subst -I /,-isystem /,$(HOST_CFLAGS)))" HOSTLDFLAGS="$(HOST_LDFLAGS)"

define LX06_SPL_COPY_BOARD
	cp -f $(BR2_EXTERNAL_LX06_PATH)/board/lx06/dts/amlogic/meson-axg-xiaomi-lx06.dts $(@D)/dts/upstream/src/arm64/amlogic/
	{ printf '#include "%s"\n' meson-axg-u-boot.dtsi meson-axg-xiaomi-lx06-spl.dtsi; \
		cat $(BR2_EXTERNAL_LX06_PATH)/board/lx06/uboot/meson-axg-xiaomi-lx06-u-boot.dtsi; } \
		> $(@D)/arch/arm/dts/meson-axg-xiaomi-lx06-u-boot.dtsi
	cp -f $(BR2_EXTERNAL_LX06_PATH)/board/lx06/uboot/lx06_defconfig $(@D)/configs/
endef

# Kconfig drops an option without a word when a dependency is missing, and the SPL may then build but not boot:
# every option of the fragment has to be in .config.
define LX06_SPL_BUILD_CMDS
	$(LX06_SPL_COPY_BOARD)
	$(LX06_SPL_MAKE) lx06_defconfig </dev/null
	cd $(@D) && scripts/kconfig/merge_config.sh -m .config $(LX06_SPL_FRAGMENT) >/dev/null
	$(LX06_SPL_MAKE) olddefconfig </dev/null
	grep '^CONFIG' $(LX06_SPL_FRAGMENT) | while read -r l; do \
		grep -qxF "$$l" $(@D)/.config || { echo "lx06-spl: not in .config: $$l"; exit 1; }; done
	$(LX06_SPL_MAKE) spl/u-boot-spl.bin </dev/null
	$(@D)/tools/mkimage -T amlimage -n axg -d $(@D)/spl/u-boot-spl.bin $(@D)/bl2-signed.bin
endef

# The BootROM loads 0xc000 bytes, header included
define LX06_SPL_INSTALL_IMAGES_CMDS
	[ "$$(stat -c %s $(@D)/bl2-signed.bin)" = 49152 ]
	$(INSTALL) -D -m 0644 $(@D)/bl2-signed.bin $(BINARIES_DIR)/lx06-spl.bin
endef

$(eval $(generic-package))
